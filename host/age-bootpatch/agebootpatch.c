#include "agebootpatch.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define AGEBOOTPATCH_BOOT_PAGE_SIZE 4096U
#define AGEBOOTPATCH_BOOT_V3_HEADER_SIZE 1580U
#define AGEBOOTPATCH_BOOT_V4_HEADER_SIZE 1584U
#define AGEBOOTPATCH_BOOT_KERNEL_SIZE_OFFSET 8U
#define AGEBOOTPATCH_BOOT_RAMDISK_SIZE_OFFSET 12U
#define AGEBOOTPATCH_BOOT_HEADER_SIZE_OFFSET 20U
#define AGEBOOTPATCH_BOOT_HEADER_VERSION_OFFSET 40U
#define AGEBOOTPATCH_BOOT_SIGNATURE_SIZE_OFFSET 1580U

#define AGEBOOTPATCH_ARM64_IMAGE_HEADER_SIZE 64U
#define AGEBOOTPATCH_ARM64_IMAGE_MAGIC 0x644d5241U
#define AGEBOOTPATCH_FIRMWARE_OUTER_SIZE 0x4000U
#define AGEBOOTPATCH_FIRMWARE_HEADER_SIZE 64U
#define AGEBOOTPATCH_FIRMWARE_PREFIX_SIZE 44U
#define AGEBOOTPATCH_FIRMWARE_INNER_OFFSET 0x5000U
#define AGEBOOTPATCH_FIRMWARE_MAX_INNER_SIZE (6U * 1024U * 1024U)
#define AGEBOOTPATCH_FIRMWARE_MAGIC 0x0000315746454741ULL
#define AGEBOOTPATCH_FIRMWARE_VERSION 1U
#define AGEBOOTPATCH_FIRMWARE_ENTRY_OFFSET 0x40U
#define AGEBOOTPATCH_FIRMWARE_HOOK_WORD_OFFSET 48U
#define AGEBOOTPATCH_FIRMWARE_HOOK_OFFSET_OFFSET 52U
#define AGEBOOTPATCH_MAX_BOOT_IMAGE (512ULL * 1024ULL * 1024ULL)
#define AGEBOOTPATCH_MAX_KERNEL_WINDOW (1024ULL * 1024ULL * 1024ULL)

struct agebootpatch_boot_info {
    uint32_t header_version;
    uint32_t kernel_size;
    uint32_t ramdisk_size;
    uint32_t signature_size;
    size_t ramdisk_offset;
};

static void set_error(char *error, size_t error_size, const char *format, ...)
{
    va_list arguments;

    if (!error || error_size == 0U)
        return;
    va_start(arguments, format);
    (void)vsnprintf(error, error_size, format, arguments);
    va_end(arguments);
}

static uint32_t load_le32(const uint8_t *bytes)
{
    return (uint32_t)bytes[0] |
           ((uint32_t)bytes[1] << 8) |
           ((uint32_t)bytes[2] << 16) |
           ((uint32_t)bytes[3] << 24);
}

static void store_le32(uint8_t *bytes, uint32_t value)
{
    bytes[0] = (uint8_t)value;
    bytes[1] = (uint8_t)(value >> 8);
    bytes[2] = (uint8_t)(value >> 16);
    bytes[3] = (uint8_t)(value >> 24);
}

static void store_le64(uint8_t *bytes, uint64_t value)
{
    unsigned int index;

    for (index = 0U; index < 8U; ++index)
        bytes[index] = (uint8_t)(value >> (index * 8U));
}

static int align_up_u64(uint64_t value, uint64_t alignment, uint64_t *out)
{
    uint64_t mask;

    if (!out || alignment == 0U || (alignment & (alignment - 1U)) != 0U)
        return -1;
    mask = alignment - 1U;
    if (value > UINT64_MAX - mask)
        return -1;
    *out = (value + mask) & ~mask;
    return 0;
}

