/*
 * Copyright (c) 2026 The DragonFly Project.  All rights reserved.
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions
 * are met:
 *
 * 1. Redistributions of source code must retain the above copyright
 *    notice, this list of conditions and the following disclaimer.
 * 2. Redistributions in binary form must reproduce the above copyright
 *    notice, this list of conditions and the following disclaimer in
 *    the documentation and/or other materials provided with the
 *    distribution.
 *
 * THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS
 * ``AS IS'' AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT
 * LIMITED TO, THE IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR
 * A PARTICULAR PURPOSE ARE DISCLAIMED.  IN NO EVENT SHALL THE COPYRIGHT
 * HOLDERS OR CONTRIBUTORS BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL,
 * SPECIAL, EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT LIMITED
 * TO, PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES; LOSS OF USE, DATA, OR
 * PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY OF
 * LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT (INCLUDING
 * NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE OF THIS
 * SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
 */

/*
 * Apply a CPU microcode update before identify_cpu(), where the kernel
 * determines what the CPU can do.
 *
 * cpuctl(4) can do the same thing from userland, but only long after
 * identify_cpu() has cached the feature words and the APs have started, so
 * anything a microcode update adds or removes is missed.
 *
 * See thye loader.conf(5) man page for how to preload the CPU microcode.
 */

#include <sys/param.h>
#include <sys/systm.h>
#include <sys/linker.h>

#include <machine/cputypes.h>
#include <machine/md_var.h>
#include <machine/specialreg.h>
#include <machine/ucode.h>

/*
 * AMD container format.  A file is one or more containers back to back; each
 * is a magic word, an equivalence table mapping CPUID signatures to a patch
 * id, and then the patches themselves.
 */
#define	AMD_CONTAINER_MAGIC	0x00414d44	/* "DMA\0" */
#define	AMD_SECTION_EQUIV	0x00000000
#define	AMD_SECTION_PATCH	0x00000001

struct amd_section_header {
	uint32_t	type;
	uint32_t	size;
} __packed;

struct amd_equiv_entry {
	uint32_t	installed_cpu;
	uint32_t	fixed_errata_mask;
	uint32_t	fixed_errata_compare;
	uint16_t	equiv_id;
	uint16_t	reserved;
} __packed;

struct amd_patch_header {
	uint32_t	date;
	uint32_t	patch_id;
	uint16_t	mc_patch_data_id;
	uint8_t		mc_patch_data_len;
	uint8_t		init_flag;
	uint32_t	mc_patch_data_checksum;
	uint32_t	nb_dev_id;
	uint32_t	sb_dev_id;
	uint16_t	processor_rev_id;
	uint8_t		nb_rev_id;
	uint8_t		sb_rev_id;
	uint8_t		bios_api_rev;
	uint8_t		reserved1[3];
	uint32_t	match_reg[8];
} __packed;

/*
 * Intel container format.  A file is one or more patches back to back; each
 * is a 48-byte header followed by the update data, optionally followed by an
 * extended signature table listing additional CPU signatures supported by
 * the same update data.
 *
 * The format and the update procedure are specified in the Intel 64 and
 * IA-32 Architectures Software Developer's Manual, Volume 3, Section 9.11
 * "Microcode Update".
 */
#define	INTEL_HEADER_VERSION		1
#define	INTEL_DEFAULT_DATA_SIZE		2000	/* legacy patches lack sizes */

struct intel_ucode_header {
	uint32_t	header_version;
	uint32_t	update_revision;
	uint32_t	date;
	uint32_t	processor_signature;
	uint32_t	checksum;	/* header + update data sum to 0 */
	uint32_t	loader_revision;
	uint32_t	processor_flags;	/* supported platform IDs */
	uint32_t	data_size;
	uint32_t	total_size;
	uint32_t	reserved[3];
} __packed;

struct intel_ucode_ext_table {
	uint32_t	count;
	uint32_t	checksum;	/* table incl. entries sums to 0 */
	uint32_t	reserved[3];
} __packed;

struct intel_ucode_ext_sig {
	uint32_t	signature;
	uint32_t	processor_flags;
	uint32_t	checksum;
} __packed;

/*
 * The patch has to be 16-byte aligned when its address is handed to the CPU,
 * and there is no allocator this early, so use a static buffer here.
 */
#define	UCODE_STAGE_SIZE	PAGE_SIZE
static uint8_t ucode_stage[UCODE_STAGE_SIZE] __aligned(16);
static size_t ucode_stage_len;
static uint32_t ucode_stage_rev;
static u_int ucode_vendor_id;

