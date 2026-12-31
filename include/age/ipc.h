#ifndef AGE_IPC_H
#define AGE_IPC_H

#include "age/boot_trace.h"
#include "age/xox_abi.h"
#include "age_config.h"

#define AGE_IPC_MAGIC 0x49454741U
#define AGE_IPC_VERSION 8U
#define AGE_IPC_CONTROL_DATA_SIZE (8U * 1024U * 1024U)
#define AGE_IPC_SERVICE_DATA_SIZE (128U * 1024U)
#define AGE_IPC_MAX_METHODS 64U
#define AGE_IPC_LOG_MESSAGE_SIZE 96U
#define AGE_IPC_LOG_CAPACITY 256U

enum age_ipc_state {
    AGE_IPC_IDLE = 0,
    AGE_IPC_REQUEST,
    AGE_IPC_PROCESSING,
    AGE_IPC_RESPONSE,
    AGE_IPC_CANCELLED,
};

enum age_ipc_opcode {
    AGE_IPC_PING = 1,
    AGE_IPC_GET_INFO,
    AGE_IPC_XOX_LOAD,
    AGE_IPC_XOX_UNLOAD,
    AGE_IPC_MARK_STABLE,
    AGE_IPC_SERVICE_CALL,
    AGE_IPC_ASYNC_SERVICE_REGISTER,
    AGE_IPC_ASYNC_SERVICE_UNREGISTER,
    AGE_IPC_LOG_READ,
    AGE_IPC_XOX_UPDATE,
    AGE_IPC_XOX_LIST,
    AGE_IPC_SERVICE_LIST,
    AGE_IPC_PHYS_READ,
    AGE_IPC_PHYS_WRITE,
};

enum age_ipc_runtime_state {
    AGE_IPC_RUNTIME_RESET = 0,
    AGE_IPC_RUNTIME_BOOTING,
    AGE_IPC_RUNTIME_READY,
    AGE_IPC_RUNTIME_PANIC,
};

struct age_ipc_mailbox {
    volatile uint32_t state;
    uint32_t opcode;
    uint64_t sequence;
    age_status_t status;
    uint32_t request_size;
    uint32_t response_capacity;
    uint32_t response_size;
    uint32_t reserved;
};

struct age_ipc_info {
    uint32_t abi_version;
    uint32_t runtime_state;
    uint64_t boot_generation;
    uint64_t resident_mpidr;
    uint64_t linux_provider_module;
    uint64_t managed_memory;
    uint64_t total_available;
    uint64_t arena_size;
    uint64_t arena_available;
    uint64_t xox_pool_size;
    uint64_t xox_pool_available;
    uint64_t module_heap_size;
    uint64_t module_heap_available;
    uint64_t module_heap_allocated;
    uint64_t module_heap_peak;
    uint64_t module_memory_limit;
    uint64_t core_pool_borrowed;
    uint64_t core_pool_borrowed_peak;
    uint64_t xox_arena_borrowed;
    uint64_t xox_arena_borrowed_peak;
    uint64_t allocation_failures;
    uint64_t invalid_free_events;
    uint64_t memory_corruption_events;
    uint64_t lock_timeout_events;
    uint64_t module_exception_events;
    uint64_t module_timeout_events;
    uint64_t module_stack_corruption_events;
    uint64_t module_update_events;
    uint64_t module_update_failure_events;
    uint64_t timer_deferred_events;
    uint64_t unexpected_interrupt_events;
    uint64_t spurious_interrupt_events;
    struct age_fault_report last_module_fault;
    uint32_t loaded_xox_modules;
    uint32_t feature_flags;
};

#define AGE_IPC_FEATURE_MEMORY_BORROWING (1U << 0)
#define AGE_IPC_FEATURE_MEMORY_GUARDS (1U << 1)
#define AGE_IPC_FEATURE_BOUNDED_LOCKS (1U << 2)
#define AGE_IPC_FEATURE_RESIDENT_LOG (1U << 3)
#define AGE_IPC_FEATURE_MODULE_HEAP (1U << 4)
#define AGE_IPC_FEATURE_GUARDED_EXECUTION (1U << 5)
#define AGE_IPC_FEATURE_PREEMPTIVE_WATCHDOG (1U << 6)
#define AGE_IPC_FEATURE_ATOMIC_XOX_UPDATE (1U << 7)

struct age_ipc_xox_update {
    age_module_id_t module_id;
    uint32_t image_size;
    uint32_t reserved;
};

struct age_ipc_xox_list_request {
    uint32_t max_entries;
    uint32_t reserved;
};

struct age_ipc_xox_list_response {
    uint32_t entry_count;
    uint32_t total_entries;
    uint32_t reserved[2];
};

/* Physical memory access: used directly by the control plane without a module. Size is capped by the resident. */
struct age_ipc_phys_request {
    uint64_t physical;
    uint32_t size;
    uint32_t reserved;
};

#define AGE_IPC_PHYS_MAX (1024U * 1024U)

struct age_ipc_service_list_request {
    uint32_t max_entries;
    uint32_t reserved;
};