static uint32_t crc32c(const uint8_t *data, size_t size)
{
    uint32_t crc = 0xFFFFFFFFU;
    size_t index;

    for (index = 0U; index < size; ++index) {
        unsigned int bit;

        crc ^= data[index];
        for (bit = 0U; bit < 8U; ++bit)
            crc = (crc >> 1) ^
                  (0x82F63B78U & (0U - (crc & 1U)));
    }
    return ~crc;
}

static int arm64_image_ok(const uint8_t *image, size_t size)
{
    return image != NULL &&
           size >= AGEBOOTPATCH_ARM64_IMAGE_HEADER_SIZE &&
           load_le32(image + 56U) == AGEBOOTPATCH_ARM64_IMAGE_MAGIC;
}

static int resolve_config(const struct agebootpatch_config *input,
                          struct agebootpatch_config *output,
                          char *error, size_t error_size)
{
    agebootpatch_default_config(output);
    if (!input)
        return AGEBOOTPATCH_OK;
    if (input->struct_size != sizeof(*input)) {
        set_error(error, error_size, "invalid AGE bootpatch config size");
        return AGEBOOTPATCH_ERR_ARGUMENT;
    }
    if (!input->kernel_base || !input->age_load_addr ||
        !input->kernel_window ||
        input->kernel_window > AGEBOOTPATCH_MAX_KERNEL_WINDOW) {
        set_error(error, error_size, "invalid AGE bootpatch platform layout");
        return AGEBOOTPATCH_ERR_ARGUMENT;
    }
    output->kernel_base = input->kernel_base;
    output->age_load_addr = input->age_load_addr;
    output->kernel_window = input->kernel_window;
    return AGEBOOTPATCH_OK;
}

static int parse_boot_image(const uint8_t *image, size_t image_size,
                            struct agebootpatch_boot_info *info,
                            char *error, size_t error_size)
{
    uint32_t header_version;
    uint32_t header_size;
    uint32_t kernel_size;
    uint32_t ramdisk_size;
    uint32_t signature_size = 0U;
    uint64_t kernel_end;
    uint64_t ramdisk_start;
    uint64_t ramdisk_end;

    if (!image || !info || image_size < AGEBOOTPATCH_BOOT_PAGE_SIZE) {
        set_error(error, error_size,
                  "input is too small to be an Android boot image");
        return AGEBOOTPATCH_ERR_FORMAT;
    }
    if (memcmp(image, "VNDRBOOT", 8U) == 0) {
        set_error(error, error_size,
                  "vendor_boot images are not supported; select boot.img");
        return AGEBOOTPATCH_ERR_UNSUPPORTED;
    }
    if (memcmp(image, "ANDROID!", 8U) != 0) {
        set_error(error, error_size,
                  "input is not an Android boot image (missing ANDROID! magic)");
        return AGEBOOTPATCH_ERR_FORMAT;
    }

    header_version = load_le32(image + AGEBOOTPATCH_BOOT_HEADER_VERSION_OFFSET);
    header_size = load_le32(image + AGEBOOTPATCH_BOOT_HEADER_SIZE_OFFSET);
    if (header_version != 3U && header_version != 4U) {
        set_error(error, error_size,
                  "unsupported Android boot header v%u (expected v3 or v4)",
                  header_version);
        return AGEBOOTPATCH_ERR_UNSUPPORTED;
    }
    if (header_version == 3U &&
        header_size != AGEBOOTPATCH_BOOT_V3_HEADER_SIZE) {
        set_error(error, error_size,
                  "unexpected boot v3 header size %u", header_size);
        return AGEBOOTPATCH_ERR_FORMAT;
    }
    if (header_version == 4U &&
        header_size != AGEBOOTPATCH_BOOT_V4_HEADER_SIZE) {
        set_error(error, error_size,
                  "unexpected boot v4 header size %u", header_size);
        return AGEBOOTPATCH_ERR_FORMAT;
    }
    if (header_version == 4U)
        signature_size = load_le32(image +
                                   AGEBOOTPATCH_BOOT_SIGNATURE_SIZE_OFFSET);

    kernel_size = load_le32(image + AGEBOOTPATCH_BOOT_KERNEL_SIZE_OFFSET);
    ramdisk_size = load_le32(image + AGEBOOTPATCH_BOOT_RAMDISK_SIZE_OFFSET);
    if (kernel_size == 0U) {
        set_error(error, error_size, "boot image kernel is empty");
        return AGEBOOTPATCH_ERR_FORMAT;
    }

    kernel_end = (uint64_t)AGEBOOTPATCH_BOOT_PAGE_SIZE + kernel_size;
    if (kernel_end > (uint64_t)image_size) {
        set_error(error, error_size, "boot kernel extends beyond input image");
        return AGEBOOTPATCH_ERR_FORMAT;
    }
    if (align_up_u64(kernel_end, AGEBOOTPATCH_BOOT_PAGE_SIZE,
                     &ramdisk_start) != 0 ||
        ramdisk_start > (uint64_t)image_size) {
        set_error(error, error_size,
                  "boot ramdisk offset extends beyond input image");
        return AGEBOOTPATCH_ERR_FORMAT;
    }
    if ((uint64_t)ramdisk_size > (uint64_t)image_size - ramdisk_start) {
        set_error(error, error_size, "boot ramdisk extends beyond input image");
        return AGEBOOTPATCH_ERR_FORMAT;
    }
    ramdisk_end = ramdisk_start + ramdisk_size;
    if (header_version == 4U) {
        uint64_t signature_start;

        if (align_up_u64(ramdisk_end, AGEBOOTPATCH_BOOT_PAGE_SIZE,
                         &signature_start) != 0 ||
            signature_start > (uint64_t)image_size ||
            (uint64_t)signature_size >
                (uint64_t)image_size - signature_start) {
            set_error(error, error_size,
                      "boot signature extends beyond input image");
            return AGEBOOTPATCH_ERR_FORMAT;
        }
    }

    info->header_version = header_version;
    info->kernel_size = kernel_size;
    info->ramdisk_size = ramdisk_size;
    info->signature_size = signature_size;
    info->ramdisk_offset = (size_t)ramdisk_start;
    return AGEBOOTPATCH_OK;
}

