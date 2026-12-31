#ifndef AGE_XOX_ABI_V4_H
#define AGE_XOX_ABI_V4_H

#include "age/types.h"

#define AGE_XOX_ABI_VERSION AGE_ABI_VERSION
#define AGE_NAME_MAX 48U
#define AGE_SERVICE_NAME_MAX 32U
#define AGE_SERVICE_DESC_MAX 96U
#define AGE_PATCH_MAX_OPERATIONS 32U

enum age_module_capability {
    AGE_CAP_PUBLISH_SERVICE = 1ULL << 0,
    AGE_CAP_PATCH_MODULE = 1ULL << 1,
    AGE_CAP_PATCH_FRAMEWORK = 1ULL << 2,
    AGE_CAP_PANIC = 1ULL << 3,
    AGE_CAP_DYNAMIC_MEMORY = 1ULL << 4,
    AGE_CAP_LINUX_TASK = 1ULL << 16,
    AGE_CAP_LINUX_FS = 1ULL << 17,
    AGE_CAP_LINUX_NET = 1ULL << 18,
    AGE_CAP_LINUX_HOOK = 1ULL << 19,
};

enum age_module_state {
    AGE_MODULE_EMPTY = 0,
    AGE_MODULE_LOADING,
    AGE_MODULE_ACTIVE,
    AGE_MODULE_QUIESCING,
    AGE_MODULE_QUARANTINED,
};

enum age_service_flag {
    AGE_SERVICE_PATCHABLE = 1U << 0,
    AGE_SERVICE_FRAMEWORK = 1U << 1,
    AGE_SERVICE_ASYNC = 1U << 2,
};

enum age_patch_mode {
    AGE_PATCH_BEFORE = 1,
    AGE_PATCH_AFTER,
    AGE_PATCH_WRAP,
    AGE_PATCH_REPLACE,
};

enum age_patch_flag {
    AGE_PATCH_RECOVERY = 1U << 0,
};

struct age_module_descriptor {
    uint32_t abi_version;
    uint32_t struct_size;
    struct age_identity identity;
    char name[AGE_NAME_MAX];
    uint64_t capabilities;
};

struct age_xox_module_info {
    age_module_id_t module_id;
    uint32_t state;
    uint32_t manifest_flags;
    struct age_identity identity;
    char name[AGE_NAME_MAX];
    uint64_t capabilities;
    uint64_t watchdog_timeout_ns;
};

struct age_service_descriptor {
    struct age_uuid uuid;
    uint32_t interface_version;
    uint32_t flags;
    uint64_t required_capabilities;
    /* Documentation fields: required on publish, used for console display and API doc export. */
    const char *name;
    const char *description;
};

struct age_call_context {
    age_module_id_t caller_module;
    age_module_id_t provider_module;
    age_patch_id_t patch_id;
    struct age_uuid service_uuid;
    uint32_t interface_version;
    uint32_t method_id;
    uint64_t service_generation;
    uint64_t entry_time_ns;
    uint32_t execution_slot;
    uint32_t call_depth;
};

typedef age_status_t (*age_method_fn)(
    struct age_call_context *call,
    void *implementation_context,
    const void *request,
    size_t request_size,
    void *response,
    size_t *response_size);

typedef age_status_t (*age_next_fn)(
    void *next_context,
    const void *request,
    size_t request_size,
    void *response,
    size_t *response_size);

typedef age_status_t (*age_patch_fn)(
    struct age_call_context *call,
    void *patch_context,
    age_next_fn next,
    void *next_context,
    const void *request,
    size_t request_size,
    void *response,
    size_t *response_size);

struct age_method_descriptor {
    uint32_t method_id;
    uint32_t flags;
    age_method_fn implementation;
    void *implementation_context;
};

struct age_service_ref {
    uint32_t slot;
    uint32_t slot_generation;
    uint32_t interface_version;
    uint32_t reserved;
    age_module_id_t consumer_module;
};

struct age_patch_manifest {
    uint32_t abi_version;
    uint32_t struct_size;
    struct age_identity identity;
    char name[AGE_NAME_MAX];
    uint32_t flags;
    uint32_t reserved;
};

struct age_patch_operation {
    struct age_uuid service_uuid;
    uint16_t interface_major;
    uint16_t reserved;
    uint32_t method_id;
    uint32_t mode;
    int32_t priority;
    age_patch_fn implementation;
    void *implementation_context;
    uint64_t expected_generation;
};

struct age_patch_transaction {
    void *core;
    struct age_patch_manifest manifest;
    age_module_id_t patch_module;
    age_patch_id_t patch_id;
    uint32_t operation_count;
    uint32_t state;
    struct age_patch_operation operations[AGE_PATCH_MAX_OPERATIONS];
};

#endif
