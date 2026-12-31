#include "age/xox_image.h"

_Static_assert(sizeof(struct age_xox_header) == 168,
               "XOX4.1 header layout changed");
_Static_assert(sizeof(struct age_xox_manifest) == 120,
               "XOX4.1 manifest layout changed");
_Static_assert(sizeof(struct age_xox_patch_record) == 48,
               "XOX4.1 patch layout changed");
_Static_assert(sizeof(struct age_xox_import_record) == 24,
               "XOX4.1 import layout changed");
_Static_assert(sizeof(struct age_xox_relocation_record) == 32,
               "XOX4.1 relocation layout changed");

struct age_xox_range {
    uint64_t offset;
    uint64_t size;
};

static bool age_xox_add(uint64_t left, uint64_t right, uint64_t *result)
{
    if (right > UINT64_MAX - left)
        return false;
    *result = left + right;
    return true;
}

static bool age_xox_range_valid(struct age_xox_range range,
                                  size_t blob_size,
                                  uint64_t alignment)
{
    uint64_t end;

    if (!range.size)
        /* Empty regions (typically an optional signature) only need their offset within the image. */
        return range.offset <= blob_size;
    if (!alignment || range.offset % alignment)
        return false;
    return age_xox_add(range.offset, range.size, &end) &&
           end <= blob_size;
}

static bool age_xox_ranges_overlap(struct age_xox_range left,
                                     struct age_xox_range right)
{
    uint64_t left_end;
    uint64_t right_end;

    if (!left.size || !right.size)
        return false;
    if (!age_xox_add(left.offset, left.size, &left_end) ||
        !age_xox_add(right.offset, right.size, &right_end))
        return true;
    return left.offset < right_end && right.offset < left_end;
}

static bool age_xox_name_valid(const char *name)
{
    uint32_t index;

    for (index = 0; index < AGE_NAME_MAX; ++index) {
        if (!name[index])
            return index != 0;
    }
    return false;
}

static bool age_xox_patch_mode_valid(uint32_t mode)
{
    return mode == AGE_PATCH_BEFORE || mode == AGE_PATCH_AFTER ||
           mode == AGE_PATCH_WRAP || mode == AGE_PATCH_REPLACE;
}

static bool age_xox_uuid_valid(const struct age_uuid *uuid)
{
    uint32_t index;

    for (index = 0; index < sizeof(uuid->bytes); ++index) {
        if (uuid->bytes[index])
            return true;
    }
    return false;
}

static bool age_xox_hash_valid(const uint8_t *hash, size_t size)
{
    size_t index;

    for (index = 0; index < size; ++index) {
        if (hash[index])
            return true;
    }
    return false;
}

static uint64_t age_xox_section_size(const struct age_xox_header *header,
                                       uint32_t section)
{
    switch (section) {
    case AGE_XOX_SECTION_TEXT:
        return header->text_size;
    case AGE_XOX_SECTION_RODATA:
        return header->rodata_size;
    case AGE_XOX_SECTION_DATA:
        return header->data_size + header->bss_size;
    default:
        return 0;
    }
}

static uint32_t age_xox_relocation_width(uint32_t type)
{
    switch (type) {
    case AGE_XOX_RELOC_ABS64:
        return 8;
    case AGE_XOX_RELOC_PREL32:
    case AGE_XOX_RELOC_CALL26:
    case AGE_XOX_RELOC_JUMP26:
    case AGE_XOX_RELOC_ADR_PREL_PG_HI21:
    case AGE_XOX_RELOC_ADD_ABS_LO12_NC:
    case AGE_XOX_RELOC_LDST8_ABS_LO12_NC:
    case AGE_XOX_RELOC_LDST16_ABS_LO12_NC:
    case AGE_XOX_RELOC_LDST32_ABS_LO12_NC:
    case AGE_XOX_RELOC_LDST64_ABS_LO12_NC:
    case AGE_XOX_RELOC_LDST128_ABS_LO12_NC:
        return 4;
    default:
        return 0;
    }
}

static bool age_xox_instruction_relocation(uint32_t type)
{
    return type == AGE_XOX_RELOC_CALL26 ||
           type == AGE_XOX_RELOC_JUMP26 ||
           type == AGE_XOX_RELOC_ADR_PREL_PG_HI21 ||
           type == AGE_XOX_RELOC_ADD_ABS_LO12_NC ||
           type == AGE_XOX_RELOC_LDST8_ABS_LO12_NC ||
           type == AGE_XOX_RELOC_LDST16_ABS_LO12_NC ||
           type == AGE_XOX_RELOC_LDST32_ABS_LO12_NC ||
           type == AGE_XOX_RELOC_LDST64_ABS_LO12_NC ||
           type == AGE_XOX_RELOC_LDST128_ABS_LO12_NC;
}