static int build_age_firmware(const uint8_t *kernel, size_t kernel_size,
                              const uint8_t *outer, size_t outer_size,
                              const uint8_t *inner, size_t inner_size,
                              const struct agebootpatch_config *config,
                              uint8_t **firmware_out,
                              size_t *firmware_size_out,
                              char *error, size_t error_size)
{
    uint64_t bundle_size;
    uint64_t firmware_size64;
    size_t firmware_size;
    size_t kernel_window;
    uint8_t *firmware;
    uint8_t *outer_destination;
    uint8_t *header;
    uint32_t word0;
    uint32_t word1;
    uint32_t original_entry;
    uint32_t hooked_entry;
    size_t hook_offset;
    int64_t delta;

    if (outer_size != AGEBOOTPATCH_FIRMWARE_OUTER_SIZE) {
        set_error(error, error_size,
                  "AGE outer shell must be exactly %u bytes",
                  (unsigned int)AGEBOOTPATCH_FIRMWARE_OUTER_SIZE);
        return AGEBOOTPATCH_ERR_FORMAT;
    }
    if (inner_size == 0U ||
        inner_size > AGEBOOTPATCH_FIRMWARE_MAX_INNER_SIZE) {
        set_error(error, error_size, "AGE inner shell size is invalid");
        return AGEBOOTPATCH_ERR_FORMAT;
    }
    if (kernel_size == 0U ||
        (uint64_t)kernel_size > config->kernel_window) {
        set_error(error, error_size,
                  "kernel is %zu bytes, exceeding the %llu-byte AGE window",
                  kernel_size, (unsigned long long)config->kernel_window);
        return AGEBOOTPATCH_ERR_UNSUPPORTED;
    }
    if (!arm64_image_ok(kernel, kernel_size)) {
        set_error(error, error_size, "kernel is not an ARM64 Image");
        return AGEBOOTPATCH_ERR_FORMAT;
    }
    if (!arm64_image_ok(outer, outer_size)) {
        set_error(error, error_size, "AGE outer shell is not an ARM64 Image");
        return AGEBOOTPATCH_ERR_FORMAT;
    }
    if (!arm64_image_ok(inner, inner_size)) {
        set_error(error, error_size, "AGE inner shell is not an ARM64 Image");
        return AGEBOOTPATCH_ERR_FORMAT;
    }

    bundle_size = (uint64_t)AGEBOOTPATCH_FIRMWARE_INNER_OFFSET +
                  (uint64_t)inner_size;
    firmware_size64 = config->kernel_window + bundle_size;
    if (firmware_size64 < config->kernel_window ||
        firmware_size64 > (uint64_t)SIZE_MAX) {
        set_error(error, error_size, "AGE firmware size overflows");
        return AGEBOOTPATCH_ERR_FORMAT;
    }
    firmware_size = (size_t)firmware_size64;
    kernel_window = (size_t)config->kernel_window;

    word0 = load_le32(kernel);
    word1 = load_le32(kernel + 4U);
    if ((word0 >> 26) == 0x05U)
        hook_offset = 0U;
    else if ((word1 >> 26) == 0x05U)
        hook_offset = 4U;
    else {
        set_error(error, error_size,
                  "kernel entry does not start with an ARM64 branch");
        return AGEBOOTPATCH_ERR_FORMAT;
    }
    original_entry = load_le32(kernel + hook_offset);

    delta = (int64_t)(config->age_load_addr +
                      AGEBOOTPATCH_FIRMWARE_ENTRY_OFFSET) -
            (int64_t)(config->kernel_base + (uint64_t)hook_offset);
    if ((delta % 4) != 0 ||
        delta < -((int64_t)1 << 27) ||
        delta >= ((int64_t)1 << 27)) {
        set_error(error, error_size,
                  "AGE entry branch is out of range from the kernel entry");
        return AGEBOOTPATCH_ERR_UNSUPPORTED;
    }
    hooked_entry = 0x14000000U |
                   ((uint32_t)((uint64_t)delta >> 2) & 0x03FFFFFFU);

    firmware = (uint8_t *)calloc(1U, firmware_size);
    if (!firmware) {
        set_error(error, error_size, "out of memory for AGE firmware");
        return AGEBOOTPATCH_ERR_NOMEMORY;
    }

    memcpy(firmware, kernel, kernel_size);
    store_le32(firmware + hook_offset, hooked_entry);

    outer_destination = firmware + kernel_window;
    memcpy(outer_destination, outer, outer_size);
    store_le64(outer_destination + 16U, bundle_size);

    header = outer_destination + AGEBOOTPATCH_FIRMWARE_OUTER_SIZE;
    store_le64(header + 0U, AGEBOOTPATCH_FIRMWARE_MAGIC);
    store_le32(header + 8U, AGEBOOTPATCH_FIRMWARE_VERSION);
    store_le32(header + 12U, AGEBOOTPATCH_FIRMWARE_HEADER_SIZE);
    store_le64(header + 16U, bundle_size);
    store_le64(header + 24U, (uint64_t)inner_size);
    store_le64(header + 32U, ((uint64_t)inner_size) ^ UINT64_MAX);
    store_le32(header + 40U, crc32c(inner, inner_size));
    store_le32(header + 44U,
               crc32c(header, AGEBOOTPATCH_FIRMWARE_PREFIX_SIZE));
    store_le32(header + AGEBOOTPATCH_FIRMWARE_HOOK_WORD_OFFSET,
               original_entry);
    store_le32(header + AGEBOOTPATCH_FIRMWARE_HOOK_OFFSET_OFFSET,
               (uint32_t)hook_offset);
    memcpy(firmware + kernel_window +
               AGEBOOTPATCH_FIRMWARE_INNER_OFFSET,
           inner, inner_size);

    *firmware_out = firmware;
    *firmware_size_out = firmware_size;
    return AGEBOOTPATCH_OK;
}