/*
 * identify_cpu() has not run when the BSP stages microcode, so this must
 * not rely on cpu_vendor_id.
 */
static void
ucode_identify_vendor(void)
{
	uint32_t regs[4];

	do_cpuid(0, regs);
	if (regs[1] == 0x68747541 && regs[3] == 0x69746e65 &&
	    regs[2] == 0x444d4163)
		ucode_vendor_id = CPU_VENDOR_AMD;
	else if (regs[1] == 0x756e6547 && regs[3] == 0x49656e69 &&
		 regs[2] == 0x6c65746e)
		ucode_vendor_id = CPU_VENDOR_INTEL;
}

/*
 * Walk one container looking for a patch whose processor_rev_id matches the
 * equivalence entry for this CPU.  Returns the end of the container so the
 * caller can move on to the next one, or NULL if the data stops making sense.
 */
static const uint8_t *
ucode_amd_scan(const uint8_t *p, const uint8_t *end, uint32_t sig,
	       const struct amd_patch_header **bestp, size_t *bestlen)
{
	const struct amd_section_header *sh;
	const struct amd_patch_header *ph;
	const struct amd_equiv_entry *eq;
	uint32_t magic;
	uint16_t want = 0;
	bool found = false;

	if ((size_t)(end - p) < sizeof(magic) + sizeof(*sh))
		return (NULL);
	memcpy(&magic, p, sizeof(magic));
	if (magic != AMD_CONTAINER_MAGIC)
		return (NULL);
	p += sizeof(magic);

	sh = (const struct amd_section_header *)p;
	if (sh->type != AMD_SECTION_EQUIV)
		return (NULL);
	p += sizeof(*sh);
	if (sh->size > (size_t)(end - p))
		return (NULL);

	for (eq = (const struct amd_equiv_entry *)p;
	     (const uint8_t *)(eq + 1) <= p + sh->size;
	     eq++)
	{
		if (eq->installed_cpu == 0)
			break;
		if (eq->installed_cpu == sig) {
			want = eq->equiv_id;
			found = true;
			break;
		}
	}
	p += sh->size;

	while ((size_t)(end - p) >= sizeof(*sh)) {
		sh = (const struct amd_section_header *)p;
		if (sh->type != AMD_SECTION_PATCH)
			break;
		p += sizeof(*sh);
		if (sh->size > (size_t)(end - p) || sh->size < sizeof(*ph))
			return (NULL);

		ph = (const struct amd_patch_header *)p;
		if (found && ph->processor_rev_id == want &&
		    (*bestp == NULL || ph->patch_id > (*bestp)->patch_id)) {
			*bestp = ph;
			*bestlen = sh->size;
		}
		p += sh->size;
	}

	return (p);
}

/*
 * Find the image the loader preloaded, pick the patch for this CPU and stage
 * it.
 */
static void
ucode_amd_stage(void)
{
	const struct amd_patch_header *best = NULL;
	const uint8_t *p, *end;
	size_t bestlen = 0;
	caddr_t mod, info;
	uint32_t sig, regs[4];
	size_t len;

	KKASSERT(ucode_vendor_id == CPU_VENDOR_AMD);

	mod = preload_search_by_type("cpu_microcode");
	if (mod == NULL)
		return;
	info = preload_search_info(mod, MODINFO_ADDR);
	if (info == NULL)
		return;
	p = *(const uint8_t **)info;
	info = preload_search_info(mod, MODINFO_SIZE);
	if (info == NULL)
		return;
	len = *(const size_t *)info;
	if (p == NULL || len == 0)
		return;
	end = p + len;

	do_cpuid(1, regs);
	sig = regs[0];

	while (p != NULL && p < end)
		p = ucode_amd_scan(p, end, sig, &best, &bestlen);

	if (best == NULL) {
		kprintf("ucode: no AMD microcode for CPU signature %#x\n", sig);
		return;
	}
	if (bestlen > sizeof(ucode_stage)) {
		kprintf("ucode: AMD patch %#x is %zu bytes, larger than the "
			"staging buffer\n", best->patch_id, bestlen);
		return;
	}

	memcpy(ucode_stage, best, bestlen);
	ucode_stage_len = bestlen;
	ucode_stage_rev = best->patch_id;
}

