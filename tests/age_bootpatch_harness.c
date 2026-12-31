#include "agebootpatch.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define PAGE 4096U
#define TEST_OUTER_SIZE 0x4000U
#define TEST_CONFIG_KERNEL_BASE 0x10000000ULL
#define TEST_CONFIG_AGE_LOAD 0x10010000ULL
#define TEST_CONFIG_KERNEL_WINDOW 0x10000ULL

#define CHECK(condition)                                                     \
    do {                                                                     \
        if (!(condition)) {                                                  \
            fprintf(stderr, "CHECK failed at %s:%d: %s\n", __FILE__,         \
                    __LINE__, #condition);                                   \
            return 1;                                                        \
        }                                                                    \
    } while (0)

static void put_le32(uint8_t *bytes, uint32_t value)
{
    bytes[0] = (uint8_t)value;
    bytes[1] = (uint8_t)(value >> 8);
    bytes[2] = (uint8_t)(value >> 16);
    bytes[3] = (uint8_t)(value >> 24);
}

static uint32_t get_le32(const uint8_t *bytes)
{
    return (uint32_t)bytes[0] |
           ((uint32_t)bytes[1] << 8) |
           ((uint32_t)bytes[2] << 16) |
           ((uint32_t)bytes[3] << 24);
}

static uint64_t get_le64(const uint8_t *bytes)
{
    uint64_t value = 0U;
    unsigned int index;

    for (index = 0U; index < 8U; ++index)
        value |= (uint64_t)bytes[index] << (index * 8U);
    return value;
}

static uint64_t align_up(uint64_t value)
{
    return (value + PAGE - 1U) & ~(uint64_t)(PAGE - 1U);
}

static uint32_t test_crc32c(const uint8_t *data, size_t size)
{
    uint32_t crc = 0xFFFFFFFFU;
    size_t index;

    for (index = 0U; index < size; ++index) {
        unsigned int bit;

        crc ^= data[index];
        for (bit = 0U; bit < 8U; ++bit)
            crc = (crc >> 1) ^ (0x82F63B78U & (0U - (crc & 1U)));
    }
    return ~crc;
}

static uint8_t *make_arm64_image(size_t size, uint8_t fill,
                                 uint32_t word0, uint32_t word4)
{
    uint8_t *image = (uint8_t *)malloc(size);

    if (!image)
        return NULL;
    memset(image, fill, size);
    put_le32(image, word0);
    put_le32(image + 4U, word4);
    put_le32(image + 56U, 0x644d5241U);
    return image;
}

static uint8_t *make_boot_image(uint32_t version,
                                const uint8_t *kernel, size_t kernel_size,
                                const uint8_t *ramdisk, size_t ramdisk_size,
                                size_t signature_size, size_t *size_out)
{
    size_t header_size = version == 4U ? 1584U : 1580U;
    uint64_t kernel_end = (uint64_t)PAGE + kernel_size;
    uint64_t ramdisk_start = align_up(kernel_end);
    uint64_t ramdisk_end = ramdisk_start + ramdisk_size;
    uint64_t signature_start = align_up(ramdisk_end);
    uint64_t total_size = align_up(signature_start + signature_size);
    uint8_t *image = (uint8_t *)calloc(1U, (size_t)total_size);

    if (!image)
        return NULL;
    memcpy(image, "ANDROID!", 8U);
    put_le32(image + 8U, (uint32_t)kernel_size);
    put_le32(image + 12U, (uint32_t)ramdisk_size);
    put_le32(image + 20U, (uint32_t)header_size);
    put_le32(image + 40U, version);
    memcpy(image + 44U, "age-bootpatch-test", 18U);
    if (version == 4U)
        put_le32(image + 1580U, (uint32_t)signature_size);
    memcpy(image + PAGE, kernel, kernel_size);
    if (ramdisk_size != 0U)
        memcpy(image + (size_t)ramdisk_start, ramdisk, ramdisk_size);
    if (signature_size != 0U)
        memset(image + (size_t)signature_start, 'S', signature_size);
    *size_out = (size_t)total_size;
    return image;
}

static uint32_t expected_branch(uint64_t target, uint64_t base,
                                size_t offset)
{
    int64_t delta = (int64_t)target - (int64_t)(base + offset);

    return 0x14000000U |
           ((uint32_t)((uint64_t)delta >> 2) & 0x03FFFFFFU);
}

static int write_all(const char *path, const uint8_t *data, size_t size)
{
    FILE *file = fopen(path, "wb");

    if (!file)
        return -1;
    if (size != 0U && fwrite(data, 1U, size, file) != size) {
        (void)fclose(file);
        return -1;
    }
    return fclose(file) == 0 ? 0 : -1;
}

static uint8_t *read_all(const char *path, size_t *size_out)
{
    FILE *file = fopen(path, "rb");
    long length;
    uint8_t *data;

    if (!file)
        return NULL;
    if (fseek(file, 0L, SEEK_END) != 0) {
        (void)fclose(file);
        return NULL;
    }
    length = ftell(file);
    if (length < 0 || fseek(file, 0L, SEEK_SET) != 0) {
        (void)fclose(file);
        return NULL;
    }
    data = (uint8_t *)malloc(length ? (size_t)length : 1U);
    if (!data) {
        (void)fclose(file);
        return NULL;
    }
    if (length != 0L &&
        fread(data, 1U, (size_t)length, file) != (size_t)length) {
        free(data);
        (void)fclose(file);
        return NULL;
    }
    (void)fclose(file);
    *size_out = (size_t)length;
    return data;
}

static int test_v4_patch(void)
{
    struct agebootpatch_config config;
    uint8_t *kernel = NULL;
    uint8_t *outer = NULL;
    uint8_t *inner = NULL;
    uint8_t *ramdisk = NULL;
    uint8_t *boot = NULL;
    uint8_t *output = NULL;
    size_t boot_size = 0U;
    size_t output_size = 0U;
    size_t firmware_size;
    size_t ramdisk_offset;
    size_t inner_offset;
    size_t expected_output_size;
    char error[256];
    int status;

    agebootpatch_default_config(&config);
    CHECK(config.struct_size == sizeof(config));
    CHECK(config.kernel_base == 0xA8000000ULL);
    CHECK(config.age_load_addr == 0xAC000000ULL);
    CHECK(config.kernel_window == 0x04000000ULL);
    config.kernel_base = TEST_CONFIG_KERNEL_BASE;
    config.age_load_addr = TEST_CONFIG_AGE_LOAD;
    config.kernel_window = TEST_CONFIG_KERNEL_WINDOW;

    kernel = make_arm64_image(0x300U, 0x33U, 0xd503201fU, 0x1400000fU);
    outer = make_arm64_image(TEST_OUTER_SIZE, 0x11U, 0U, 0U);
    inner = make_arm64_image(0x1000U, 0x22U, 0U, 0U);
    ramdisk = (uint8_t *)malloc(0x500U);
    if (!kernel || !outer || !inner || !ramdisk)
        return 1;
    memset(ramdisk, 'R', 0x500U);
    boot = make_boot_image(4U, kernel, 0x300U, ramdisk, 0x500U, 0x200U,
                           &boot_size);
    if (!boot)
        return 1;

    status = agebootpatch_patch(boot, boot_size, outer, TEST_OUTER_SIZE,
                                inner, 0x1000U, &config, &output,
                                &output_size, error, sizeof(error));
    CHECK(status == AGEBOOTPATCH_OK);
    CHECK(error[0] == '\0');
    CHECK(output != NULL);
    firmware_size = 0x10000U + 0x5000U + 0x1000U;
    ramdisk_offset = (size_t)align_up(PAGE + firmware_size);
    expected_output_size = (size_t)align_up(ramdisk_offset + 0x500U);
    CHECK(output_size == expected_output_size);
    CHECK(memcmp(output, "ANDROID!", 8U) == 0);
    CHECK(get_le32(output + 8U) == (uint32_t)firmware_size);
    CHECK(get_le32(output + 12U) == 0x500U);
    CHECK(get_le32(output + 20U) == 1584U);
    CHECK(get_le32(output + 40U) == 4U);
    CHECK(get_le32(output + 1580U) == 0U);
    CHECK(memcmp(output + 44U, boot + 44U, 18U) == 0);

    CHECK(get_le32(output + PAGE + 4U) ==
          expected_branch(TEST_CONFIG_AGE_LOAD + 0x40U,
                          TEST_CONFIG_KERNEL_BASE, 4U));
    CHECK(memcmp(output + PAGE, kernel, 4U) == 0);
    CHECK(memcmp(output + PAGE + 8U, kernel + 8U, 0x300U - 8U) == 0);
    for (size_t index = 0x300U; index < TEST_CONFIG_KERNEL_WINDOW; ++index)
        CHECK(output[PAGE + index] == 0U);

    inner_offset = PAGE + 0x10000U + 0x5000U;
    {
        const uint8_t *outer_out = output + PAGE + 0x10000U;
        const uint8_t *header = outer_out + TEST_OUTER_SIZE;
        uint32_t original = 0x1400000fU;

        CHECK(get_le64(outer_out + 16U) == 0x5000U + 0x1000U);
        CHECK(memcmp(outer_out, outer, 16U) == 0);
        CHECK(memcmp(outer_out + 24U, outer + 24U,
                     TEST_OUTER_SIZE - 24U) == 0);
        CHECK(get_le64(header) == 0x0000315746454741ULL);
        CHECK(get_le32(header + 8U) == 1U);
        CHECK(get_le32(header + 12U) == 64U);
        CHECK(get_le64(header + 16U) == 0x5000U + 0x1000U);
        CHECK(get_le64(header + 24U) == 0x1000U);
        CHECK(get_le64(header + 32U) == (0x1000ULL ^ UINT64_MAX));
        CHECK(get_le32(header + 40U) ==
              test_crc32c(inner, 0x1000U));
        CHECK(get_le32(header + 44U) ==
              test_crc32c(header, 44U));
        CHECK(get_le32(header + 48U) == original);
        CHECK(get_le32(header + 52U) == 4U);
    }
    CHECK(memcmp(output + inner_offset, inner, 0x1000U) == 0);
    CHECK(memcmp(output + ramdisk_offset, ramdisk, 0x500U) == 0);

    agebootpatch_free(output);
    output = NULL;

    /* A kernel whose first word is already a branch uses hook offset 0. */
    put_le32(kernel, 0x14000000U);
    put_le32(kernel + 4U, 0xd503201fU);
    free(boot);
    boot = make_boot_image(4U, kernel, 0x300U, ramdisk, 0x500U, 0U,
                           &boot_size);
    CHECK(boot != NULL);
    status = agebootpatch_patch(boot, boot_size, outer, TEST_OUTER_SIZE,
                                inner, 0x1000U, &config, &output,
                                &output_size, error, sizeof(error));
    CHECK(status == AGEBOOTPATCH_OK);
    CHECK(get_le32(output + PAGE) ==
          expected_branch(TEST_CONFIG_AGE_LOAD + 0x40U,
                          TEST_CONFIG_KERNEL_BASE, 0U));
    CHECK(get_le32(output + PAGE + 0x10000U + TEST_OUTER_SIZE + 52U) == 0U);
    agebootpatch_free(output);

    free(boot);
    free(ramdisk);
    free(kernel);
    free(outer);
    free(inner);
    return 0;
}

static int test_v3_and_rejections(void)
{
    struct agebootpatch_config config;
    uint8_t *kernel = make_arm64_image(0x300U, 0x44U, 0xd503201fU,
                                       0x1400000fU);
    uint8_t *outer = make_arm64_image(TEST_OUTER_SIZE, 0x12U, 0U, 0U);
    uint8_t *inner = make_arm64_image(0x1000U, 0x23U, 0U, 0U);
    uint8_t *ramdisk = (uint8_t *)malloc(0x100U);
    uint8_t *boot;
    size_t boot_size = 0U;
    uint8_t *output = NULL;
    size_t output_size = 0U;
    char error[256];
    int status;

    if (!kernel || !outer || !inner || !ramdisk)
        return 1;
    memset(ramdisk, 'D', 0x100U);
    agebootpatch_default_config(&config);
    config.kernel_base = TEST_CONFIG_KERNEL_BASE;
    config.age_load_addr = TEST_CONFIG_AGE_LOAD;
    config.kernel_window = TEST_CONFIG_KERNEL_WINDOW;

    boot = make_boot_image(3U, kernel, 0x300U, ramdisk, 0x100U, 0U,
                           &boot_size);
    CHECK(boot != NULL);
    status = agebootpatch_patch(boot, boot_size, outer, TEST_OUTER_SIZE,
                                inner, 0x1000U, &config, &output,
                                &output_size, error, sizeof(error));
    CHECK(status == AGEBOOTPATCH_OK);
    CHECK(get_le32(output + 40U) == 3U);
    CHECK(get_le32(output + 8U) ==
          (uint32_t)(TEST_CONFIG_KERNEL_WINDOW + 0x5000U + 0x1000U));
    CHECK(memcmp(output + PAGE + 4U, &(uint32_t){
          expected_branch(TEST_CONFIG_AGE_LOAD + 0x40U,
                          TEST_CONFIG_KERNEL_BASE, 4U)}, 4U) == 0);
    agebootpatch_free(output);
    output = NULL;

    put_le32(boot + 40U, 2U);
    status = agebootpatch_patch(boot, boot_size, outer, TEST_OUTER_SIZE,
                                inner, 0x1000U, &config, &output,
                                &output_size, error, sizeof(error));
    CHECK(status == AGEBOOTPATCH_ERR_UNSUPPORTED);
    CHECK(output == NULL);
    CHECK(error[0] != '\0');

    put_le32(boot + 40U, 4U);
    memcpy(boot, "BADMAGIC", 8U);
    status = agebootpatch_patch(boot, boot_size, outer, TEST_OUTER_SIZE,
                                inner, 0x1000U, &config, &output,
                                &output_size, error, sizeof(error));
    CHECK(status == AGEBOOTPATCH_ERR_FORMAT);

    memcpy(boot, "ANDROID!", 8U);
    put_le32(boot + 8U, (uint32_t)boot_size);
    status = agebootpatch_patch(boot, boot_size, outer, TEST_OUTER_SIZE,
                                inner, 0x1000U, &config, &output,
                                &output_size, error, sizeof(error));
    CHECK(status == AGEBOOTPATCH_ERR_FORMAT);

    put_le32(boot + 8U, 0x300U);
    put_le32(kernel + 56U, 0U);
    status = agebootpatch_patch(boot, boot_size, outer, TEST_OUTER_SIZE,
                                inner, 0x1000U, &config, &output,
                                &output_size, error, sizeof(error));
    CHECK(status == AGEBOOTPATCH_ERR_FORMAT);
    put_le32(kernel + 56U, 0x644d5241U);

    free(boot);
    free(kernel);
    free(outer);
    free(inner);
    free(ramdisk);
    return 0;
}

static int test_file_api(const char *input_path, const char *output_path)
{
    struct agebootpatch_config config;
    uint8_t *kernel = make_arm64_image(0x300U, 0x55U, 0xd503201fU,
                                       0x1400000fU);
    uint8_t *outer = make_arm64_image(TEST_OUTER_SIZE, 0x13U, 0U, 0U);
    uint8_t *inner = make_arm64_image(0x1000U, 0x24U, 0U, 0U);
    uint8_t *boot;
    uint8_t *written;
    size_t boot_size = 0U;
    size_t written_size = 0U;
    char error[256];
    int status;

    if (!kernel || !outer || !inner)
        return 1;
    agebootpatch_default_config(&config);
    config.kernel_base = TEST_CONFIG_KERNEL_BASE;
    config.age_load_addr = TEST_CONFIG_AGE_LOAD;
    config.kernel_window = TEST_CONFIG_KERNEL_WINDOW;
    boot = make_boot_image(4U, kernel, 0x300U, NULL, 0U, 0U, &boot_size);
    if (!boot)
        return 1;
    CHECK(write_all(input_path, boot, boot_size) == 0);
    status = agebootpatch_patch_file(input_path, output_path,
                                     outer, TEST_OUTER_SIZE,
                                     inner, 0x1000U, &config,
                                     error, sizeof(error));
    CHECK(status == AGEBOOTPATCH_OK);
    written = read_all(output_path, &written_size);
    CHECK(written != NULL);
    CHECK(written_size > PAGE);
    CHECK(memcmp(written, "ANDROID!", 8U) == 0);
    CHECK(get_le32(written + 8U) ==
          (uint32_t)(TEST_CONFIG_KERNEL_WINDOW + 0x5000U + 0x1000U));

    status = agebootpatch_patch_file(input_path, input_path,
                                     outer, TEST_OUTER_SIZE,
                                     inner, 0x1000U, &config,
                                     error, sizeof(error));
    CHECK(status == AGEBOOTPATCH_ERR_ARGUMENT);

    free(written);
    free(boot);
    free(kernel);
    free(outer);
    free(inner);
    return 0;
}

int main(int argc, char **argv)
{
    if (test_v4_patch() != 0)
        return 1;
    if (test_v3_and_rejections() != 0)
        return 1;
    if (argc == 3 && test_file_api(argv[1], argv[2]) != 0)
        return 1;
    printf("age bootpatch harness: OK\n");
    return 0;
}
