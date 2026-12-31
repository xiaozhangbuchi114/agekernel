/*
 * XOX memory capability self-test module.
 *
 * Exercises each memory interface AGE exposes to modules and encodes the
 * result in the entry return value: `load status=0` means every check passed,
 * while a negative value is the status code of the first failed step. This
 * lets the control plane identify the failing capability without an extra log
 * channel.
 *
 * Steps and return codes:
 *   START phase
 *     1. memory_alloc(256, 16)     fail -> return that status code
 *     2. write/read back own memory mismatch -> return AGE_ECORRUPT
 *     3. phys_write(scratch page, pattern) fail -> return that status code
 *        (AGE_EINVAL without a kernel profile)
 *     4. phys_read read back and compare mismatch -> return AGE_ECORRUPT
 *     5. memory_free               fail -> return that status code
 *   Return AGE_OK when every check passes.
 */
#include "age/xox_format.h"

/* Unused page inside the AGE reserved region: the IPC window is at
 * 0xAF000000 + 12 MiB, with the boot trace occupying the final 4 KiB. This
 * page immediately precedes it and is unused by firmware, so it is safe for
 * write/read-back testing. */
/* Test scope: 1 = module heap only, 2 = physical memory only, other = both. */
#ifndef MEMTEST_MODE
#define MEMTEST_MODE 0
#endif

/* Method exported by this module: an echo returning AGE_OK to demonstrate service_publish. */
static age_status_t memtest_echo(struct age_call_context *call,
                                 void *implementation_context,
                                 const void *request, size_t request_size,
                                 void *response, size_t *response_size)
{
    (void)call;
    (void)implementation_context;
    (void)request;
    if (response_size) {
        size_t capacity = *response_size;

        *response_size = request_size < capacity ? request_size : capacity;
        if (response && request && *response_size) {
            const unsigned char *source = request;
            unsigned char *target = response;
            size_t index;

            for (index = 0; index < *response_size; ++index)
                target[index] = source[index];
        }
    }
    return AGE_OK;
}

static void memtest_publish(const struct age_xox_runtime *runtime,
                            age_module_id_t module_id)
{
    struct age_service_descriptor descriptor;
    struct age_method_descriptor method;
    unsigned char *raw;
    size_t index;

    if (!runtime->service_publish)
        return;
    raw = (unsigned char *)&descriptor;
    for (index = 0; index < sizeof(descriptor); ++index)
        raw[index] = 0;
    /* Fixed UUID: same as b7c9c3a0-51a2-44d9-9a2e-0a2f6d4c9d31 but with the
     * final byte changed to 0x32, keeping it distinct from the module identity
     * and manifest. */
    {
        static const unsigned char uuid[16] = {
            0xb7, 0xc9, 0xc3, 0xa0, 0x51, 0xa2, 0x44, 0xd9,
            0x9a, 0x2e, 0x0a, 0x2f, 0x6d, 0x4c, 0x9d, 0x32,
        };

        for (index = 0; index < 16; ++index)
            descriptor.uuid.bytes[index] = uuid[index];
    }
    descriptor.interface_version = 0x00010000U;
    descriptor.flags = AGE_SERVICE_PATCHABLE;
    descriptor.required_capabilities = 0;
    descriptor.name = "echo";
    descriptor.description =
        "echo(bytes) -> 原样回显；同步调用，method_id=1，无副作用";

    raw = (unsigned char *)&method;
    for (index = 0; index < sizeof(method); ++index)
        raw[index] = 0;
    method.method_id = 1U;
    method.implementation = memtest_echo;
    method.implementation_context = 0;

    (void)runtime->service_publish(runtime->context, module_id, &descriptor,
                                   &method, 1U);
}

#define MEMTEST_SCRATCH_PA 0xAFBFE000ULL
#define MEMTEST_PATTERN 0x4147454D454D5445ULL /* "AGEMEMTE" */
#define MEMTEST_ALLOC_SIZE 256U

#if MEMTEST_MODE != 1
static age_status_t memtest_phys_roundtrip(const struct age_xox_runtime *runtime)
{
    uint64_t value = MEMTEST_PATTERN;
    uint64_t readback = 0;
    age_status_t status;

    if (!runtime->phys_write || !runtime->phys_read)
        return AGE_ENOTSUP;
    status = runtime->phys_write(runtime->context, MEMTEST_SCRATCH_PA, &value,
                                 sizeof(value));
    if (status != AGE_OK)
        return status;
    status = runtime->phys_read(runtime->context, MEMTEST_SCRATCH_PA, &readback,
                                sizeof(readback));
    if (status != AGE_OK)
        return status;
    return readback == MEMTEST_PATTERN ? AGE_OK : AGE_ECORRUPT;
}
#endif

#if MEMTEST_MODE != 2
static age_status_t memtest_heap_roundtrip(const struct age_xox_runtime *runtime,
                                           age_module_id_t module_id)
{
    uint8_t *block = 0;
    age_status_t status;
    size_t index;

    if (!runtime->memory_alloc || !runtime->memory_free)
        return AGE_ENOTSUP;
    status = runtime->memory_alloc(runtime->context, module_id,
                                   MEMTEST_ALLOC_SIZE, 16U, (void **)&block);
    if (status != AGE_OK)
        return status;
    for (index = 0; index < MEMTEST_ALLOC_SIZE; ++index)
        block[index] = (uint8_t)(index ^ 0x5AU);
    for (index = 0; index < MEMTEST_ALLOC_SIZE; ++index) {
        if (block[index] != (uint8_t)(index ^ 0x5AU)) {
            status = AGE_ECORRUPT;
            break;
        }
    }
    {
        age_status_t release = runtime->memory_free(runtime->context, module_id,
                                                    block,
                                                    MEMTEST_ALLOC_SIZE);
        if (status == AGE_OK)
            status = release;
    }
    return status;
}
#endif

__attribute__((section(".text.entry")))
age_status_t age_xox_entry(
    const struct age_xox_runtime *runtime,
    age_module_id_t module_id,
    uint32_t event,
    const void *payload,
    size_t payload_size)
{
    (void)payload;
    (void)payload_size;
    if (!runtime || runtime->abi_version != AGE_XOX_ABI_VERSION || !module_id)
        return AGE_EINVAL;
    if (event == AGE_XOX_PROBE)
        return runtime->heartbeat
            ? runtime->heartbeat(runtime->context, module_id)
            : AGE_ENOTSUP;
    if (event == AGE_XOX_START) {
        age_status_t status = AGE_OK;

        memtest_publish(runtime, module_id);
#if MEMTEST_MODE != 2
        status = memtest_heap_roundtrip(runtime, module_id);
        if (status != AGE_OK)
            return status;
#endif
#if MEMTEST_MODE != 1
        status = memtest_phys_roundtrip(runtime);
#endif
        return status;
    }
    if (event == AGE_XOX_TICK && runtime->heartbeat)
        return runtime->heartbeat(runtime->context, module_id);
    return AGE_OK;
}
