#ifndef AGE_KERNEL_ANCHORS_H
#define AGE_KERNEL_ANCHORS_H

#include "age/kernel_profile.h"
#include "age/physmem.h"

#define AGE_KERNEL_ANCHORS_MAGIC 0x414B4741U
#define AGE_KERNEL_ANCHORS_VERSION age_version(1, 0)
#define AGE_KERNEL_ANCHORS_SIZE 128U

enum age_kernel_anchor_flags {
    AGE_KERNEL_ANCHOR_HAS_PHYS_BASE = 1U << 0,
    AGE_KERNEL_ANCHOR_HAS_KIMAGE_VOFFSET = 1U << 1,
    AGE_KERNEL_ANCHOR_HAS_MEMSTART_ADDR = 1U << 2,
    AGE_KERNEL_ANCHOR_SCAN_PHYS_BASE = 1U << 3,
};

/*
 * Runtime KASLR anchors generated from the same vmlinux as the static
 * kernel_profile.  All virtual addresses here are link-time addresses:
 * resident converts them to physical offsets relative to _text, then reads
 * runtime values from the live kernel image.
 */
struct age_kernel_anchors {
    uint32_t magic;
    uint32_t version;
    uint32_t struct_size;
    uint32_t flags;
    uint64_t text_link_va;
    uint64_t kernel_phys_base;
    uint64_t kernel_phys_scan_start;
    uint64_t kernel_phys_scan_end;
    uint64_t kimage_voffset_va;
    uint64_t memstart_addr_va;
    uint8_t build_id[AGE_KERNEL_BUILD_ID_SIZE];
    uint8_t build_id_size;
    uint8_t reserved0[3];
    uint32_t reserved1;
    uint64_t reserved2[3];
};

_Static_assert(sizeof(struct age_kernel_anchors) == AGE_KERNEL_ANCHORS_SIZE,
               "Arrogance kernel anchor ABI changed");

age_status_t age_kernel_anchors_validate(
    const struct age_kernel_anchors *anchors);

/*
 * Resolve KASLR and produce a relocated profile copy.  The input profile is
 * never modified; callers should reject the result and fall back if any
 * validation or anchoring step fails.
 */
age_status_t age_kernel_anchors_relocate(
    const struct age_kernel_profile *link_profile,
    const struct age_kernel_anchors *anchors,
    age_phys_read_fn read,
    void *context,
    struct age_kernel_profile *runtime_profile_out);

#endif