static uint32_t age_xox_checksum(const uint8_t *bytes, size_t size)
{
    const size_t checksum_offset = offsetof(struct age_xox_header, checksum);
    uint32_t hash = 2166136261U;
    size_t index;

    for (index = 0; index < size; ++index) {
        uint8_t value = bytes[index];

        if (index >= checksum_offset &&
            index < checksum_offset + sizeof(uint32_t))
            value = 0;
        hash ^= value;
        hash *= 16777619U;
    }
    return hash;
}

static age_status_t age_xox_validate_patches(
    const struct age_xox_header *header,
    const struct age_xox_patch_record *patches)
{
    uint32_t index;

    if (!!header->patch_count != !!(header->flags & AGE_XOX_IMAGE_PATCH))
        return AGE_ECORRUPT;
    for (index = 0; index < header->patch_count; ++index) {
        const struct age_xox_patch_record *patch = &patches[index];

        if (!patch->interface_major || !patch->method_id ||
            !age_xox_patch_mode_valid(patch->mode) ||
            patch->function_offset >= header->text_size ||
            patch->function_offset % 4)
            return AGE_ECORRUPT;
        if (patch->context_offset != AGE_XOX_CONTEXT_NONE &&
            patch->context_offset >= age_xox_section_size(
                header, AGE_XOX_SECTION_DATA))
            return AGE_ECORRUPT;
    }
    return AGE_OK;
}

static age_status_t age_xox_validate_imports(
    const struct age_xox_header *header,
    const struct age_xox_import_record *imports)
{
    uint32_t index;

    for (index = 0; index < header->import_count; ++index) {
        const struct age_xox_import_record *import = &imports[index];

        if (!age_xox_uuid_valid(&import->service_uuid) ||
            !age_version_major(import->minimum_version) || import->flags)
            return AGE_ECORRUPT;
    }
    return AGE_OK;
}

static age_status_t age_xox_validate_relocations(
    const struct age_xox_header *header,
    const struct age_xox_relocation_record *relocations)
{
    uint32_t index;

    for (index = 0; index < header->relocation_count; ++index) {
        const struct age_xox_relocation_record *relocation =
            &relocations[index];
        uint64_t target_size = age_xox_section_size(
            header, relocation->target_section);
        uint32_t width = age_xox_relocation_width(relocation->type);

        if (!target_size || !width || relocation->offset % width ||
            relocation->offset > target_size ||
            width > target_size - relocation->offset)
            return AGE_ECORRUPT;
        if (age_xox_instruction_relocation(relocation->type) &&
            relocation->target_section != AGE_XOX_SECTION_TEXT)
            return AGE_ECORRUPT;
        if ((relocation->type == AGE_XOX_RELOC_CALL26 ||
             relocation->type == AGE_XOX_RELOC_JUMP26) &&
            (relocation->symbol_kind != AGE_XOX_SYMBOL_SECTION ||
             relocation->symbol_index != AGE_XOX_SECTION_TEXT))
            return AGE_ECORRUPT;
        switch (relocation->symbol_kind) {
        case AGE_XOX_SYMBOL_SECTION:
            if (!age_xox_section_size(header, relocation->symbol_index))
                return AGE_ECORRUPT;
            break;
        case AGE_XOX_SYMBOL_IMPORT:
            if (relocation->symbol_index >= header->import_count)
                return AGE_ECORRUPT;
            break;
        case AGE_XOX_SYMBOL_RUNTIME:
            if (relocation->symbol_index)
                return AGE_ECORRUPT;
            break;
        default:
            return AGE_ECORRUPT;
        }
    }
    return AGE_OK;
}

age_status_t age_xox_image_parse(const void *blob, size_t blob_size,
                                     struct age_xox_image_view *view_out)
{
    const uint8_t *bytes = blob;
    const struct age_xox_header *header;
    const struct age_xox_manifest *manifest;
    const struct age_xox_patch_record *patches = NULL;
    const struct age_xox_import_record *imports = NULL;
    const struct age_xox_relocation_record *relocations = NULL;
    struct age_xox_range ranges[8];
    uint64_t patch_table_size;
    uint64_t import_table_size;
    uint64_t relocation_table_size;
    uint32_t left;
    uint32_t right;
    age_status_t status;