static int repack_boot_image(const uint8_t *image,
                             const struct agebootpatch_boot_info *info,
                             const uint8_t *firmware, size_t firmware_size,
                             uint8_t **output_out, size_t *output_size_out,
                             char *error, size_t error_size)
{
    uint64_t kernel_end;
    uint64_t ramdisk_start;
    uint64_t ramdisk_end;
    uint64_t total_size;
    uint8_t *output;

    if (firmware_size > UINT32_MAX) {
        set_error(error, error_size, "AGE firmware is too large for boot v4");
        return AGEBOOTPATCH_ERR_FORMAT;
    }
    kernel_end = (uint64_t)AGEBOOTPATCH_BOOT_PAGE_SIZE + firmware_size;
    if (align_up_u64(kernel_end, AGEBOOTPATCH_BOOT_PAGE_SIZE,
                     &ramdisk_start) != 0) {
        set_error(error, error_size, "boot output alignment overflow");
        return AGEBOOTPATCH_ERR_FORMAT;
    }
    ramdisk_end = ramdisk_start + (uint64_t)info->ramdisk_size;
    if (ramdisk_end < ramdisk_start ||
        align_up_u64(ramdisk_end, AGEBOOTPATCH_BOOT_PAGE_SIZE,
                     &total_size) != 0 ||
        total_size > (uint64_t)SIZE_MAX) {
        set_error(error, error_size, "boot output size overflows");
        return AGEBOOTPATCH_ERR_FORMAT;
    }

    output = (uint8_t *)calloc(1U, (size_t)total_size);
    if (!output) {
        set_error(error, error_size, "out of memory for boot image");
        return AGEBOOTPATCH_ERR_NOMEMORY;
    }
    memcpy(output, image, AGEBOOTPATCH_BOOT_PAGE_SIZE);
    store_le32(output + AGEBOOTPATCH_BOOT_KERNEL_SIZE_OFFSET,
               (uint32_t)firmware_size);
    if (info->header_version == 4U)
        store_le32(output + AGEBOOTPATCH_BOOT_SIGNATURE_SIZE_OFFSET, 0U);

    memcpy(output + AGEBOOTPATCH_BOOT_PAGE_SIZE, firmware, firmware_size);
    if (info->ramdisk_size != 0U) {
        memcpy(output + (size_t)ramdisk_start,
               image + info->ramdisk_offset, info->ramdisk_size);
    }

    *output_out = output;
    *output_size_out = (size_t)total_size;
    return AGEBOOTPATCH_OK;
}