struct age_ipc_service_list_response {
    uint32_t entry_count;
    uint32_t total_entries;
    uint32_t reserved[2];
};

/* Same layout as struct age_service_info, used as an uplink entry on the control channel. */
struct age_ipc_service_info {
    struct age_uuid uuid;
    uint32_t interface_version;
    uint32_t provider_module;
    uint32_t method_count;
    uint32_t flags;
    char name[AGE_SERVICE_NAME_MAX];
    char description[AGE_SERVICE_DESC_MAX];
};

struct age_ipc_service_call {
    struct age_uuid service_uuid;
    uint32_t minimum_version;
    uint32_t method_id;
    uint32_t request_size;
    uint32_t response_capacity;
};

struct age_ipc_async_service {
    struct age_service_descriptor descriptor;
    uint32_t method_count;
    uint32_t method_ids[AGE_IPC_MAX_METHODS];
};

struct age_ipc_async_claim {
    uint64_t ticket;
    struct age_uuid service_uuid;
    uint32_t interface_version;
    uint32_t method_id;
    age_module_id_t consumer_module;
    age_module_id_t provider_module;
    uint32_t request_size;
    uint32_t response_capacity;
};

struct age_ipc_log_read_request {
    uint64_t cursor;
    uint32_t max_records;
    uint32_t reserved;
};

struct age_ipc_log_read_response {
    uint64_t next_cursor;
    uint64_t dropped_records;
    uint32_t record_count;
    uint32_t reserved;
};

struct age_ipc_log_record {
    uint64_t sequence;
    uint64_t timestamp_ns;
    uint32_t level;
    uint32_t message_size;
    char message[AGE_IPC_LOG_MESSAGE_SIZE];
};

/*
 * Control ring: a fixed pool of ioctl-shaped command slots.  The Linux side
 * publishes a slot by release-storing AGE_IPC_RING_REQUEST and bumping
 * `producer`; the resident consumes in `consumer` order and answers in place.
 * Requests whose payload does not fit the slot stay on the legacy mailbox.
 */
#define AGE_IPC_RING_SLOTS 32U
#define AGE_IPC_RING_SLOT_DATA_SIZE 4096U

enum age_ipc_ring_state {
    AGE_IPC_RING_FREE = 0,
    AGE_IPC_RING_REQUEST,
    AGE_IPC_RING_PROCESSING,
    AGE_IPC_RING_RESPONSE,
    AGE_IPC_RING_CANCELLED,
};

struct age_ipc_ring_slot {
    volatile uint32_t state;
    uint32_t opcode;
    uint64_t sequence;
    age_status_t status;
    uint32_t request_size;
    uint32_t response_size;
    uint32_t reserved;
    uint8_t payload[AGE_IPC_RING_SLOT_DATA_SIZE];
};

struct age_ipc_ring {
    volatile uint32_t producer;
    volatile uint32_t consumer;
    uint32_t slot_count;
    uint32_t reserved;
    struct age_ipc_ring_slot slots[AGE_IPC_RING_SLOTS];
};

struct age_ipc_region {
    uint32_t magic;
    uint32_t version;
    uint32_t struct_size;
    volatile uint32_t runtime_state;
    uint64_t boot_generation;
    uint64_t resident_mpidr;
    uint64_t linux_provider_module;
    struct age_ipc_mailbox control;
    struct age_ipc_mailbox service;
    uint8_t control_data[AGE_IPC_CONTROL_DATA_SIZE];
    uint8_t service_data[AGE_IPC_SERVICE_DATA_SIZE];
    struct age_ipc_ring control_ring;
};

_Static_assert(sizeof(struct age_ipc_info) == 320U,
               "Arrogance info wire layout changed");
_Static_assert(sizeof(struct age_ipc_log_record) == 120U,
               "Arrogance log wire layout changed");
_Static_assert(sizeof(struct age_xox_module_info) == 128U,
               "Arrogance XOX module wire layout changed");

_Static_assert(sizeof(struct age_ipc_region) <=
                   AGE_IPC_SIZE - AGE_BOOT_TRACE_SIZE -
                       AGE_AGENT_MAILBOX_SIZE,
               "Arrogance IPC ABI exceeds the reserved IPC window");

static inline void age_ipc_barrier(void)
{
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
}

static inline uint32_t age_ipc_state_load(
    const volatile struct age_ipc_mailbox *mailbox)
{
    return __atomic_load_n(&mailbox->state, __ATOMIC_ACQUIRE);
}

static inline void age_ipc_state_store(
    volatile struct age_ipc_mailbox *mailbox,
    uint32_t state)
{
    __atomic_store_n(&mailbox->state, state, __ATOMIC_RELEASE);
}

static inline bool age_ipc_state_compare_exchange(
    volatile struct age_ipc_mailbox *mailbox,
    uint32_t *expected,
    uint32_t desired)
{
    return __atomic_compare_exchange_n(&mailbox->state, expected, desired,
                                       false, __ATOMIC_ACQ_REL,
                                       __ATOMIC_ACQUIRE);
}

#endif
