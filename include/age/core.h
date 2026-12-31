#ifndef AGE_CORE_H
#define AGE_CORE_H

#include "age/host_abi.h"
#include "age/xox_abi.h"
#include "age/async.h"
#include "age/process.h"

#define AGE_NUCLEUS_MODULE_ID 1ULL
#define AGE_LEDGER_MAX_ENTRIES 32U

struct age_core;

struct age_core_config {
    uint32_t struct_size;
    uint32_t max_modules;
    uint32_t max_services;
    uint32_t max_methods_per_service;
    uint32_t max_patch_layers_per_method;
    uint32_t max_active_patches;
    uint32_t max_execution_slots;
    uint32_t max_call_depth;
    uint32_t quiesce_spin_limit;
    uint32_t max_async_requests;
    uint32_t max_async_request_size;
    uint32_t max_async_response_size;
    uint32_t max_threads;
};

void age_core_default_config(struct age_core_config *config);

age_status_t age_core_create(const struct age_host_ops *host,
                                 const struct age_core_config *config,
                                 struct age_core **core_out);
age_status_t age_core_prepare_shutdown(struct age_core *core);
void age_core_destroy(struct age_core *core);

age_status_t age_module_register(
    struct age_core *core,
    const struct age_module_descriptor *descriptor,
    age_module_id_t *module_id_out);
age_status_t age_module_unregister(struct age_core *core,
                                       age_module_id_t module_id);
age_status_t age_module_get_state(struct age_core *core,
                                      age_module_id_t module_id,
                                      uint32_t *state_out);
age_status_t age_module_quarantine(
    struct age_core *core,
    age_module_id_t module_id,
    const struct age_fault_report *fault);
age_status_t age_module_watchdog_configure(struct age_core *core,
                                               age_module_id_t module_id,
                                               uint64_t timeout_ns);
age_status_t age_module_heartbeat(struct age_core *core,
                                      age_module_id_t module_id);
age_status_t age_core_watchdog_poll(struct age_core *core);

age_status_t age_process_self(struct age_core *core,
                                  age_module_id_t owner_module,
                                  age_process_id_t *process_out);
age_status_t age_process_get_info(
    struct age_core *core,
    age_module_id_t owner_module,
    age_process_id_t process,
    struct age_process_info *info_out);
age_status_t age_thread_create(struct age_core *core,
                                   age_module_id_t owner_module,
                                   uintptr_t entry,
                                   uintptr_t user_context,
                                   uint32_t priority,
                                   age_thread_id_t *thread_out);
age_status_t age_thread_get_info(
    struct age_core *core,
    age_module_id_t owner_module,
    age_thread_id_t thread,
    struct age_thread_info *info_out);
age_status_t age_thread_yield(struct age_core *core,
                                  age_module_id_t owner_module,
                                  age_thread_id_t thread);
age_status_t age_thread_sleep(struct age_core *core,
                                  age_module_id_t owner_module,
                                  age_thread_id_t thread,
                                  uint64_t delay_ns);
age_status_t age_thread_exit(struct age_core *core,
                                 age_module_id_t owner_module,
                                 age_thread_id_t thread,
                                 age_status_t status);
age_status_t age_thread_park(struct age_core *core,
                                 age_module_id_t owner_module,
                                 age_thread_id_t thread,
                                 uint64_t wait_key);
age_status_t age_thread_unpark(struct age_core *core,
                                   age_module_id_t owner_module,
                                   uint64_t wait_key,
                                   uint32_t count,
                                   uint32_t *woken_out);
age_status_t age_process_handle_close(struct age_core *core,
                                          age_module_id_t owner_module,
                                          uint64_t handle);
age_status_t age_process_release_owner(struct age_core *core,
                                           age_module_id_t owner_module);
age_status_t age_thread_dispatch(struct age_core *core,
                                     uint64_t now_ns);

age_status_t age_service_publish(
    struct age_core *core,
    age_module_id_t provider_module,
    const struct age_service_descriptor *descriptor,
    const struct age_method_descriptor *methods,
    uint32_t method_count);
age_status_t age_service_unpublish(struct age_core *core,
                                       age_module_id_t provider_module,
                                       const struct age_uuid *service_uuid,
                                       uint16_t interface_major);
age_status_t age_service_acquire(
    struct age_core *core,
    age_module_id_t consumer_module,
    const struct age_uuid *service_uuid,
    uint32_t minimum_version,
    struct age_service_ref *service_out);
age_status_t age_service_call(
    struct age_core *core,
    const struct age_service_ref *service,
    uint32_t method_id,
    const void *request,
    size_t request_size,
    void *response,
    size_t *response_size);
age_status_t age_service_generation(
    struct age_core *core,
    const struct age_uuid *service_uuid,
    uint16_t interface_major,
    uint32_t method_id,
    uint64_t *generation_out);

/* Service provider snapshot reported to the control plane to identify which module owns an API. */
struct age_service_info {
    struct age_uuid uuid;
    uint32_t interface_version;
    uint32_t provider_module;
    uint32_t method_count;
    uint32_t flags;
    char name[AGE_SERVICE_NAME_MAX];
    char description[AGE_SERVICE_DESC_MAX];
};

age_status_t age_service_list(struct age_core *core,
                                  struct age_service_info *entries,
                                  uint32_t capacity,
                                  uint32_t *count_out,
                                  uint32_t *total_out);

age_status_t age_patch_begin(
    struct age_core *core,
    age_module_id_t patch_module,
    const struct age_patch_manifest *manifest,
    struct age_patch_transaction *transaction);
age_status_t age_patch_stage(
    struct age_patch_transaction *transaction,
    const struct age_patch_operation *operation);
age_status_t age_patch_commit(struct age_patch_transaction *transaction);
void age_patch_abort(struct age_patch_transaction *transaction);
age_status_t age_patch_remove(struct age_core *core,
                                  age_patch_id_t patch_id);
age_status_t age_patch_remove_owned(struct age_core *core,
                                        age_module_id_t patch_module,
                                        age_patch_id_t patch_id);

age_status_t age_core_mark_stable(struct age_core *core);
bool age_core_identity_quarantined(struct age_core *core,
                                     const struct age_identity *identity);
uint32_t age_core_recovery_patch_count(struct age_core *core);
uint64_t age_core_lock_timeout_count(struct age_core *core);
age_status_t age_core_recovery_patch(
    struct age_core *core,
    uint32_t index,
    struct age_identity *identity_out);
void age_core_panic(struct age_core *core,
                      const struct age_fault_report *fault);

#endif