void agebootpatch_default_config(struct agebootpatch_config *config)
{
    if (!config)
        return;
    memset(config, 0, sizeof(*config));
    config->struct_size = sizeof(*config);
    config->kernel_base = AGEBOOTPATCH_DEFAULT_KERNEL_BASE;
    config->age_load_addr = AGEBOOTPATCH_DEFAULT_AGE_LOAD_ADDR;
    config->kernel_window = AGEBOOTPATCH_DEFAULT_KERNEL_WINDOW;
}

int agebootpatch_patch(const uint8_t *boot_image, size_t boot_size,
                       const uint8_t *outer_shell, size_t outer_size,
                       const uint8_t *inner_shell, size_t inner_size,
                       const struct agebootpatch_config *config,
                       uint8_t **output, size_t *output_size,
                       char *error, size_t error_size)
{
    struct agebootpatch_config resolved;
    struct agebootpatch_boot_info info;
    uint8_t *firmware = NULL;
    size_t firmware_size = 0U;
    int status;

    if (error && error_size != 0U)
        error[0] = '\0';
    if (output)
        *output = NULL;
    if (output_size)
        *output_size = 0U;

    if (!boot_image || !outer_shell || !inner_shell || !output ||
        !output_size) {
        set_error(error, error_size, "invalid boot patch arguments");
        return AGEBOOTPATCH_ERR_ARGUMENT;
    }
    if ((uint64_t)boot_size > AGEBOOTPATCH_MAX_BOOT_IMAGE) {
        set_error(error, error_size, "boot image is too large");
        return AGEBOOTPATCH_ERR_UNSUPPORTED;
    }
    status = resolve_config(config, &resolved, error, error_size);
    if (status != AGEBOOTPATCH_OK)
        return status;
    status = parse_boot_image(boot_image, boot_size, &info, error, error_size);
    if (status != AGEBOOTPATCH_OK)
        return status;
    status = build_age_firmware(boot_image + AGEBOOTPATCH_BOOT_PAGE_SIZE,
                                info.kernel_size, outer_shell, outer_size,
                                inner_shell, inner_size, &resolved,
                                &firmware, &firmware_size, error, error_size);
    if (status != AGEBOOTPATCH_OK)
        return status;
    status = repack_boot_image(boot_image, &info, firmware, firmware_size,
                               output, output_size, error, error_size);
    free(firmware);
    return status;
}

