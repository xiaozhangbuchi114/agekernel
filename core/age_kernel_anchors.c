#include "age/kernel_anchors.h"

#include "age/kernel_task.h"

#define AGE_KERNEL_ANCHOR_IMAGE_ALIGN (2ULL * 1024ULL * 1024ULL)
/* arm64 KASLR places the kernel image anywhere in the kernel half of the VA
 * space (hundreds of GiB for 39-bit VA), so the slide is not a small offset. */
#define AGE_KERNEL_ANCHOR_MAX_SLIDE (1ULL << 40)
#define AGE_KERNEL_ANCHOR_MAX_DRAM_SHIFT (1ULL << 32)

static bool age_kernel_anchor_flags_valid(uint32_t flags)
{
    uint32_t known = AGE_KERNEL_ANCHOR_HAS_PHYS_BASE |
                     AGE_KERNEL_ANCHOR_HAS_KIMAGE_VOFFSET |
                     AGE_KERNEL_ANCHOR_HAS_MEMSTART_ADDR |
                     AGE_KERNEL_ANCHOR_SCAN_PHYS_BASE;

    return !(flags & ~known);
}

static bool age_kernel_anchor_add(uint64_t left, uint64_t right,
                                    uint64_t *result)
{
    if (!result || left > UINT64_MAX - right)
        return false;
    *result = left + right;
    return true;
}

static bool age_kernel_anchor_sub(uint64_t left, uint64_t right,
                                    uint64_t *result)
{
    if (!result || left < right)
        return false;
    *result = left - right;
    return true;
}

age_status_t age_kernel_anchors_validate(
    const struct age_kernel_anchors *anchors)
{
    if (!anchors || anchors->magic != AGE_KERNEL_ANCHORS_MAGIC ||
        anchors->version != AGE_KERNEL_ANCHORS_VERSION ||
        anchors->struct_size != AGE_KERNEL_ANCHORS_SIZE ||
        !age_kernel_anchor_flags_valid(anchors->flags))
        return AGE_EINVAL;
    if (anchors->build_id_size > AGE_KERNEL_BUILD_ID_SIZE ||
        !anchors->text_link_va ||
        (anchors->text_link_va & (AGE_KERNEL_ANCHOR_IMAGE_ALIGN - 1U)))
        return AGE_EINVAL;
    if (!(anchors->flags & AGE_KERNEL_ANCHOR_HAS_PHYS_BASE) ||
        !anchors->kernel_phys_base ||
        (anchors->kernel_phys_base & (AGE_KERNEL_ANCHOR_IMAGE_ALIGN - 1U)))
        return AGE_EINVAL;
    if (!(anchors->flags & AGE_KERNEL_ANCHOR_HAS_KIMAGE_VOFFSET) ||
        !anchors->kimage_voffset_va ||
        anchors->kimage_voffset_va < anchors->text_link_va)
        return AGE_EINVAL;
    if ((anchors->flags & AGE_KERNEL_ANCHOR_HAS_MEMSTART_ADDR) &&
        (!anchors->memstart_addr_va ||
         anchors->memstart_addr_va < anchors->text_link_va))
        return AGE_EINVAL;
    if (anchors->flags & AGE_KERNEL_ANCHOR_SCAN_PHYS_BASE) {
        if (!anchors->kernel_phys_scan_start ||
            !anchors->kernel_phys_scan_end ||
            anchors->kernel_phys_scan_end <=
                anchors->kernel_phys_scan_start ||
            (anchors->kernel_phys_scan_start &
             (AGE_KERNEL_ANCHOR_IMAGE_ALIGN - 1U)) ||
            (anchors->kernel_phys_scan_end &
             (AGE_KERNEL_ANCHOR_IMAGE_ALIGN - 1U)))
            return AGE_EINVAL;
    }
    return AGE_OK;
}

static age_status_t age_kernel_anchor_read_value(
    age_phys_read_fn read,
    void *context,
    uint64_t physical,
    uint64_t *value_out)
{
    if (!read || !value_out)
        return AGE_EINVAL;
    return read(context, physical, value_out, sizeof(*value_out));
}

static age_status_t age_kernel_anchor_try_phys_base(
    const struct age_kernel_profile *link_profile,
    const struct age_kernel_anchors *anchors,
    age_phys_read_fn read,
    void *context,
    uint64_t phys_base,
    struct age_kernel_profile *runtime_out)
{
    uint64_t variable_offset;
    uint64_t variable_pa;
    uint64_t runtime_voffset;
    uint64_t runtime_text_va;
    uint64_t slide;
    struct age_kernel_profile profile;
    age_status_t status;

    if (!phys_base || (phys_base & (AGE_KERNEL_ANCHOR_IMAGE_ALIGN - 1U)))
        return AGE_EINVAL;
    if (!age_kernel_anchor_sub(anchors->kimage_voffset_va,
                                 anchors->text_link_va, &variable_offset))
        return AGE_ECORRUPT;
    if (!age_kernel_anchor_add(phys_base, variable_offset, &variable_pa))
        return AGE_ECORRUPT;
    status = age_kernel_anchor_read_value(read, context, variable_pa,
                                           &runtime_voffset);
    if (status != AGE_OK)
        return status;
    if (!runtime_voffset ||
        !age_kernel_anchor_add(phys_base, runtime_voffset,
                                 &runtime_text_va) ||
        runtime_text_va < anchors->text_link_va)
        return AGE_ECORRUPT;
    slide = runtime_text_va - anchors->text_link_va;
    if ((slide & (AGE_KERNEL_ANCHOR_IMAGE_ALIGN - 1U)) ||
        slide > AGE_KERNEL_ANCHOR_MAX_SLIDE)
        return AGE_ECORRUPT;

