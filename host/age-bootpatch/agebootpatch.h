#ifndef AGE_BOOTPATCH_H
#define AGE_BOOTPATCH_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define AGEBOOTPATCH_OK 0
#define AGEBOOTPATCH_ERR_ARGUMENT (-1)
#define AGEBOOTPATCH_ERR_FORMAT (-2)
#define AGEBOOTPATCH_ERR_UNSUPPORTED (-3)
#define AGEBOOTPATCH_ERR_NOMEMORY (-4)
#define AGEBOOTPATCH_ERR_IO (-5)

/*
 * Defaults match the existing AGE platform layout (plr110 / tb322fc):
 * kernel at 0xA8000000, outer shell at kernel + 64 MiB.
 */
#ifndef AGEBOOTPATCH_DEFAULT_KERNEL_BASE
#define AGEBOOTPATCH_DEFAULT_KERNEL_BASE 0xA8000000ULL
#endif
#ifndef AGEBOOTPATCH_DEFAULT_AGE_LOAD_ADDR
#define AGEBOOTPATCH_DEFAULT_AGE_LOAD_ADDR 0xAC000000ULL
#endif
#ifndef AGEBOOTPATCH_DEFAULT_KERNEL_WINDOW
#define AGEBOOTPATCH_DEFAULT_KERNEL_WINDOW 0x04000000ULL
#endif

struct agebootpatch_config {
    uint32_t struct_size;
    uint32_t reserved;
    uint64_t kernel_base;
    uint64_t age_load_addr;
    uint64_t kernel_window;
};

void agebootpatch_default_config(struct agebootpatch_config *config);

/*
 * Patch one Android boot image (header v3/v4) from a stock ARM64 kernel.
 * The returned buffer is owned by the caller and must be released with
 * agebootpatch_free().  On failure, error (when non-NULL) contains a
 * NUL-terminated diagnostic message.
 */
int agebootpatch_patch(const uint8_t *boot_image, size_t boot_size,
                       const uint8_t *outer_shell, size_t outer_size,
                       const uint8_t *inner_shell, size_t inner_size,
                       const struct agebootpatch_config *config,
                       uint8_t **output, size_t *output_size,
                       char *error, size_t error_size);

int agebootpatch_patch_file(const char *input_path, const char *output_path,
                            const uint8_t *outer_shell, size_t outer_size,
                            const uint8_t *inner_shell, size_t inner_size,
                            const struct agebootpatch_config *config,
                            char *error, size_t error_size);

/* Variants using the outer/inner shells embedded at library build time. */
int agebootpatch_patch_embedded(const uint8_t *boot_image, size_t boot_size,
                                uint8_t **output, size_t *output_size,
                                char *error, size_t error_size);

int agebootpatch_patch_file_embedded(const char *input_path,
                                     const char *output_path,
                                     char *error, size_t error_size);

void agebootpatch_free(void *pointer);

#ifdef __cplusplus
}
#endif

#endif