static int read_file(const char *path, uint8_t **data_out, size_t *size_out,
                     char *error, size_t error_size)
{
    FILE *file = NULL;
    uint8_t *data = NULL;
    long length;
    size_t size;
    int status = AGEBOOTPATCH_ERR_IO;

    file = fopen(path, "rb");
    if (!file) {
        set_error(error, error_size, "cannot open input file: %s", path);
        return AGEBOOTPATCH_ERR_IO;
    }
    if (fseek(file, 0L, SEEK_END) != 0) {
        set_error(error, error_size, "cannot seek input file: %s", path);
        goto fail;
    }
    length = ftell(file);
    if (length < 0) {
        set_error(error, error_size, "cannot determine input file size");
        goto fail;
    }
    if ((uint64_t)length > AGEBOOTPATCH_MAX_BOOT_IMAGE) {
        set_error(error, error_size, "input file is too large");
        status = AGEBOOTPATCH_ERR_UNSUPPORTED;
        goto fail;
    }
    if (fseek(file, 0L, SEEK_SET) != 0) {
        set_error(error, error_size, "cannot rewind input file: %s", path);
        goto fail;
    }
    size = (size_t)length;
    data = (uint8_t *)malloc(size ? size : 1U);
    if (!data) {
        set_error(error, error_size, "out of memory reading input file");
        status = AGEBOOTPATCH_ERR_NOMEMORY;
        goto fail;
    }
    if (size != 0U && fread(data, 1U, size, file) != size) {
        set_error(error, error_size, "cannot read input file: %s", path);
        goto fail;
    }
    if (fclose(file) != 0) {
        file = NULL;
        set_error(error, error_size, "cannot close input file: %s", path);
        goto fail;
    }
    file = NULL;
    *data_out = data;
    *size_out = size;
    return AGEBOOTPATCH_OK;

fail:
    if (file)
        (void)fclose(file);
    free(data);
    return status;
}

static int write_file(const char *path, const uint8_t *data, size_t size,
                      char *error, size_t error_size)
{
    FILE *file;

    file = fopen(path, "wb");
    if (!file) {
        set_error(error, error_size, "cannot open output file: %s", path);
        return AGEBOOTPATCH_ERR_IO;
    }
    if (size != 0U && fwrite(data, 1U, size, file) != size) {
        set_error(error, error_size, "cannot write output file: %s", path);
        (void)fclose(file);
        (void)remove(path);
        return AGEBOOTPATCH_ERR_IO;
    }
    if (fclose(file) != 0) {
        set_error(error, error_size, "cannot close output file: %s", path);
        (void)remove(path);
        return AGEBOOTPATCH_ERR_IO;
    }
    return AGEBOOTPATCH_OK;
}

int agebootpatch_patch_file(const char *input_path, const char *output_path,
                            const uint8_t *outer_shell, size_t outer_size,
                            const uint8_t *inner_shell, size_t inner_size,
                            const struct agebootpatch_config *config,
                            char *error, size_t error_size)
{
    uint8_t *input = NULL;
    size_t input_size = 0U;
    uint8_t *output = NULL;
    size_t output_size = 0U;
    int status;

    if (error && error_size != 0U)
        error[0] = '\0';
    if (!input_path || !output_path) {
        set_error(error, error_size, "missing input or output path");
        return AGEBOOTPATCH_ERR_ARGUMENT;
    }
    if (strcmp(input_path, output_path) == 0) {
        set_error(error, error_size,
                  "output path must not overwrite the input boot image");
        return AGEBOOTPATCH_ERR_ARGUMENT;
    }
    status = read_file(input_path, &input, &input_size, error, error_size);
    if (status != AGEBOOTPATCH_OK)
        return status;
    status = agebootpatch_patch(input, input_size, outer_shell, outer_size,
                                inner_shell, inner_size, config,
                                &output, &output_size, error, error_size);
    free(input);
    if (status != AGEBOOTPATCH_OK)
        return status;
    status = write_file(output_path, output, output_size, error, error_size);
    agebootpatch_free(output);
    return status;
}