    if (!blob || !view_out || blob_size < sizeof(*header))
        return AGE_EINVAL;
    header = blob;
    if (header->magic != AGE_XOX_MAGIC ||
        header->header_size != sizeof(*header) ||
        header->format_version != AGE_XOX_FORMAT_VERSION ||
        age_version_major(header->required_abi_version) != AGE_ABI_MAJOR ||
        header->required_abi_version > AGE_ABI_VERSION ||
        header->architecture != AGE_XOX_ARCH_AARCH64 ||
        header->image_size != blob_size || !header->text_size ||
        header->data_size > UINT64_MAX - header->bss_size ||
        header->entry_offset >= header->text_size ||
        header->entry_offset % 4 ||
        header->manifest_size != sizeof(*manifest) || header->reserved ||
        header->signature_size > AGE_XOX_SIGNATURE_MAX)
        return AGE_ECORRUPT;
    if (header->patch_count > AGE_PATCH_MAX_OPERATIONS ||
        header->import_count > AGE_XOX_IMPORT_MAX ||
        header->relocation_count > AGE_XOX_RELOCATION_MAX)
        return AGE_ECORRUPT;
    patch_table_size = (uint64_t)header->patch_count * sizeof(*patches);
    import_table_size = (uint64_t)header->import_count * sizeof(*imports);
    relocation_table_size =
        (uint64_t)header->relocation_count * sizeof(*relocations);
    ranges[0] = (struct age_xox_range){header->text_offset,
                                         header->text_size};
    ranges[1] = (struct age_xox_range){header->rodata_offset,
                                         header->rodata_size};
    ranges[2] = (struct age_xox_range){header->data_offset,
                                         header->data_size};
    ranges[3] = (struct age_xox_range){header->manifest_offset,
                                         header->manifest_size};
    ranges[4] = (struct age_xox_range){header->patch_table_offset,
                                         patch_table_size};
    ranges[5] = (struct age_xox_range){header->import_table_offset,
                                         import_table_size};
    ranges[6] = (struct age_xox_range){header->relocation_table_offset,
                                         relocation_table_size};
    ranges[7] = (struct age_xox_range){header->signature_offset,
                                         header->signature_size};
    if (!age_xox_range_valid(ranges[0], blob_size, 16) ||
        !age_xox_range_valid(ranges[1], blob_size, 8) ||
        !age_xox_range_valid(ranges[2], blob_size, 8) ||
        !age_xox_range_valid(ranges[3], blob_size, 8) ||
        !age_xox_range_valid(ranges[4], blob_size, 8) ||
        !age_xox_range_valid(ranges[5], blob_size, 8) ||
        !age_xox_range_valid(ranges[6], blob_size, 8) ||
        !age_xox_range_valid(ranges[7], blob_size, 8))
        return AGE_ECORRUPT;
    if (header->text_offset < header->header_size)
        return AGE_ECORRUPT;
    for (left = 0; left < 8; ++left) {
        if (ranges[left].size && ranges[left].offset < header->header_size)
            return AGE_ECORRUPT;
    }
    for (left = 0; left < 8; ++left) {
        for (right = left + 1; right < 8; ++right) {
            if (age_xox_ranges_overlap(ranges[left], ranges[right]))
                return AGE_ECORRUPT;
        }
    }
    manifest = (const struct age_xox_manifest *)(bytes +
                                                    header->manifest_offset);
    if (!age_xox_uuid_valid(&manifest->identity.uuid) ||
        !age_xox_hash_valid(manifest->identity.build_hash,
                              sizeof(manifest->identity.build_hash)) ||
        !age_xox_name_valid(manifest->name) ||
        manifest->watchdog_timeout_ns == 0 || manifest->reserved ||
        manifest->flags & ~AGE_XOX_MANIFEST_STATEFUL_UPDATE ||
        ((manifest->flags & AGE_XOX_MANIFEST_STATEFUL_UPDATE) &&
         header->required_abi_version < age_version(4U, 4U)))
        return AGE_ECORRUPT;
    if (header->signature_offset + header->signature_size != blob_size ||
        header->checksum != age_xox_checksum(
            bytes, (size_t)header->signature_offset))
        return AGE_ECORRUPT;
    if (header->patch_count) {
        patches = (const struct age_xox_patch_record *)(
            bytes + header->patch_table_offset);
    }
    if (header->import_count) {
        imports = (const struct age_xox_import_record *)(
            bytes + header->import_table_offset);
    }
    if (header->relocation_count) {
        relocations = (const struct age_xox_relocation_record *)(
            bytes + header->relocation_table_offset);
    }
    status = age_xox_validate_patches(header, patches);
    if (status != AGE_OK)
        return status;
    status = age_xox_validate_imports(header, imports);
    if (status != AGE_OK)
        return status;
    status = age_xox_validate_relocations(header, relocations);
    if (status != AGE_OK)
        return status;
    view_out->header = header;
    view_out->manifest = manifest;
    view_out->patches = patches;
    view_out->imports = imports;
    view_out->relocations = relocations;
    view_out->text = bytes + header->text_offset;
    view_out->rodata = header->rodata_size ? bytes + header->rodata_offset : NULL;
    view_out->data = header->data_size ? bytes + header->data_offset : NULL;
    view_out->signature = bytes + header->signature_offset;
    return AGE_OK;
}