    profile = *link_profile;
    profile.kimage_vaddr = runtime_text_va;
    profile.kimage_voffset = runtime_voffset;
    if (slide) {
        if (!age_kernel_anchor_add(profile.init_task_va, slide,
                                     &profile.init_task_va) ||
            (profile.modules_head_va &&
             !age_kernel_anchor_add(profile.modules_head_va, slide,
                                      &profile.modules_head_va)))
            return AGE_ECORRUPT;
    }
    if (phys_base != anchors->kernel_phys_base) {
        if (phys_base > anchors->kernel_phys_base)
            status = age_kernel_anchor_add(
                profile.kernel_root_pa,
                phys_base - anchors->kernel_phys_base,
                &profile.kernel_root_pa) ? AGE_OK : AGE_ECORRUPT;
        else
            status = age_kernel_anchor_sub(
                profile.kernel_root_pa,
                anchors->kernel_phys_base - phys_base,
                &profile.kernel_root_pa) ? AGE_OK : AGE_ECORRUPT;
        if (status != AGE_OK)
            return status;
    }
    if (anchors->flags & AGE_KERNEL_ANCHOR_HAS_MEMSTART_ADDR) {
        uint64_t memstart_offset;
        uint64_t memstart_pa;
        uint64_t memstart;
        uint64_t sum;
        uint64_t page_offset;

        if (!age_kernel_anchor_sub(anchors->memstart_addr_va,
                                     anchors->text_link_va, &memstart_offset) ||
            !age_kernel_anchor_add(phys_base, memstart_offset,
                                     &memstart_pa))
            return AGE_ECORRUPT;
        status = age_kernel_anchor_read_value(read, context, memstart_pa,
                                               &memstart);
        if (status != AGE_OK)
            return status;
        if (!memstart ||
            memstart > profile.physical_end ||
            memstart + AGE_KERNEL_ANCHOR_MAX_DRAM_SHIFT <
                profile.physical_start)
            return AGE_ECORRUPT;
        if (!age_kernel_anchor_add(profile.physical_start,
                                     profile.page_offset, &sum) ||
            !age_kernel_anchor_sub(sum, memstart, &page_offset))
            return AGE_ECORRUPT;
        profile.page_offset = page_offset;
    }
    if (age_kernel_profile_validate(&profile) != AGE_OK)
        return AGE_EINVAL;
    status = age_kernel_profile_probe(&profile, read, context);
    if (status != AGE_OK)
        return status;
    *runtime_out = profile;
    return AGE_OK;
}

age_status_t age_kernel_anchors_relocate(
    const struct age_kernel_profile *link_profile,
    const struct age_kernel_anchors *anchors,
    age_phys_read_fn read,
    void *context,
    struct age_kernel_profile *runtime_profile_out)
{
    struct age_kernel_profile candidate;
    struct age_kernel_profile found;
    bool have_found = false;
    age_status_t status;

    if (!link_profile || !anchors || !read || !runtime_profile_out ||
        age_kernel_profile_validate(link_profile) != AGE_OK ||
        age_kernel_anchors_validate(anchors) != AGE_OK)
        return AGE_EINVAL;
    if (anchors->build_id_size &&
        (!(link_profile->flags & AGE_KERNEL_PROFILE_HAS_BUILD_ID) ||
         link_profile->build_id_size != anchors->build_id_size ||
         !age_kernel_profile_build_id_equal(link_profile,
                                              anchors->build_id,
                                              anchors->build_id_size)))
        return AGE_EVERSION;

    status = age_kernel_anchor_try_phys_base(
        link_profile, anchors, read, context, anchors->kernel_phys_base,
        &found);
    if (status == AGE_OK) {
        *runtime_profile_out = found;
        return AGE_OK;
    }
    if (!(anchors->flags & AGE_KERNEL_ANCHOR_SCAN_PHYS_BASE))
        return status;

    {
        uint64_t address = anchors->kernel_phys_scan_start;

        while (address < anchors->kernel_phys_scan_end) {
            if (address != anchors->kernel_phys_base) {
                status = age_kernel_anchor_try_phys_base(
                    link_profile, anchors, read, context, address,
                    &candidate);
                if (status == AGE_OK) {
                    if (have_found)
                        return AGE_ECORRUPT;
                    found = candidate;
                    have_found = true;
                }
            }
            if (address >
                anchors->kernel_phys_scan_end -
                    AGE_KERNEL_ANCHOR_IMAGE_ALIGN)
                break;
            address += AGE_KERNEL_ANCHOR_IMAGE_ALIGN;
        }
    }
    if (!have_found)
        return AGE_ENOENT;
    *runtime_profile_out = found;
    return AGE_OK;
}