#ifdef AGEBOOTPATCH_EMBEDDED_PAYLOAD
extern const unsigned char agebootpatch_outer_shell[];
extern const unsigned char agebootpatch_outer_shell_end[];
extern const unsigned char agebootpatch_inner_shell[];
extern const unsigned char agebootpatch_inner_shell_end[];

static int get_embedded_payload(const uint8_t **outer, size_t *outer_size,
                                const uint8_t **inner, size_t *inner_size,
                                char *error, size_t error_size)
{
    uintptr_t outer_start = (uintptr_t)agebootpatch_outer_shell;
    uintptr_t outer_end = (uintptr_t)agebootpatch_outer_shell_end;
    uintptr_t inner_start = (uintptr_t)agebootpatch_inner_shell;
    uintptr_t inner_end = (uintptr_t)agebootpatch_inner_shell_end;

    if (outer_end <= outer_start || inner_end <= inner_start) {
        set_error(error, error_size, "embedded AGE payload is missing");
        return AGEBOOTPATCH_ERR_UNSUPPORTED;
    }
    *outer = agebootpatch_outer_shell;
    *outer_size = (size_t)(outer_end - outer_start);
    *inner = agebootpatch_inner_shell;
    *inner_size = (size_t)(inner_end - inner_start);
    return AGEBOOTPATCH_OK;
}
#endif

int agebootpatch_patch_embedded(const uint8_t *boot_image, size_t boot_size,
                                uint8_t **output, size_t *output_size,
                                char *error, size_t error_size)
{
#ifdef AGEBOOTPATCH_EMBEDDED_PAYLOAD
    const uint8_t *outer = NULL;
    const uint8_t *inner = NULL;
    size_t outer_size = 0U;
    size_t inner_size = 0U;
    int status;

    if (error && error_size != 0U)
        error[0] = '\0';
    status = get_embedded_payload(&outer, &outer_size, &inner, &inner_size,
                                  error, error_size);
    if (status != AGEBOOTPATCH_OK) {
        if (output)
            *output = NULL;
        if (output_size)
            *output_size = 0U;
        return status;
    }
    return agebootpatch_patch(boot_image, boot_size, outer, outer_size,
                              inner, inner_size, NULL, output, output_size,
                              error, error_size);
#else
    (void)boot_image;
    (void)boot_size;
    if (output)
        *output = NULL;
    if (output_size)
        *output_size = 0U;
    set_error(error, error_size,
              "embedded AGE payload is not built into this library");
    return AGEBOOTPATCH_ERR_UNSUPPORTED;
#endif
}

int agebootpatch_patch_file_embedded(const char *input_path,
                                     const char *output_path,
                                     char *error, size_t error_size)
{
#ifdef AGEBOOTPATCH_EMBEDDED_PAYLOAD
    const uint8_t *outer = NULL;
    const uint8_t *inner = NULL;
    size_t outer_size = 0U;
    size_t inner_size = 0U;
    int status;

    if (error && error_size != 0U)
        error[0] = '\0';
    status = get_embedded_payload(&outer, &outer_size, &inner, &inner_size,
                                  error, error_size);
    if (status != AGEBOOTPATCH_OK)
        return status;
    return agebootpatch_patch_file(input_path, output_path, outer, outer_size,
                                   inner, inner_size, NULL, error, error_size);
#else
    (void)input_path;
    (void)output_path;
    set_error(error, error_size,
              "embedded AGE payload is not built into this library");
    return AGEBOOTPATCH_ERR_UNSUPPORTED;
#endif
}

void agebootpatch_free(void *pointer)
{
    free(pointer);
}
