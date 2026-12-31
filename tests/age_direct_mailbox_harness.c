#include "age/direct_mailbox.h"

#include "age/kernel_task.h"
#include <stdio.h>
#include <string.h>

#define MEMORY_SIZE (64U * 1024U)
#define PAGE_OFFSET 0x1000000000ULL
#define PHYSICAL_START 0x1000ULL
#define PGD_PA 0x3000ULL
#define USER_VA_BASE 0x4000000000ULL
#define USER_ARRAY_OFFSET 0x4000U

struct memory {
    unsigned char bytes[MEMORY_SIZE];
};

struct dispatch_state {
    unsigned int calls;
};

#define CHECK(expression)                                                      \
    do {                                                                       \
        if (!(expression)) {                                                   \
            fprintf(stderr, "CHECK failed at %s:%d: %s\n", __FILE__,           \
                    __LINE__, #expression);                                    \
            return 1;                                                          \
        }                                                                      \
    } while (0)

static age_status_t read_memory(void *context,
                                  uint64_t physical,
                                  void *buffer,
                                  size_t size)
{
    struct memory *memory = context;

    if (physical > MEMORY_SIZE || size > MEMORY_SIZE - physical)
        return AGE_ECORRUPT;
    memcpy(buffer, &memory->bytes[physical], size);
    return AGE_OK;
}

static uint64_t kva(uint64_t physical)
{
    return PAGE_OFFSET + physical - PHYSICAL_START;
}

static age_status_t read_user(void *context,
                                uint64_t root_physical,
                                uint64_t virtual_address,
                                void *buffer,
                                size_t size)
{
    struct memory *memory = context;
    uint64_t offset;

    if (root_physical != PGD_PA || virtual_address < USER_VA_BASE)
        return AGE_ECORRUPT;
    offset = USER_ARRAY_OFFSET + (virtual_address - USER_VA_BASE);
    if (offset > MEMORY_SIZE || size > MEMORY_SIZE - offset)
        return AGE_ECORRUPT;
    memcpy(buffer, &memory->bytes[offset], size);
    return AGE_OK;
}

static age_status_t write_user(void *context,
                                 uint64_t root_physical,
                                 uint64_t virtual_address,
                                 const void *buffer,
                                 size_t size)
{
    struct memory *memory = context;
    uint64_t offset;

    if (root_physical != PGD_PA || virtual_address < USER_VA_BASE)
        return AGE_ECORRUPT;
    offset = USER_ARRAY_OFFSET + (virtual_address - USER_VA_BASE);
    if (offset > MEMORY_SIZE || size > MEMORY_SIZE - offset)
        return AGE_ECORRUPT;
    memcpy(&memory->bytes[offset], buffer, size);
    return AGE_OK;
}

static age_status_t dispatch(void *context,
                               uint32_t opcode,
                               const void *request,
                               size_t request_size,
                               void *response,
                               size_t response_capacity,
                               size_t *response_size)
{
    struct dispatch_state *state = context;

    if (opcode != AGE_IPC_PING || request_size != 5U ||
        memcmp(request, "hello", 5U) != 0)
        return AGE_EINVAL;
    if (response_capacity < 4U)
        return AGE_ENOSPC;
    memcpy(response, "pong", 4U);
    *response_size = 4U;
    ++state->calls;
    return AGE_OK;
}

static void setup_profile_and_tasks(struct memory *memory,
                                     struct age_kernel_profile *profile)
{
    uint64_t first_task = kva(PHYSICAL_START);
    uint64_t second_task = kva(0x1200ULL);
    uint64_t mm = kva(0x1400ULL);
    uint64_t first_node = first_task + 0x10ULL;
    uint64_t second_node = second_task + 0x10ULL;

    memset(memory, 0, sizeof(*memory));
    memset(profile, 0, sizeof(*profile));
    profile->magic = AGE_KERNEL_PROFILE_MAGIC;
    profile->version = AGE_KERNEL_PROFILE_VERSION;
    profile->struct_size = sizeof(*profile);
    profile->flags = AGE_KERNEL_PROFILE_HAS_KERNEL_ROOT |
                     AGE_KERNEL_PROFILE_HAS_INIT_TASK |
                     AGE_KERNEL_PROFILE_HAS_PAGE_OFFSET;
    profile->page_shift = 12U;
    profile->levels = 4U;
    profile->va_bits = 48U;
    profile->pa_bits = 40U;
    profile->kernel_root_pa = 0x2000ULL;
    profile->init_task_va = first_task;
    profile->page_offset = PAGE_OFFSET;
    profile->physical_start = PHYSICAL_START;
    profile->physical_end = PHYSICAL_START + MEMORY_SIZE;
    profile->offsets.task_tasks = 0x10U;
    profile->offsets.task_pid = 0x20U;
    profile->offsets.task_tgid = 0x24U;
    profile->offsets.task_comm = 0x30U;
    profile->offsets.task_mm = 0x40U;
    profile->offsets.mm_pgd = 0x8U;

    memcpy(memory->bytes + PHYSICAL_START + 0x10U, &second_node,
           sizeof(second_node));
    memcpy(memory->bytes + PHYSICAL_START + 0x20U, &(uint32_t){1}, 4U);
    memcpy(memory->bytes + PHYSICAL_START + 0x24U, &(uint32_t){1}, 4U);
    memcpy(memory->bytes + PHYSICAL_START + 0x30U, "other", 5U);
    memcpy(memory->bytes + PHYSICAL_START + 0x40U, &mm, sizeof(mm));
    memcpy(memory->bytes + PHYSICAL_START + 0x10U, &first_node, 0U);

    memcpy(memory->bytes + 0x1200U + 0x10U, &first_node,
           sizeof(first_node));
    memcpy(memory->bytes + 0x1200U + 0x20U, &(uint32_t){4242}, 4U);
    memcpy(memory->bytes + 0x1200U + 0x24U, &(uint32_t){4242}, 4U);
    memcpy(memory->bytes + 0x1200U + 0x30U, "age_direct", 10U);
    memcpy(memory->bytes + 0x1200U + 0x40U, &mm, sizeof(mm));
    memcpy(memory->bytes + 0x1400U + 0x8U, &(uint64_t){kva(PGD_PA)},
           sizeof(uint64_t));
}

static int test_process_lookup(struct memory *memory,
                                struct age_kernel_profile *profile)
{
    struct age_kernel_process process;
    age_status_t status;

    status = age_kernel_find_process_by_comm(profile, read_memory, memory,
                                               "age_direct", &process);
    CHECK(status == AGE_OK);
    CHECK(process.pid == 4242U);
    CHECK(process.pgd_pa == PGD_PA);
    status = age_kernel_find_process_by_comm(profile, read_memory, memory,
                                               "missing", &process);
    CHECK(status == AGE_ENOENT);
    return 0;
}

static void store_mailbox(struct memory *memory,
                            const struct age_direct_mailbox *mailbox)
{
    memcpy(&memory->bytes[USER_ARRAY_OFFSET], mailbox, sizeof(*mailbox));
}

static struct age_direct_mailbox load_mailbox(struct memory *memory)
{
    struct age_direct_mailbox mailbox;

    memcpy(&mailbox, &memory->bytes[USER_ARRAY_OFFSET], sizeof(mailbox));
    return mailbox;
}

static int test_mailbox_poll(struct memory *memory,
                              struct age_kernel_profile *profile)
{
    struct age_direct_mailbox_context context;
    struct age_direct_mailbox mailbox;
    struct dispatch_state state;
    unsigned char request_buffer[8];
    unsigned char response_buffer[8];
    age_status_t status;

    memset(&state, 0, sizeof(state));
    memset(request_buffer, 0, sizeof(request_buffer));
    memset(response_buffer, 0, sizeof(response_buffer));
    memcpy(&memory->bytes[USER_ARRAY_OFFSET + 0x1000U], "hello", 5U);
    mailbox = (struct age_direct_mailbox){0};
    mailbox.magic = AGE_DIRECT_MAILBOX_MAGIC;
    mailbox.version = AGE_DIRECT_MAILBOX_VERSION;
    mailbox.state = AGE_IPC_REQUEST;
    mailbox.opcode = AGE_IPC_PING;
    mailbox.sequence = 7U;
    mailbox.request_size = 5U;
    mailbox.response_capacity = 8U;
    mailbox.request_va = USER_VA_BASE + 0x1000U;
    mailbox.response_va = USER_VA_BASE + 0x2000U;
    store_mailbox(memory, &mailbox);

    context = (struct age_direct_mailbox_context){
        .profile = profile,
        .phys_read = read_memory,
        .phys_context = memory,
        .read_virtual = read_user,
        .write_virtual = write_user,
        .virtual_context = memory,
        .dispatch = dispatch,
        .dispatch_context = &state,
        .request_buffer = request_buffer,
        .response_buffer = response_buffer,
        .request_capacity = sizeof(request_buffer),
        .response_capacity = sizeof(response_buffer),
        .task_comm = AGE_DIRECT_TASK_COMM,
        .mailbox_va = USER_VA_BASE,
    };
    status = age_direct_mailbox_poll(&context);
    CHECK(status == AGE_OK);
    CHECK(state.calls == 1U);
    CHECK(memcmp(request_buffer, "hello", 5U) == 0);
    CHECK(memcmp(response_buffer, "pong", 4U) == 0);
    mailbox = load_mailbox(memory);
    CHECK(mailbox.state == AGE_IPC_RESPONSE);
    CHECK(mailbox.status == AGE_OK);
    CHECK(mailbox.response_size == 4U);
    CHECK(memcmp(&memory->bytes[USER_ARRAY_OFFSET + 0x2000U],
                 "pong", 4U) == 0);

    status = age_direct_mailbox_poll(&context);
    CHECK(status == AGE_OK);
    CHECK(state.calls == 1U);

    mailbox.magic = 0U;
    store_mailbox(memory, &mailbox);
    status = age_direct_mailbox_poll(&context);
    CHECK(status == AGE_EINVAL);
    return 0;
}

int main(void)
{
    struct memory memory;
    struct age_kernel_profile profile;

    setup_profile_and_tasks(&memory, &profile);
    if (test_process_lookup(&memory, &profile) != 0)
        return 1;
    if (test_mailbox_poll(&memory, &profile) != 0)
        return 1;
    printf("age direct mailbox harness: OK\n");
    return 0;
}