static void
ucode_amd_apply(void)
{
	uint64_t before, after;
	uint32_t regs[4];

	KKASSERT(ucode_vendor_id == CPU_VENDOR_AMD);

	if (ucode_stage_len == 0)
		return;

	before = rdmsr(MSR_AMD_PATCH_LEVEL);
	if (before >= ucode_stage_rev)
		return;

	wrmsr(MSR_AMD_PATCH_LOADER, (uintptr_t)ucode_stage);
	do_cpuid(0, regs);		/* serialize */
	after = rdmsr(MSR_AMD_PATCH_LEVEL);

	if (after != before) {
		kprintf("ucode: cpu%d microcode %#jx -> %#jx\n",
			mycpuid, (uintmax_t)before, (uintmax_t)after);
	} else {
		kprintf("ucode: cpu%d microcode %#jx unchanged, wanted %#x\n",
			mycpuid, (uintmax_t)before, ucode_stage_rev);
	}
}

/*
 * Update data selected for this CPU; applied in place, where the loader has
 * page-aligned it and each patch sits at a multiple of 16 bytes in the file.
 */
static const void *ucode_intel_ptr;
static uint32_t ucode_intel_rev;

static uint32_t
ucode_sum32(const void *buf, size_t len)
{
	const uint32_t *p = buf;
	uint32_t sum = 0;
	size_t i;

	for (i = 0; i < len / sizeof(uint32_t); i++)
		sum += p[i];
	return (sum);
}

/*
 * Check one patch: the header is sane, the patch fits in the file, and the
 * header plus the update data sum to zero.  Returns 0 on success.
 */
static int
ucode_intel_verify(const uint8_t *p, size_t resid)
{
	const struct intel_ucode_header *hdr = (const void *)p;
	uint32_t data_size, total_size;

	if (resid < sizeof(*hdr))
		return (-1);
	if (hdr->header_version != INTEL_HEADER_VERSION)
		return (-1);
	data_size = hdr->data_size;
	total_size = hdr->total_size;
	if (data_size == 0)
		data_size = INTEL_DEFAULT_DATA_SIZE;
	if (total_size == 0)
		total_size = INTEL_DEFAULT_DATA_SIZE + sizeof(*hdr);
	if (total_size % 16 != 0 || resid < total_size ||
	    (size_t)total_size < data_size + sizeof(*hdr))
		return (-1);

	if (ucode_sum32(hdr, data_size + sizeof(*hdr)) != 0)
		return (-1);
	return (0);
}

/*
 * Walk one patch looking for an update matching this CPU, either by the
 * signature in the patch header or by an entry in the extended signature
 * table.  Returns the end of the patch so the caller can move on to the next
 * one, or NULL if the data stops making sense.
 */
static const uint8_t *
ucode_intel_scan(const uint8_t *p, const uint8_t *end, uint32_t sig,
		 const uint32_t flags, const struct intel_ucode_header **bestp)
{
	const struct intel_ucode_ext_table *et;
	const struct intel_ucode_ext_sig *es;
	const struct intel_ucode_header *hdr;
	uint32_t data_size, et_size, i;

	if (ucode_intel_verify(p, end - p) != 0)
		return (NULL);
	hdr = (const struct intel_ucode_header *)p;
	data_size = hdr->data_size;
	if (data_size == 0)
		data_size = INTEL_DEFAULT_DATA_SIZE;
	p += hdr->total_size != 0 ? hdr->total_size :
	    INTEL_DEFAULT_DATA_SIZE + sizeof(*hdr);

	if (hdr->processor_signature == sig &&
	    (hdr->processor_flags & flags) != 0 &&
	    (*bestp == NULL || hdr->update_revision > (*bestp)->update_revision))
		*bestp = hdr;

	if (hdr->total_size > data_size + sizeof(*hdr)) {
		et = (const void *)((const uint8_t *)(hdr + 1) + data_size);
		et_size = hdr->total_size - (data_size + sizeof(*hdr));
		if (et_size < sizeof(*et) ||
		    et_size < sizeof(*et) + et->count * sizeof(*es) ||
		    ucode_sum32(et, sizeof(*et) + et->count * sizeof(*es)) != 0)
			return (NULL);

		for (i = 0; i < et->count; i++) {
			es = (const struct intel_ucode_ext_sig *)((const uint8_t *)(et + 1) + i * sizeof(*es));
			if (es->signature == sig &&
			    (es->processor_flags & flags) != 0 &&
			    (*bestp == NULL ||
			     hdr->update_revision > (*bestp)->update_revision))
				*bestp = hdr;
		}
	}

	return (p);
}

