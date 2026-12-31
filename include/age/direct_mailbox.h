#ifndef AGE_DIRECT_MAILBOX_H
#define AGE_DIRECT_MAILBOX_H

#include "age/ipc.h"
#include "age/kernel_profile.h"
#include "age/physmem.h"

/*
 * SA (Standalone) control channel: a userland helper maps one anonymous page
 * at AGE_DIRECT_MAILBOX_VA and sets its process comm to AGE_DIRECT_TASK_COMM
 * without requiring the LKM ringmap.  AGE walks init_task, translates the
 * mailbox VA through the target process page tables, and exchanges
 * request/response payloads through user buffers whose virtual addresses are
 * named in the mailbox itself.
 */
#define AGE_DIRECT_MAILBOX_MAGIC 0x44454741U
#define AGE_DIRECT_MAILBOX_VERSION 1U
#define AGE_DIRECT_MAILBOX_VA 0x0000004000000000ULL
#define AGE_DIRECT_TASK_COMM "age_direct"
#define AGE_DIRECT_MAX_TRANSFER AGE_IPC_CONTROL_DATA_SIZE

struct age_direct_mailbox {
    uint32_t magic;
    uint32_t version;
    volatile uint32_t state;
    uint32_t opcode;
    uint64_t sequence;
    age_status_t status;
    uint32_t request_size;
    uint32_t response_capacity;
    uint32_t response_size;
    uint32_t reserved0;
    uint64_t request_va;
    uint64_t response_va;
    uint64_t client_cookie;
    uint64_t reserved[4];
};

_Static_assert(sizeof(struct age_direct_mailbox) == 104U,
               "Arrogance SA mailbox ABI changed");

typedef age_status_t (*age_direct_read_fn)(
    void *context,
    uint64_t root_physical,
    uint64_t virtual_address,
    void *buffer,
    size_t size);
typedef age_status_t (*age_direct_write_fn)(
    void *context,
    uint64_t root_physical,
    uint64_t virtual_address,
    const void *buffer,
    size_t size);
typedef age_status_t (*age_direct_dispatch_fn)(
    void *context,
    uint32_t opcode,
    const void *request,
    size_t request_size,
    void *response,
    size_t response_capacity,
    size_t *response_size);

struct age_direct_mailbox_context {
    const struct age_kernel_profile *profile;
    age_phys_read_fn phys_read;
    void *phys_context;
    age_direct_read_fn read_virtual;
    age_direct_write_fn write_virtual;
    void *virtual_context;
    age_direct_dispatch_fn dispatch;
    void *dispatch_context;
    uint8_t *request_buffer;
    uint8_t *response_buffer;
    size_t request_capacity;
    size_t response_capacity;
    const char *task_comm;
    uint64_t mailbox_va;
};

/*
 * Poll one userland mailbox.  Returns AGE_OK when the mailbox was idle or a
 * request was completed, AGE_ENOENT when no matching process exists, and an
 * error for malformed mailboxes or failed memory transfers.
 */
age_status_t age_direct_mailbox_poll(
    const struct age_direct_mailbox_context *context);

#endif