/*
 * Find the image the loader preloaded, pick the patch for this CPU and
 * record its update data for ucode_apply().  The patch is applied in place,
 * so the loader must have page-aligned the file, and the patch itself must
 * start at a multiple of 16 bytes within the file, as verified above.
 */
static void
ucode_intel_stage(void)
{
	const struct intel_ucode_header *best = NULL;
	const uint8_t *p, *end;
	uint64_t platform;
	uint32_t sig, flags, regs[4];
	size_t len;
	caddr_t mod, info;

	KKASSERT(ucode_vendor_id == CPU_VENDOR_INTEL);

	mod = preload_search_by_type("cpu_microcode");
	if (mod == NULL)
		return;
	info = preload_search_info(mod, MODINFO_ADDR);
	if (info == NULL)
		return;
	p = *(const uint8_t **)info;
	info = preload_search_info(mod, MODINFO_SIZE);
	if (info == NULL)
		return;
	len = *(const size_t *)info;
	if (p == NULL || len == 0)
		return;
	end = p + len;

	do_cpuid(1, regs);
	sig = regs[0];

	/*
	 * MSR_IA32_PLATFORM_ID bits 52:50 give the platform ID bit this CPU
	 * supports; a patch must list that bit in its processor flags.
	 * Under hypervisors the MSR may not exist, so fall back to matching
	 * the signature alone.
	 */
	if (rdmsr_safe(MSR_IA32_PLATFORM_ID, &platform) != 0)
		flags = 0xffffffff;	/* match the signature alone */
	else
		flags = 1U << ((platform >> 50) & 7);

	while (p != NULL && p < end)
		p = ucode_intel_scan(p, end, sig, flags, &best);

	if (p == NULL) {
		kprintf("ucode: Intel microcode verification failed\n");
		return;
	}
	if (best == NULL) {
		kprintf("ucode: no Intel microcode for CPU signature %#x\n", sig);
		return;
	}
	ucode_intel_ptr = best + 1;	/* the CPU is given the update data */
	ucode_intel_rev = best->update_revision;
	if ((uintptr_t)ucode_intel_ptr & 15) {
		kprintf("ucode: Intel patch %#x is not 16-byte aligned; "
			"update the boot loader\n", ucode_intel_rev);
		ucode_intel_ptr = NULL;
	}
}

static void
ucode_intel_apply(void)
{
	uint64_t before, after;
	uint32_t regs[4];

	KKASSERT(ucode_vendor_id == CPU_VENDOR_INTEL);

	if (ucode_intel_ptr == NULL)
		return;

	/* The current revision is in the high dword. */
	if (rdmsr_safe(MSR_BIOS_SIGN, &before) != 0)
		return;
	before >>= 32;
	if (before >= ucode_intel_rev)
		return;

	/*
	 * Flush caches first to work around seemingly undocumented errata
	 * applying to some Broadwell CPUs, then apply the update.
	 */
	wbinvd();
	if (wrmsr_safe(MSR_BIOS_UPDT_TRIG, (uintptr_t)ucode_intel_ptr) != 0)
		return;

	/*
	 * Clear the revision and serialize the instruction flow, so that
	 * the updated revision can be read back.
	 */
	wrmsr_safe(MSR_BIOS_SIGN, 0);
	do_cpuid(1, regs);
	do_cpuid(1, regs);
	if (rdmsr_safe(MSR_BIOS_SIGN, &after) != 0)
		return;
	after >>= 32;

	if (after != before) {
		kprintf("ucode: cpu%d microcode %#jx -> %#jx\n",
			mycpuid, (uintmax_t)before, (uintmax_t)after);
	} else {
		kprintf("ucode: cpu%d microcode %#jx unchanged, wanted %#x\n",
			mycpuid, (uintmax_t)before, ucode_intel_rev);
	}
}

/*
 * Hand the staged patch to this CPU.
 */
void
ucode_apply(void)
{
	switch (ucode_vendor_id) {
	case CPU_VENDOR_AMD:
		ucode_amd_apply();
		break;
	case CPU_VENDOR_INTEL:
		ucode_intel_apply();
		break;
	default:
		break;
	}
}

/*
 * Called from the BSP before identify_cpu(), which is the last moment at
 * which an update can still change what the kernel believes the CPU can do.
 */
void
ucode_load_bsp(void)
{
	ucode_identify_vendor();

	switch (ucode_vendor_id) {
	case CPU_VENDOR_AMD:
		ucode_amd_stage();
		break;
	case CPU_VENDOR_INTEL:
		ucode_intel_stage();
		break;
	default:
		break;
	}

	ucode_apply();
}
