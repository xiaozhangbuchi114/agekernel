#include "age/resident.h"
#include "age/direct_mailbox.h"
#include "age/kernel_anchors.h"
#include "age/mmu.h"
#include "age/psci.h"
#include "age/spinlock.h"
#include "include/age_boot_common.h"
#include "include/age_config.h"

#define AGE_RESIDENT_WATCHDOG_PERIOD_NS 100000000ULL
#define AGE_RESIDENT_POOL_ALLOCATION_MAGIC 0x4D454741U
#define AGE_RESIDENT_POOL_CANARY 0xd1b54a32d192ed03ULL
#define AGE_MODULE_ALLOCATION_CANARY 0x94d049bb133111ebULL
#define AGE_MODULE_MAX_ALIGNMENT (2U * 1024U * 1024U)

_Static_assert((AGE_MODULE_EXECUTION_STACK_SIZE &
                (AGE_PAGE_SIZE - 1U)) == 0,
               "Arrogance module execution stacks must be page aligned");

struct age_resident_pool_allocation {
    uint32_t magic;
    uint32_t state;
    void *base;
    size_t span;
    size_t requested_size;
    uint64_t canary;
};

struct age_module_allocation {
    bool in_use;
    age_module_id_t module_id;
    void *address;
    void *base;
    size_t allocation_size;
    size_t requested_size;
    uint64_t canary;
};

extern uint8_t age_runtime_end[];
extern uint8_t age_runtime_text_start[];
extern uint8_t age_runtime_text_end[];
extern uint8_t age_resident_stack_start[];
extern uint8_t age_resident_stack_end[];
extern uint8_t age_resident_exception_stack_start[];
extern const struct age_kernel_profile age_embedded_kernel_profile
    __attribute__((weak));
extern const struct age_kernel_anchors age_embedded_kernel_anchors
    __attribute__((weak));

static const struct age_kernel_profile *age_resident_embedded_profile;
static const struct age_kernel_anchors *age_resident_embedded_anchors;
static uint64_t age_resident_next_profile_resolve;

static struct age_resident age_resident_state;
struct age_resident_execution *volatile
    age_resident_current_execution;

static void age_resident_zero(void *address, size_t size);
static void age_resident_relax(void *context);
static uint64_t age_resident_time_ns(void *context);
static void age_resident_log(void *context,
                               uint32_t level,
                               const char *message);

static uint64_t age_resident_add_u64(uint64_t left, uint64_t right)
{
    return right > UINT64_MAX - left ? UINT64_MAX : left + right;
}

uint64_t age_resident_now(struct age_resident *resident)
{
    return age_resident_time_ns(resident);
}

void age_resident_pause(struct age_resident *resident)
{
    age_resident_relax(resident);
}

uint64_t age_resident_add_u64_public(uint64_t left, uint64_t right)
{
    return age_resident_add_u64(left, right);
}

static bool age_resident_execution_pointer_valid(
    struct age_resident *resident,
    struct age_resident_execution *execution)
{
    return resident && execution &&
        (uintptr_t)execution >= (uintptr_t)resident->executions &&
        (uintptr_t)execution <
            (uintptr_t)(resident->executions +
                        AGE_MODULE_EXECUTION_DEPTH) &&
        ((uintptr_t)execution - (uintptr_t)resident->executions) %
                sizeof(*execution) ==
            0U;
}

static bool age_resident_recovery_stack_valid(
    struct age_resident *resident,
    struct age_resident_execution *execution)
{
    size_t depth;
    uintptr_t lower;
    uintptr_t upper;

    if (!age_resident_execution_pointer_valid(resident, execution))
        return false;
    depth = (size_t)(execution - resident->executions);
    if (!depth) {
        lower = (uintptr_t)age_resident_stack_start + AGE_PAGE_SIZE;
        upper = (uintptr_t)age_resident_stack_end;
    } else {
        struct age_resident_execution *parent =
            &resident->executions[depth - 1U];
        uintptr_t stack_region;

        if (!resident->execution_stack_allocation ||
            !__atomic_load_n(&parent->active, __ATOMIC_ACQUIRE))
            return false;
        stack_region =
            (uintptr_t)resident->execution_stack_allocation +
            (depth - 1U) * (AGE_MODULE_EXECUTION_STACK_SIZE +
                            2U * AGE_PAGE_SIZE);
        lower = stack_region + AGE_PAGE_SIZE + 16U;
        upper = stack_region + AGE_PAGE_SIZE +
                AGE_MODULE_EXECUTION_STACK_SIZE;
        if (parent->stack_low != lower || parent->stack_top != upper)
            return false;
    }
    return upper >= lower &&
           upper - lower >= AGE_MODULE_CALL_FRAME_SIZE &&
           execution->recovery_sp >= lower &&
           execution->recovery_sp <=
               upper - AGE_MODULE_CALL_FRAME_SIZE &&
           !(execution->recovery_sp & 15U) &&
           execution->recovery_pc >=
               (uintptr_t)age_runtime_text_start &&
           execution->recovery_pc < (uintptr_t)age_runtime_text_end;
}

static bool age_resident_irq(struct age_resident *resident,
                               struct age_exception_frame *frame)
{
    struct age_resident_execution *execution;
    uint32_t acknowledge;
    uint32_t interrupt_id;
    uint64_t now;
    uint64_t deferred_deadline;
    age_status_t status;

    acknowledge = age_interrupt_ack(&resident->interrupts);
    interrupt_id = acknowledge & 0xffffffU;
    if (interrupt_id >= 1020U) {
        __atomic_fetch_add(&resident->interrupts.spurious_interrupts, 1U,
                           __ATOMIC_RELAXED);
        return true;
    }
    if (interrupt_id != resident->interrupts.timer_intid) {
        bool masked;

        __atomic_fetch_add(&resident->interrupts.unexpected_interrupts, 1U,
                           __ATOMIC_RELAXED);
        masked = age_interrupt_mask_local(&resident->interrupts,
                                            interrupt_id);
        age_interrupt_complete(&resident->interrupts, acknowledge);
        return masked;
    }
    age_timer_disarm(&resident->interrupts);
    execution = __atomic_load_n(&age_resident_current_execution,
                                __ATOMIC_ACQUIRE);
    if (!age_resident_execution_pointer_valid(resident, execution) ||
        !__atomic_load_n(&execution->active, __ATOMIC_ACQUIRE)) {
        __atomic_fetch_add(&resident->interrupts.unexpected_interrupts, 1U,
                           __ATOMIC_RELAXED);
        age_interrupt_complete(&resident->interrupts, acknowledge);
        return true;
    }
    if (frame->elr >= execution->text_start &&
        frame->elr < execution->text_end &&
        age_resident_recovery_stack_valid(resident, execution)) {
        age_resident_zero(&execution->fault, sizeof(execution->fault));
        execution->fault.reason = AGE_FAULT_WATCHDOG_TIMEOUT;
        execution->fault.suspected_module = execution->module_id;
        execution->fault.pc = frame->elr;
        execution->fault.lr = frame->x[30];
        execution->fault.sp = frame->sp;
        execution->fault.esr = frame->esr;
        execution->fault.far = frame->far;
        execution->result = AGE_ETIMEOUT;
        __atomic_fetch_add(&resident->module_timeout_events, 1U,
                           __ATOMIC_RELAXED);
        frame->sp = execution->recovery_sp;
        frame->elr = execution->recovery_pc;
        age_interrupt_complete(&resident->interrupts, acknowledge);
        return true;
    }
    if (execution->deferred_timer_interrupts < AGE_TIMER_DEFER_LIMIT) {
        ++execution->deferred_timer_interrupts;
        __atomic_fetch_add(&resident->interrupts.deferred_timer_interrupts,
                           1U, __ATOMIC_RELAXED);
        now = age_resident_time_ns(resident);
        deferred_deadline = now >
                UINT64_MAX - AGE_TIMER_DEFER_PERIOD_NS
            ? UINT64_MAX
            : now + AGE_TIMER_DEFER_PERIOD_NS;
        status = age_timer_arm_deadline(&resident->interrupts,
                                          deferred_deadline);
        age_interrupt_complete(&resident->interrupts, acknowledge);
        if (status == AGE_OK)
            return true;
    } else {
        age_interrupt_complete(&resident->interrupts, acknowledge);
    }
    return false;
}

void age_resident_exception(struct age_exception_frame *frame)
{
    struct age_resident *resident = &age_resident_state;
    struct age_resident_execution *execution;
    struct age_fault_report fault;

    if (frame && frame->vector == AGE_EXCEPTION_CURRENT_SPX_IRQ &&
        resident->interrupts.initialized &&
        age_resident_irq(resident, frame))
        return;
    execution = __atomic_load_n(&age_resident_current_execution,
                                __ATOMIC_ACQUIRE);
    if (frame &&
        frame->vector == AGE_EXCEPTION_CURRENT_SPX_SYNC &&
        age_resident_execution_pointer_valid(resident, execution) &&
        __atomic_load_n(&execution->active, __ATOMIC_ACQUIRE) &&
        frame->elr >= execution->text_start &&
        frame->elr < execution->text_end &&
        age_resident_recovery_stack_valid(resident, execution)) {
        age_resident_zero(&execution->fault, sizeof(execution->fault));
        execution->fault.reason = AGE_FAULT_MODULE_EXCEPTION;
        execution->fault.suspected_module = execution->module_id;
        execution->fault.pc = frame->elr;
        execution->fault.lr = frame->x[30];
        execution->fault.sp = frame->sp;
        execution->fault.esr = frame->esr;
        execution->fault.far = frame->far;
        execution->result = AGE_EPANIC;
        __atomic_fetch_add(&resident->module_exception_events, 1U,
                           __ATOMIC_RELAXED);
        frame->sp = execution->recovery_sp;
        frame->elr = execution->recovery_pc;
        return;
    }

    if (resident->ipc)
        resident->ipc->runtime_state = AGE_IPC_RUNTIME_PANIC;
    if (resident->core) {
        age_resident_zero(&fault, sizeof(fault));
        if (frame && frame->vector == AGE_EXCEPTION_CURRENT_SPX_IRQ) {
            fault.reason = execution &&
                                   execution->deferred_timer_interrupts >=
                                       AGE_TIMER_DEFER_LIMIT
                               ? AGE_FAULT_WATCHDOG_TIMEOUT
                               : AGE_FAULT_ENVIRONMENT_CORRUPTION;
        } else {
            fault.reason = AGE_FAULT_MODULE_EXCEPTION;
        }
        if (execution)
            fault.suspected_module = execution->module_id;
        if (frame) {
            fault.pc = frame->elr;
            fault.lr = frame->x[30];
            fault.sp = frame->sp;
            fault.esr = frame->esr;
            fault.far = frame->far;
        }
        age_core_panic(resident->core, &fault);
    }
    if (resident->psci_conduit)
        (void)age_psci_call(resident->psci_conduit,
                              AGE_PSCI_SYSTEM_RESET, 0, 0, 0);
    for (;;)
        age_resident_relax(NULL);
}

static void age_resident_zero(void *address, size_t size)
{
    uint8_t *bytes = address;

    while (size--)
        *bytes++ = 0;
}

static void age_resident_copy(void *destination,
                                const void *source,
                                size_t size)
{
    uint8_t *out = destination;
    const uint8_t *in = source;

    while (size--)
        *out++ = *in++;
}

static bool age_resident_power_of_two(size_t value)
{
    return value && !(value & (value - 1U));
}

static bool age_resident_align_up(uintptr_t value,
                                    size_t alignment,
                                    uintptr_t *result)
{
    uintptr_t mask;

    if (!result || !age_resident_power_of_two(alignment))
        return false;
    mask = alignment - 1U;
    if (value > UINTPTR_MAX - mask)
        return false;
    *result = (value + mask) & ~mask;
    return true;
}

static void age_resident_update_peak(uint64_t *peak, uint64_t value)
{
    uint64_t current = __atomic_load_n(peak, __ATOMIC_RELAXED);

    while (current < value &&
           !__atomic_compare_exchange_n(peak, &current, value, false,
                                        __ATOMIC_RELAXED,
                                        __ATOMIC_RELAXED)) {
    }
}

static bool age_resident_subtract(uint64_t *counter, uint64_t value)
{
    uint64_t current = __atomic_load_n(counter, __ATOMIC_RELAXED);

    for (;;) {
        uint64_t next = current >= value ? current - value : 0;

        if (__atomic_compare_exchange_n(counter, &current, next, false,
                                        __ATOMIC_RELAXED,
                                        __ATOMIC_RELAXED))
            return current >= value;
    }
}

static uint64_t age_resident_pool_canary(
    const struct age_resident_pool_allocation *allocation,
    const void *payload)
{
    return AGE_RESIDENT_POOL_CANARY ^
           (uint64_t)(uintptr_t)allocation->base ^
           (uint64_t)(uintptr_t)payload ^
           (uint64_t)allocation->span ^
           (uint64_t)allocation->requested_size;
}

static bool age_resident_pool_range(const struct age_page_pool *pool,
                                      uintptr_t address,
                                      size_t size)
{
    uintptr_t end;

    if (!pool || pool->base > UINTPTR_MAX - pool->size ||
        address < pool->base || size > pool->size)
        return false;
    end = pool->base + pool->size;
    return address <= end - size;
}

static uint64_t age_resident_time_ns(void *context)
{
#if defined(__aarch64__)
    uint64_t counter;
    uint64_t frequency;
    uint64_t seconds;
    uint64_t remainder;

    (void)context;
    __asm__ volatile("mrs %0, cntpct_el0" : "=r"(counter));
    __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(frequency));
    if (!frequency)
        return 0;
    seconds = counter / frequency;
    remainder = counter % frequency;
    if (seconds > UINT64_MAX / 1000000000ULL)
        return UINT64_MAX;
    seconds *= 1000000000ULL;
    remainder = (remainder * 1000000000ULL) / frequency;
    return remainder > UINT64_MAX - seconds
        ? UINT64_MAX
        : seconds + remainder;
#else
    (void)context;
    return 0;
#endif
}

void *age_resident_memory_alloc(struct age_resident *resident,
                                  size_t size,
                                  size_t alignment)
{
    struct age_resident_pool_allocation *allocation;
    uintptr_t payload;
    void *base;
    size_t required;
    size_t span;
    uint64_t borrowed;
    void *address;

    if (!resident)
        return NULL;
    address = age_arena_alloc(&resident->arena, size, alignment);
    if (address)
        return address;
    if (!size || !age_resident_power_of_two(alignment))
        return NULL;
    if (alignment < 16U)
        alignment = 16U;
    if (size > SIZE_MAX - sizeof(*allocation) - sizeof(uint64_t) ||
        size + sizeof(*allocation) + sizeof(uint64_t) >
            SIZE_MAX - (alignment - 1U)) {
        age_resident_log(resident, 3U,
                           "memory: general allocation overflow rejected");
        return NULL;
    }
    required = size + sizeof(*allocation) + sizeof(uint64_t) +
               alignment - 1U;
    if (required > SIZE_MAX - (AGE_PAGE_SIZE - 1U))
        return NULL;
    span = (required + AGE_PAGE_SIZE - 1U) &
           ~((size_t)AGE_PAGE_SIZE - 1U);
    base = age_page_pool_alloc(&resident->xox_pool, span);
    if (!base) {
        age_resident_log(resident, 3U,
                           "memory: general allocation exhausted all pools");
        return NULL;
    }
    if (!age_resident_align_up((uintptr_t)base + sizeof(*allocation),
                                 alignment, &payload)) {
        (void)age_page_pool_free(&resident->xox_pool, base, span);
        return NULL;
    }
    allocation = (struct age_resident_pool_allocation *)payload - 1;
    allocation->magic = AGE_RESIDENT_POOL_ALLOCATION_MAGIC;
    allocation->state = 1U;
    allocation->base = base;
    allocation->span = span;
    allocation->requested_size = size;
    allocation->canary = age_resident_pool_canary(allocation,
                                                     (void *)payload);
    age_resident_copy((void *)(payload + size), &allocation->canary,
                        sizeof(allocation->canary));
    borrowed = __atomic_add_fetch(&resident->core_pool_borrowed, span,
                                  __ATOMIC_RELAXED);
    age_resident_update_peak(&resident->core_pool_borrowed_peak, borrowed);
    if (borrowed == span)
        age_resident_log(resident, 1U,
                           "memory: general allocator borrowing XOX pool");
    return (void *)payload;
}

void age_resident_memory_free(struct age_resident *resident,
                                void *address,
                                size_t size)
{
    age_status_t status;

    if (!resident || !address)
        return;
    if (age_page_pool_owns(&resident->xox_pool, address)) {
        struct age_resident_pool_allocation *allocation;
        uintptr_t payload = (uintptr_t)address;
        uint64_t tail_canary;
        uint64_t expected_canary;
        size_t allocation_span;

        if (payload < resident->xox_pool.base + sizeof(*allocation) ||
            !age_resident_pool_range(&resident->xox_pool,
                                       payload - sizeof(*allocation),
                                       sizeof(*allocation)))
            goto invalid_pool_free;
        allocation = (struct age_resident_pool_allocation *)address - 1;
        if (allocation->magic != AGE_RESIDENT_POOL_ALLOCATION_MAGIC ||
            allocation->state != 1U || !allocation->base ||
            ((uintptr_t)allocation->base & (AGE_PAGE_SIZE - 1U)) ||
            !allocation->span ||
            (allocation->span & (AGE_PAGE_SIZE - 1U)) ||
            !age_resident_pool_range(&resident->xox_pool,
                                       (uintptr_t)allocation->base,
                                       allocation->span) ||
            payload < (uintptr_t)allocation->base + sizeof(*allocation) ||
            allocation->requested_size > allocation->span ||
            payload > UINTPTR_MAX - allocation->requested_size ||
            payload + allocation->requested_size >
                (uintptr_t)allocation->base + allocation->span -
                    sizeof(uint64_t) ||
            (size && size != allocation->requested_size))
            goto invalid_pool_free;
        expected_canary = age_resident_pool_canary(allocation, address);
        age_resident_copy(&tail_canary,
                            (const void *)(payload +
                                           allocation->requested_size),
                            sizeof(tail_canary));
        if (allocation->canary != expected_canary ||
            tail_canary != expected_canary) {
            __atomic_fetch_add(&resident->xox_pool.corruption_events, 1U,
                               __ATOMIC_RELAXED);
            age_resident_log(resident, 4U,
                               "memory: pool allocation canary corrupted");
            return;
        }
        allocation_span = allocation->span;
        status = age_page_pool_free(&resident->xox_pool, allocation->base,
                                      allocation_span);
        if (status == AGE_OK) {
            if (!age_resident_subtract(&resident->core_pool_borrowed,
                                         allocation_span)) {
                __atomic_fetch_add(&resident->xox_pool.corruption_events, 1U,
                                   __ATOMIC_RELAXED);
                age_resident_log(
                    resident, 4U,
                    "memory: pool borrow accounting underflow");
            }
        } else {
            age_resident_log(resident, 4U,
                               "memory: borrowed pool release failed");
        }
        return;

invalid_pool_free:
        __atomic_fetch_add(&resident->xox_pool.invalid_frees, 1U,
                           __ATOMIC_RELAXED);
        age_resident_log(resident, 4U,
                           "memory: invalid borrowed pool release");
        return;
    }
    status = age_arena_free(&resident->arena, address);
    if (status != AGE_OK)
        age_resident_log(resident, 4U,
                           "memory: arena release validation failed");
}

static bool age_resident_module_lock(struct age_resident *resident)
{
    if (!age_bounded_lock_acquire(&resident->module_memory_lock,
                                    AGE_LOCK_SPIN_LIMIT)) {
        __atomic_fetch_add(&resident->module_lock_timeouts, 1U,
                           __ATOMIC_RELAXED);
        age_resident_log(resident, 4U,
                           "lock: module allocator acquisition timed out");
        return false;
    }
    return true;
}

static void age_resident_module_unlock(struct age_resident *resident)
{
    age_bounded_lock_release(&resident->module_memory_lock);
}

static uint64_t age_resident_module_canary(
    age_module_id_t module_id,
    const void *base,
    const void *address,
    size_t size)
{
    return AGE_MODULE_ALLOCATION_CANARY ^ module_id ^
           (uint64_t)(uintptr_t)base ^ (uint64_t)(uintptr_t)address ^
           (uint64_t)size;
}

static struct age_module_allocation *age_resident_module_record(
    struct age_resident *resident,
    const void *address,
    struct age_module_allocation **free_out,
    uint64_t module_id,
    uint64_t *owner_bytes_out)
{
    struct age_module_allocation *found = NULL;
    struct age_module_allocation *free_record = NULL;
    uint64_t owner_bytes = 0;
    uint32_t index;

    for (index = 0; index < resident->module_allocation_capacity; ++index) {
        struct age_module_allocation *record =
            &resident->module_allocations[index];

        if (!record->in_use) {
            if (!free_record)
                free_record = record;
            continue;
        }
        if (record->module_id == module_id) {
            if (owner_bytes <= UINT64_MAX - record->allocation_size)
                owner_bytes += record->allocation_size;
            else
                owner_bytes = UINT64_MAX;
        }
        if (address && record->address == address)
            found = record;
    }
    if (free_out)
        *free_out = free_record;
    if (owner_bytes_out)
        *owner_bytes_out = owner_bytes;
    return found;
}

age_status_t age_resident_module_alloc(struct age_resident *resident,
                                           age_module_id_t module_id,
                                           size_t size,
                                           size_t alignment,
                                           void **address_out)
{
    struct age_module_allocation *record;
    void *base;
    uintptr_t payload;
    size_t allocation_size;
    uint64_t owner_bytes;
    uint64_t canary;

    if (!resident || !module_id || !size || !address_out ||
        !age_resident_power_of_two(alignment) ||
        alignment > AGE_MODULE_MAX_ALIGNMENT)
        return AGE_EINVAL;
    *address_out = NULL;
    if (alignment < 16U)
        alignment = 16U;
    if (size > SIZE_MAX - sizeof(uint64_t) ||
        size + sizeof(uint64_t) > SIZE_MAX - (alignment - 1U))
        return AGE_EINVAL;
    allocation_size = size + sizeof(uint64_t) + alignment - 1U;
    if (!age_resident_module_lock(resident))
        return AGE_ETIMEOUT;
    (void)age_resident_module_record(resident, NULL, &record, module_id,
                                       &owner_bytes);
    if (!record) {
        __atomic_fetch_add(&resident->module_allocation_failures, 1U,
                           __ATOMIC_RELAXED);
        age_resident_module_unlock(resident);
        return AGE_ENOSPC;
    }
    if (owner_bytes > AGE_MODULE_MEMORY_LIMIT ||
        allocation_size > AGE_MODULE_MEMORY_LIMIT - owner_bytes) {
        __atomic_fetch_add(&resident->module_allocation_failures, 1U,
                           __ATOMIC_RELAXED);
        age_resident_module_unlock(resident);
        return AGE_ENOSPC;
    }
    base = age_arena_alloc(&resident->module_arena, allocation_size, 16U);
    if (!base) {
        __atomic_fetch_add(&resident->module_allocation_failures, 1U,
                           __ATOMIC_RELAXED);
        age_resident_module_unlock(resident);
        age_resident_log(resident, 3U,
                           "memory: module heap allocation failed");
        return AGE_ENOMEM;
    }
    if (!age_resident_align_up((uintptr_t)base, alignment, &payload)) {
        (void)age_arena_free(&resident->module_arena, base);
        __atomic_fetch_add(&resident->module_allocation_failures, 1U,
                           __ATOMIC_RELAXED);
        age_resident_module_unlock(resident);
        return AGE_ECORRUPT;
    }
    canary = age_resident_module_canary(module_id, base, (void *)payload,
                                           size);
    age_resident_copy((void *)(payload + size), &canary, sizeof(canary));
    age_resident_zero(record, sizeof(*record));
    record->in_use = true;
    record->module_id = module_id;
    record->address = (void *)payload;
    record->base = base;
    record->allocation_size = allocation_size;
    record->requested_size = size;
    record->canary = canary;
    resident->module_memory_allocated += allocation_size;
    *address_out = (void *)payload;
    if (resident->module_memory_allocated == allocation_size)
        age_resident_log(resident, 1U,
                           "memory: module heap allocation active");
    age_resident_module_unlock(resident);
    return AGE_OK;
}

age_status_t age_resident_module_free(struct age_resident *resident,
                                          age_module_id_t module_id,
                                          void *address,
                                          size_t size)
{
    struct age_module_allocation *record;
    uint64_t tail_canary;
    age_status_t status;

    if (!resident || !module_id || !address)
        return AGE_EINVAL;
    if (!age_resident_module_lock(resident))
        return AGE_ETIMEOUT;
    record = age_resident_module_record(resident, address, NULL, module_id,
                                           NULL);
    if (!record || record->module_id != module_id ||
        (size && size != record->requested_size)) {
        age_status_t error = record && record->module_id != module_id
            ? AGE_EPERM
            : AGE_EINVAL;

        __atomic_fetch_add(&resident->module_invalid_frees, 1U,
                           __ATOMIC_RELAXED);
        age_resident_module_unlock(resident);
        return error;
    }
    age_resident_copy(&tail_canary,
                        (const uint8_t *)record->address +
                            record->requested_size,
                        sizeof(tail_canary));
    if (tail_canary != record->canary ||
        record->canary != age_resident_module_canary(
                              record->module_id, record->base,
                              record->address, record->requested_size)) {
        __atomic_fetch_add(&resident->module_corruption_events, 1U,
                           __ATOMIC_RELAXED);
        age_resident_module_unlock(resident);
        age_resident_log(resident, 4U,
                           "memory: module allocation canary corrupted");
        return AGE_ECORRUPT;
    }
    status = age_arena_free(&resident->module_arena, record->base);
    if (status == AGE_OK) {
        if (resident->module_memory_allocated >= record->allocation_size)
            resident->module_memory_allocated -= record->allocation_size;
        else {
            resident->module_memory_allocated = 0;
            __atomic_fetch_add(&resident->module_corruption_events, 1U,
                               __ATOMIC_RELAXED);
        }
        age_resident_zero(record, sizeof(*record));
    }
    age_resident_module_unlock(resident);
    return status;
}

age_status_t age_resident_module_release(
    struct age_resident *resident,
    age_module_id_t module_id)
{
    age_status_t first_error = AGE_OK;
    uint32_t index;

    if (!resident || !module_id)
        return AGE_EINVAL;
    if (!age_resident_module_lock(resident))
        return AGE_ETIMEOUT;
    for (index = 0; index < resident->module_allocation_capacity; ++index) {
        struct age_module_allocation *record =
            &resident->module_allocations[index];
        age_status_t status;
        uint64_t tail_canary;

        if (!record->in_use || record->module_id != module_id)
            continue;
        age_resident_copy(&tail_canary,
                            (const uint8_t *)record->address +
                                record->requested_size,
                            sizeof(tail_canary));
        if (tail_canary != record->canary ||
            record->canary != age_resident_module_canary(
                                  record->module_id, record->base,
                                  record->address,
                                  record->requested_size)) {
            __atomic_fetch_add(&resident->module_corruption_events, 1U,
                               __ATOMIC_RELAXED);
            age_resident_log(
                resident, 4U,
                "memory: corrupted module allocation reclaimed");
        }
        status = age_arena_free(&resident->module_arena, record->base);
        if (status == AGE_OK) {
            if (resident->module_memory_allocated >= record->allocation_size)
                resident->module_memory_allocated -= record->allocation_size;
            else
                resident->module_memory_allocated = 0;
            age_resident_zero(record, sizeof(*record));
        } else if (first_error == AGE_OK) {
            first_error = status;
        }
    }
    age_resident_module_unlock(resident);
    if (first_error != AGE_OK)
        age_resident_log(resident, 4U,
                           "memory: module unload cleanup incomplete");
    return first_error;
}

static void *age_resident_alloc(void *context,
                                  size_t size,
                                  size_t alignment)
{
    return age_resident_memory_alloc(context, size, alignment);
}

static void age_resident_free(void *context,
                                void *address,
                                size_t size)
{
    age_resident_memory_free(context, address, size);
}

static age_status_t age_resident_invoke_module(
    void *context,
    age_module_id_t module_id,
    uintptr_t function,
    const uint64_t *arguments,
    uint32_t argument_count)
{
    return age_resident_guarded_invoke(context, module_id, function,
                                         arguments, argument_count);
}

static uint32_t age_resident_execution_slot(void *context)
{
    (void)context;
    return 0;
}

static void age_resident_relax(void *context)
{
    (void)context;
#if defined(__aarch64__)
    __asm__ volatile("yield");
#endif
}

static age_status_t age_resident_persist_read(void *context,
                                                  uint32_t record,
                                                  void *buffer,
                                                  size_t size)
{
    struct age_resident *resident = context;

    return age_persist_read(&resident->persist, record, buffer, size);
}

static age_status_t age_resident_persist_write(void *context,
                                                   uint32_t record,
                                                   const void *buffer,
                                                   size_t size)
{
    struct age_resident *resident = context;
    age_status_t status;

    status = age_persist_write(&resident->persist, record, buffer, size);
    if (status == AGE_OK &&
        age_clean_data_range(AGE_PERSIST_ADDR,
                               AGE_PERSIST_SIZE) != 0)
        return AGE_ECORRUPT;
    return status;
}

static void age_resident_reboot(void *context, uint32_t reason)
{
    struct age_resident *resident = context;

    (void)reason;
    (void)age_psci_call(resident->psci_conduit, AGE_PSCI_SYSTEM_RESET,
                          0, 0, 0);
    for (;;)
        age_resident_relax(NULL);
}

static void age_resident_log(void *context,
                               uint32_t level,
                               const char *message)
{
    struct age_resident *resident = context;
    struct age_ipc_log_record *record;
    uint64_t sequence;
    size_t length = 0;

    if (!resident || !message)
        return;
    sequence = resident->log_next_sequence++;
    record = &resident->log_records[
        (sequence - 1U) % AGE_IPC_LOG_CAPACITY];
    age_resident_zero(record, sizeof(*record));
    while (length < AGE_IPC_LOG_MESSAGE_SIZE - 1U && message[length])
        ++length;
    record->timestamp_ns = age_resident_time_ns(resident);
    record->level = level;
    record->message_size = (uint32_t)length;
    age_resident_copy(record->message, message, length);
    __atomic_store_n(&record->sequence, sequence, __ATOMIC_RELEASE);
}

void age_resident_log_message(struct age_resident *resident,
                                uint32_t level,
                                const char *message)
{
    age_resident_log(resident, level, message);
}

static void age_resident_memory_health(struct age_resident *resident)
{
    uint64_t allocation_failures;
    uint64_t invalid_frees;
    uint64_t corruption_events;
    uint64_t lock_timeouts;

    allocation_failures = __atomic_load_n(
        &resident->arena.allocation_failures, __ATOMIC_RELAXED) +
        __atomic_load_n(&resident->xox_pool.allocation_failures,
                        __ATOMIC_RELAXED) +
        __atomic_load_n(&resident->module_arena.allocation_failures,
                        __ATOMIC_RELAXED) +
        __atomic_load_n(&resident->module_allocation_failures,
                        __ATOMIC_RELAXED);
    invalid_frees = __atomic_load_n(&resident->arena.invalid_frees,
                                    __ATOMIC_RELAXED) +
                    __atomic_load_n(&resident->xox_pool.invalid_frees,
                                    __ATOMIC_RELAXED) +
                    __atomic_load_n(&resident->module_arena.invalid_frees,
                                    __ATOMIC_RELAXED) +
                    __atomic_load_n(&resident->module_invalid_frees,
                                    __ATOMIC_RELAXED);
    corruption_events = __atomic_load_n(&resident->arena.corruption_events,
                                        __ATOMIC_RELAXED) +
                        __atomic_load_n(
                            &resident->xox_pool.corruption_events,
                            __ATOMIC_RELAXED) +
                        __atomic_load_n(
                            &resident->module_arena.corruption_events,
                            __ATOMIC_RELAXED) +
                        __atomic_load_n(
                            &resident->module_corruption_events,
                            __ATOMIC_RELAXED) +
                        __atomic_load_n(&resident->persist.corruption_events,
                                        __ATOMIC_RELAXED);
    lock_timeouts = __atomic_load_n(&resident->arena.lock_timeouts,
                                    __ATOMIC_RELAXED) +
                    __atomic_load_n(&resident->xox_pool.lock_timeouts,
                                    __ATOMIC_RELAXED) +
                    __atomic_load_n(&resident->module_arena.lock_timeouts,
                                    __ATOMIC_RELAXED) +
                    __atomic_load_n(&resident->module_lock_timeouts,
                                    __ATOMIC_RELAXED) +
                    __atomic_load_n(&resident->persist.lock_timeouts,
                                    __ATOMIC_RELAXED) +
                    age_core_lock_timeout_count(resident->core);
    if (allocation_failures != resident->observed_allocation_failures) {
        resident->observed_allocation_failures = allocation_failures;
        age_resident_log(resident, 2U,
                           "memory: allocator failure counter changed");
    }
    if (invalid_frees != resident->observed_invalid_frees) {
        resident->observed_invalid_frees = invalid_frees;
        age_resident_log(resident, 4U,
                           "memory: invalid free counter changed");
    }
    if (corruption_events != resident->observed_corruption_events) {
        resident->observed_corruption_events = corruption_events;
        age_resident_log(resident, 4U,
                           "memory: corruption counter changed");
    }
    if (lock_timeouts != resident->observed_lock_timeouts) {
        resident->observed_lock_timeouts = lock_timeouts;
        age_resident_log(resident, 4U,
                           "lock: bounded acquisition timed out");
    }
}

static void age_resident_async_notify(void *context)
{
    (void)context;
}

static age_status_t age_resident_agent_resolve_host(
    void *context,
    const struct age_agent_command *command,
    struct age_agent_response *response)
{
    return age_resident_agent_resolve(
        (struct age_resident *)context, command, response);
}

static age_status_t age_resident_phys_read_host(void *context,
                                                    uint64_t physical,
                                                    void *buffer,
                                                    size_t size)
{
    struct age_resident *resident = context;

    if (resident && resident->trace_initialized)
        return age_trace_phys_read(&resident->trace, NULL, physical, buffer,
                                     size);
    return age_resident_phys_read(context, physical, buffer, size);
}

static age_status_t age_resident_phys_write_host(void *context,
                                                     uint64_t physical,
                                                     const void *buffer,
                                                     size_t size)
{
    struct age_resident *resident = context;

    if (resident && resident->trace_initialized)
        return age_trace_phys_write(&resident->trace, NULL, physical, buffer,
                                      size);
    return age_resident_phys_write(context, physical, buffer, size);
}

static age_status_t age_resident_translate_host(
    void *context,
    const struct age_arm64_pt_config *config,
    uint64_t root_physical,
    uint64_t virtual_address,
    struct age_arm64_translation *translation)
{
    struct age_resident *resident = context;

    if (!config || !translation)
        return AGE_EINVAL;
    if (resident && resident->trace_initialized)
        return age_trace_translate(&resident->trace, NULL, root_physical,
                                     virtual_address, translation);
    return age_arm64_pt_translate(config, age_resident_phys_read, context,
                                    root_physical, virtual_address,
                                    translation);
}

static age_status_t age_resident_kernel_profile_install_host(
    void *context,
    const struct age_kernel_profile *profile)
{
    return age_resident_kernel_profile_install(
        (struct age_resident *)context, profile);
}

static age_status_t age_resident_process_root_host(
    void *context,
    uint32_t pid,
    uint64_t process_start_time,
    uint64_t *root_physical_out)
{
    return age_resident_process_root(
        (struct age_resident *)context, pid, process_start_time,
        root_physical_out);
}

static age_status_t age_resident_register_linux(
    struct age_resident *resident)
{
    static const uint8_t uuid[16] = {
        0x5e, 0x90, 0x5f, 0xa4, 0x98, 0xe9, 0x4d, 0x76,
        0x93, 0xe4, 0x0c, 0x17, 0x8f, 0x93, 0x74, 0x11,
    };
    struct age_module_descriptor descriptor;

    age_resident_zero(&descriptor, sizeof(descriptor));
    descriptor.abi_version = AGE_ABI_VERSION;
    descriptor.struct_size = sizeof(descriptor);
    age_resident_copy(descriptor.identity.uuid.bytes, uuid, sizeof(uuid));
    age_resident_copy(descriptor.name, "age.linux.gateway", 20);
    descriptor.capabilities = AGE_CAP_PUBLISH_SERVICE |
                              AGE_CAP_LINUX_TASK |
                              AGE_CAP_LINUX_FS |
                              AGE_CAP_LINUX_NET |
                              AGE_CAP_LINUX_HOOK;
    return age_module_register(resident->core, &descriptor,
                                 &resident->linux_provider_module);
}

/* Control-plane buffer served by the current dispatch: control_data for the
 * legacy mailbox, the ring slot payload while a control-ring request runs. */
static uint8_t *age_resident_control_buffer;

static age_status_t age_resident_control_info(
    struct age_resident *resident,
    uint32_t capacity,
    uint32_t *response_size)
{
    struct age_ipc_info info;
    struct age_arena_stats arena_stats;
    struct age_arena_stats module_stats;
    struct age_page_pool_stats pool_stats;
    uint64_t module_failures;
    uint64_t module_invalid_frees;
    uint64_t module_corruption;
    uint64_t module_lock_timeouts;
    age_status_t status;

    if (capacity < sizeof(info))
        return AGE_ENOSPC;
    status = age_arena_get_stats(&resident->arena, &arena_stats);
    if (status != AGE_OK)
        return status;
    status = age_page_pool_get_stats(&resident->xox_pool, &pool_stats);
    if (status != AGE_OK)
        return status;
    if (!age_resident_module_lock(resident))
        return AGE_ETIMEOUT;
    status = age_arena_get_stats(&resident->module_arena, &module_stats);
    module_failures = __atomic_load_n(
        &resident->module_allocation_failures, __ATOMIC_RELAXED);
    module_invalid_frees = __atomic_load_n(
        &resident->module_invalid_frees, __ATOMIC_RELAXED);
    module_corruption = __atomic_load_n(
        &resident->module_corruption_events, __ATOMIC_RELAXED);
    module_lock_timeouts = __atomic_load_n(
        &resident->module_lock_timeouts, __ATOMIC_RELAXED);
    age_resident_module_unlock(resident);
    if (status != AGE_OK)
        return status;
    age_resident_zero(&info, sizeof(info));
    info.abi_version = AGE_ABI_VERSION;
    info.runtime_state = resident->ipc->runtime_state;
    info.boot_generation = resident->ipc->boot_generation;
    info.resident_mpidr = resident->resident_mpidr;
    info.linux_provider_module = resident->linux_provider_module;
    info.managed_memory = age_resident_add_u64(
        age_resident_add_u64(arena_stats.size, pool_stats.size),
        module_stats.size);
    info.total_available = age_resident_add_u64(
        age_resident_add_u64(arena_stats.available,
                               pool_stats.available),
        module_stats.available);
    info.arena_size = arena_stats.size;
    info.arena_available = arena_stats.available;
    info.xox_pool_size = pool_stats.size;
    info.xox_pool_available = pool_stats.available;
    info.module_heap_size = module_stats.size;
    info.module_heap_available = module_stats.available;
    info.module_heap_allocated = module_stats.allocated;
    info.module_heap_peak = module_stats.peak_allocated;
    info.module_memory_limit = AGE_MODULE_MEMORY_LIMIT;
    info.core_pool_borrowed = __atomic_load_n(
        &resident->core_pool_borrowed, __ATOMIC_RELAXED);
    info.core_pool_borrowed_peak = __atomic_load_n(
        &resident->core_pool_borrowed_peak, __ATOMIC_RELAXED);
    info.xox_arena_borrowed = __atomic_load_n(
        &resident->xox_arena_borrowed, __ATOMIC_RELAXED);
    info.xox_arena_borrowed_peak = __atomic_load_n(
        &resident->xox_arena_borrowed_peak, __ATOMIC_RELAXED);
    info.allocation_failures = age_resident_add_u64(
        age_resident_add_u64(
            age_resident_add_u64(arena_stats.allocation_failures,
                                   pool_stats.allocation_failures),
            module_stats.allocation_failures),
        module_failures);
    info.invalid_free_events = age_resident_add_u64(
        age_resident_add_u64(
            age_resident_add_u64(arena_stats.invalid_frees,
                                   pool_stats.invalid_frees),
            module_stats.invalid_frees),
        module_invalid_frees);
    info.memory_corruption_events = age_resident_add_u64(
        age_resident_add_u64(
            age_resident_add_u64(
                age_resident_add_u64(arena_stats.corruption_events,
                                       pool_stats.corruption_events),
                module_stats.corruption_events),
            module_corruption),
        __atomic_load_n(&resident->persist.corruption_events,
                        __ATOMIC_RELAXED));
    info.lock_timeout_events = age_resident_add_u64(
        age_resident_add_u64(
            age_resident_add_u64(
                age_resident_add_u64(
                    age_resident_add_u64(arena_stats.lock_timeouts,
                                           pool_stats.lock_timeouts),
                    module_stats.lock_timeouts),
                module_lock_timeouts),
            __atomic_load_n(&resident->persist.lock_timeouts,
                            __ATOMIC_RELAXED)),
        age_core_lock_timeout_count(resident->core));
    info.module_exception_events = __atomic_load_n(
        &resident->module_exception_events, __ATOMIC_RELAXED);
    info.module_timeout_events = __atomic_load_n(
        &resident->module_timeout_events, __ATOMIC_RELAXED);
    info.module_stack_corruption_events = __atomic_load_n(
        &resident->module_stack_corruption_events, __ATOMIC_RELAXED);
    info.module_update_events = __atomic_load_n(
        &resident->module_update_events, __ATOMIC_RELAXED);
    info.module_update_failure_events = __atomic_load_n(
        &resident->module_update_failure_events, __ATOMIC_RELAXED);
    info.timer_deferred_events = __atomic_load_n(
        &resident->interrupts.deferred_timer_interrupts,
        __ATOMIC_RELAXED);
    info.unexpected_interrupt_events = __atomic_load_n(
        &resident->interrupts.unexpected_interrupts, __ATOMIC_RELAXED);
    info.spurious_interrupt_events = __atomic_load_n(
        &resident->interrupts.spurious_interrupts, __ATOMIC_RELAXED);
    info.last_module_fault = resident->last_module_fault;
    info.loaded_xox_modules = age_xox_loader_module_count(resident->loader);
    info.feature_flags = AGE_IPC_FEATURE_MEMORY_BORROWING |
                         AGE_IPC_FEATURE_MEMORY_GUARDS |
                         AGE_IPC_FEATURE_BOUNDED_LOCKS |
                         AGE_IPC_FEATURE_RESIDENT_LOG |
                         AGE_IPC_FEATURE_MODULE_HEAP |
                         AGE_IPC_FEATURE_GUARDED_EXECUTION |
                         AGE_IPC_FEATURE_PREEMPTIVE_WATCHDOG |
                         AGE_IPC_FEATURE_ATOMIC_XOX_UPDATE;
    age_resident_copy((void *)age_resident_control_buffer, &info,
                        sizeof(info));
    *response_size = sizeof(info);
    return AGE_OK;
}

static age_status_t age_resident_control_call(
    struct age_resident *resident,
    uint32_t request_size,
    uint32_t response_capacity,
    uint32_t *response_size)
{
    struct age_ipc_service_call request;
    struct age_service_ref service;
    void *request_copy = NULL;
    size_t output_size = response_capacity;
    age_status_t status;

    if (request_size < sizeof(request))
        return AGE_EINVAL;
    age_resident_copy(&request, (const void *)age_resident_control_buffer,
                        sizeof(request));
    if (request.request_size != request_size - sizeof(request) ||
        request.response_capacity != response_capacity)
        return AGE_EINVAL;
    if (request.request_size) {
        request_copy = age_resident_memory_alloc(
            resident, request.request_size, 16);
        if (!request_copy)
            return AGE_ENOMEM;
        age_resident_copy(
            request_copy,
            (const uint8_t *)age_resident_control_buffer + sizeof(request),
            request.request_size);
    }
    status = age_service_acquire(resident->core,
                                   resident->linux_provider_module,
                                   &request.service_uuid,
                                   request.minimum_version, &service);
    if (status == AGE_OK) {
        status = age_service_call(
            resident->core, &service, request.method_id, request_copy,
            request.request_size, (void *)age_resident_control_buffer,
            &output_size);
    } else {
        output_size = 0;
    }
    age_resident_memory_free(resident, request_copy,
                               request.request_size);
    if (output_size > response_capacity)
        return AGE_ENOSPC;
    *response_size = (uint32_t)output_size;
    return status;
}

static age_status_t age_resident_control_service_register(
    struct age_resident *resident,
    uint32_t request_size)
{
    struct age_ipc_async_service request;
    struct age_method_descriptor methods[AGE_IPC_MAX_METHODS];
    uint32_t index;

    if (request_size < offsetof(struct age_ipc_async_service, method_ids))
        return AGE_EINVAL;
    age_resident_zero(&request, sizeof(request));
    age_resident_copy(&request, (const void *)age_resident_control_buffer,
                        request_size < sizeof(request) ? request_size
                                                      : sizeof(request));
    if (!request.method_count ||
        request.method_count > AGE_IPC_MAX_METHODS ||
        request_size != offsetof(struct age_ipc_async_service, method_ids) +
                            request.method_count * sizeof(uint32_t) ||
        !(request.descriptor.flags & AGE_SERVICE_ASYNC))
        return AGE_EINVAL;
    age_resident_zero(methods, sizeof(methods));
    for (index = 0; index < request.method_count; ++index)
        methods[index].method_id = request.method_ids[index];
    return age_service_publish(resident->core,
                                 resident->linux_provider_module,
                                 &request.descriptor, methods,
                                 request.method_count);
}

static age_status_t age_resident_control_service_unregister(
    struct age_resident *resident,
    uint32_t request_size)
{
    struct age_service_descriptor descriptor;

    if (request_size != sizeof(descriptor))
        return AGE_EINVAL;
    age_resident_copy(&descriptor,
                        (const void *)age_resident_control_buffer,
                        sizeof(descriptor));
    return age_service_unpublish(
        resident->core, resident->linux_provider_module, &descriptor.uuid,
        age_version_major(descriptor.interface_version));
}

static age_status_t age_resident_control_log_read(
    struct age_resident *resident,
    uint32_t request_size,
    uint32_t response_capacity,
    uint32_t *response_size)
{
    struct age_ipc_log_read_request request;
    struct age_ipc_log_read_response response;
    uint64_t next = resident->log_next_sequence;
    uint64_t earliest = next > AGE_IPC_LOG_CAPACITY
        ? next - AGE_IPC_LOG_CAPACITY
        : 1U;
    uint64_t cursor;
    uint32_t capacity;
    uint32_t count = 0;
    uint8_t *output = (uint8_t *)age_resident_control_buffer;

    if (request_size != sizeof(request) ||
        response_capacity < sizeof(response))
        return AGE_EINVAL;
    age_resident_copy(&request, (const void *)age_resident_control_buffer,
                        sizeof(request));
    capacity = (response_capacity - sizeof(response)) /
               sizeof(struct age_ipc_log_record);
    if (request.max_records < capacity)
        capacity = request.max_records;
    cursor = request.cursor ? request.cursor : earliest;
    age_resident_zero(&response, sizeof(response));
    if (cursor < earliest) {
        response.dropped_records = earliest - cursor;
        cursor = earliest;
    }
    if (cursor > next)
        cursor = next;
    while (cursor < next && count < capacity) {
        const struct age_ipc_log_record *record =
            &resident->log_records[(cursor - 1U) % AGE_IPC_LOG_CAPACITY];

        if (__atomic_load_n(&record->sequence, __ATOMIC_ACQUIRE) != cursor)
            break;
        age_resident_copy(output + sizeof(response) +
                                (size_t)count * sizeof(*record),
                            record, sizeof(*record));
        ++cursor;
        ++count;
    }
    response.next_cursor = cursor;
    response.record_count = count;
    age_resident_copy(output, &response, sizeof(response));
    *response_size = sizeof(response) +
                     count * sizeof(struct age_ipc_log_record);
    return AGE_OK;
}

static age_status_t age_resident_control_xox_list(
    struct age_resident *resident,
    uint32_t request_size,
    uint32_t response_capacity,
    uint32_t *response_size)
{
    struct age_ipc_xox_list_request request;
    struct age_ipc_xox_list_response response;
    struct age_xox_module_info *entries;
    uint32_t capacity;
    age_status_t status;

    if (request_size != sizeof(request) ||
        response_capacity < sizeof(response))
        return AGE_EINVAL;
    age_resident_copy(&request,
                        (const void *)age_resident_control_buffer,
                        sizeof(request));
    if (request.reserved)
        return AGE_EINVAL;
    capacity = (response_capacity - sizeof(response)) / sizeof(*entries);
    if (request.max_entries < capacity)
        capacity = request.max_entries;
    entries = (struct age_xox_module_info *)(
        age_resident_control_buffer + sizeof(response));
    age_resident_zero(&response, sizeof(response));
    status = age_xox_loader_list(resident->loader, entries, capacity,
                                   &response.entry_count,
                                   &response.total_entries);
    if (status != AGE_OK)
        return status;
    age_resident_copy((void *)age_resident_control_buffer, &response,
                        sizeof(response));
    *response_size = sizeof(response) +
        response.entry_count * sizeof(*entries);
    return AGE_OK;
}

static age_status_t age_resident_control_service_list(
    struct age_resident *resident,
    uint32_t request_size,
    uint32_t response_capacity,
    uint32_t *response_size)
{
    struct age_ipc_service_list_request request;
    struct age_ipc_service_list_response response;
    struct age_service_info entries[8];
    struct age_ipc_service_info *wire;
    uint32_t capacity;
    uint32_t count = 0;
    uint32_t total = 0;
    uint32_t index;
    age_status_t status;

    if (request_size != sizeof(request) ||
        response_capacity < sizeof(response))
        return AGE_EINVAL;
    age_resident_copy(&request, (const void *)age_resident_control_buffer,
                        sizeof(request));
    if (request.reserved)
        return AGE_EINVAL;
    capacity = (response_capacity - sizeof(response)) /
        (uint32_t)sizeof(struct age_ipc_service_info);
    if (capacity > 8U)
        capacity = 8U;
    if (request.max_entries < capacity)
        capacity = request.max_entries;
    status = age_service_list(resident->core, entries, capacity, &count,
                                &total);
    if (status != AGE_OK)
        return status;
    wire = (struct age_ipc_service_info *)(
        age_resident_control_buffer + sizeof(response));
    for (index = 0; index < count; ++index) {
        wire[index].uuid = entries[index].uuid;
        wire[index].interface_version = entries[index].interface_version;
        wire[index].provider_module = entries[index].provider_module;
        wire[index].method_count = entries[index].method_count;
        wire[index].flags = entries[index].flags;
        age_resident_copy(wire[index].name, entries[index].name,
                            sizeof(wire[index].name));
        age_resident_copy(wire[index].description,
                            entries[index].description,
                            sizeof(wire[index].description));
    }
    age_resident_zero(&response, sizeof(response));
    response.entry_count = count;
    response.total_entries = total;
    age_resident_copy((void *)age_resident_control_buffer, &response,
                        sizeof(response));
    *response_size = sizeof(response) +
        count * (uint32_t)sizeof(struct age_ipc_service_info);
    return AGE_OK;
}

static age_status_t age_resident_control_phys_read(
    struct age_resident *resident,
    uint32_t request_size,
    uint32_t response_capacity,
    uint32_t *response_size)
{
    struct age_ipc_phys_request request;
    age_status_t status;

    if (request_size != sizeof(request))
        return AGE_EINVAL;
    age_resident_copy(&request, (const void *)age_resident_control_buffer,
                        sizeof(request));
    if (request.reserved || !request.size ||
        request.size > AGE_IPC_PHYS_MAX || request.size > response_capacity)
        return AGE_EINVAL;
    status = age_resident_phys_read(resident, request.physical,
                                      (void *)age_resident_control_buffer,
                                      request.size);
    if (status != AGE_OK)
        return status;
    *response_size = request.size;
    return AGE_OK;
}

static age_status_t age_resident_control_phys_write(
    struct age_resident *resident,
    uint32_t request_size)
{
    struct age_ipc_phys_request request;

    if (request_size < sizeof(request))
        return AGE_EINVAL;
    age_resident_copy(&request, (const void *)age_resident_control_buffer,
                        sizeof(request));
    if (request.reserved || !request.size ||
        request.size > AGE_IPC_PHYS_MAX ||
        request_size != sizeof(request) + request.size)
        return AGE_EINVAL;
    return age_resident_phys_write(
        resident, request.physical,
        (const void *)(age_resident_control_buffer + sizeof(request)),
        request.size);
}

static age_status_t age_resident_dispatch(struct age_resident *resident,
                                          uint32_t opcode,
                                          uint32_t request_size,
                                          uint32_t response_capacity,
                                          uint32_t *response_size)
{
    age_status_t status;

    switch (opcode) {
    case AGE_IPC_PING:
        status = request_size ? AGE_EINVAL : AGE_OK;
        break;
    case AGE_IPC_GET_INFO:
        status = age_resident_control_info(resident, response_capacity,
                                           response_size);
        break;
    case AGE_IPC_XOX_LOAD:
        if (response_capacity < sizeof(age_module_id_t)) {
            status = AGE_ENOSPC;
        } else {
            age_module_id_t module_id = 0;

            status = age_xox_loader_load(
                resident->loader,
                (const void *)age_resident_control_buffer,
                request_size, &module_id);
            if (status == AGE_OK) {
                age_resident_copy((void *)age_resident_control_buffer,
                                    &module_id, sizeof(module_id));
                *response_size = sizeof(module_id);
            }
        }
        break;
    case AGE_IPC_XOX_UNLOAD:
        if (request_size != sizeof(age_module_id_t)) {
            status = AGE_EINVAL;
        } else {
            age_module_id_t module_id;

            age_resident_copy(&module_id,
                                (const void *)age_resident_control_buffer,
                                sizeof(module_id));
            status = age_xox_loader_unload(resident->loader, module_id);
        }
        break;
    case AGE_IPC_XOX_UPDATE:
        if (request_size < sizeof(struct age_ipc_xox_update)) {
            status = AGE_EINVAL;
        } else if (response_capacity < sizeof(age_module_id_t)) {
            status = AGE_ENOSPC;
        } else {
            struct age_ipc_xox_update request;
            age_module_id_t new_module_id = 0;
            size_t image_size;

            age_resident_copy(&request,
                                (const void *)age_resident_control_buffer,
                                sizeof(request));
            image_size = request_size - sizeof(request);
            if (!request.module_id || request.reserved ||
                request.image_size != image_size || !image_size) {
                status = AGE_EINVAL;
            } else {
                __atomic_fetch_add(&resident->module_update_events, 1U,
                                   __ATOMIC_RELAXED);
                status = age_xox_loader_update(
                    resident->loader, request.module_id,
                    (const void *)(age_resident_control_buffer +
                                   sizeof(request)),
                    image_size, &new_module_id);
                if (status == AGE_OK) {
                    age_resident_copy((void *)age_resident_control_buffer,
                                        &new_module_id,
                                        sizeof(new_module_id));
                    *response_size = sizeof(new_module_id);
                } else {
                    __atomic_fetch_add(
                        &resident->module_update_failure_events, 1U,
                        __ATOMIC_RELAXED);
                }
            }
        }
        break;
    case AGE_IPC_MARK_STABLE:
        status = request_size
            ? AGE_EINVAL
            : age_core_mark_stable(resident->core);
        break;
    case AGE_IPC_SERVICE_CALL:
        status = age_resident_control_call(
            resident, request_size, response_capacity, response_size);
        break;
    case AGE_IPC_ASYNC_SERVICE_REGISTER:
        status = age_resident_control_service_register(resident, request_size);
        break;
    case AGE_IPC_ASYNC_SERVICE_UNREGISTER:
        status = age_resident_control_service_unregister(resident, request_size);
        break;
    case AGE_IPC_LOG_READ:
        status = age_resident_control_log_read(
            resident, request_size, response_capacity, response_size);
        break;
    case AGE_IPC_XOX_LIST:
        status = age_resident_control_xox_list(
            resident, request_size, response_capacity, response_size);
        break;
    case AGE_IPC_SERVICE_LIST:
        status = age_resident_control_service_list(
            resident, request_size, response_capacity, response_size);
        break;
    case AGE_IPC_PHYS_READ:
        status = age_resident_control_phys_read(
            resident, request_size, response_capacity, response_size);
        break;
    case AGE_IPC_PHYS_WRITE:
        status = age_resident_control_phys_write(resident, request_size);
        break;
    default:
        status = AGE_ENOTSUP;
        break;
    }
    return status;
}

static age_status_t age_resident_direct_read(
    void *context,
    uint64_t root_physical,
    uint64_t virtual_address,
    void *buffer,
    size_t size)
{
    struct age_resident *resident = context;

    if (!resident || !resident->trace_initialized || !root_physical ||
        (!buffer && size))
        return AGE_EINVAL;
    return age_trace_read_virtual(&resident->trace, NULL, root_physical,
                                   virtual_address, buffer, size);
}

static age_status_t age_resident_direct_write(
    void *context,
    uint64_t root_physical,
    uint64_t virtual_address,
    const void *buffer,
    size_t size)
{
    struct age_resident *resident = context;

    if (!resident || !resident->trace_initialized || !root_physical ||
        (!buffer && size))
        return AGE_EINVAL;
    return age_trace_write_virtual(&resident->trace, NULL, root_physical,
                                    virtual_address, buffer, size);
}

static age_status_t age_resident_direct_dispatch(
    void *context,
    uint32_t opcode,
    const void *request,
    size_t request_size,
    void *response,
    size_t response_capacity,
    size_t *response_size)
{
    struct age_resident *resident = context;
    uint8_t *previous;
    uint32_t actual = 0;
    age_status_t status;

    if (!resident || !request || !response || !response_size ||
        request != response || request_size > AGE_IPC_CONTROL_DATA_SIZE ||
        response_capacity > AGE_IPC_CONTROL_DATA_SIZE)
        return AGE_EINVAL;
    *response_size = 0;
    previous = age_resident_control_buffer;
    age_resident_control_buffer = (uint8_t *)(uintptr_t)request;
    status = age_resident_dispatch(resident, opcode, (uint32_t)request_size,
                                    (uint32_t)response_capacity, &actual);
    if (status == AGE_OK && actual > response_capacity) {
        status = AGE_ENOSPC;
        actual = 0;
    }
    age_resident_control_buffer = previous;
    if (status == AGE_OK)
        *response_size = actual;
    return status;
}

static bool age_resident_try_resolve_profile(struct age_resident *resident)
{
    struct age_kernel_profile relocated;
    uint64_t now;
    age_status_t status;

    if (!resident || resident->kernel_profile_loaded)
        return resident && resident->kernel_profile_loaded;
    if (!age_resident_embedded_profile || !age_resident_embedded_anchors)
        return false;
    now = age_resident_time_ns(resident);
    if (now < age_resident_next_profile_resolve)
        return false;
    age_resident_next_profile_resolve =
        age_resident_add_u64(now, 1000000000ULL);
    status = age_kernel_anchors_relocate(
        age_resident_embedded_profile, age_resident_embedded_anchors,
        age_resident_phys_read, resident, &relocated);
    if (status != AGE_OK)
        return false;
    status = age_resident_kernel_profile_install(resident, &relocated);
    if (status != AGE_OK)
        return false;
    age_resident_embedded_profile = NULL;
    age_resident_embedded_anchors = NULL;
    return true;
}

static void age_resident_direct_poll(struct age_resident *resident)
{
    struct age_direct_mailbox_context context;
    uint8_t *buffer;

    if (!resident || !resident->ipc)
        return;
    if (!resident->kernel_profile_loaded ||
        !resident->trace_initialized) {
        if (!age_resident_try_resolve_profile(resident))
            return;
    }
    if (!resident->trace_initialized)
        return;
    buffer = (uint8_t *)(uintptr_t)resident->ipc->control_data;
    age_resident_zero(&context, sizeof(context));
    context.profile = &resident->kernel_profile;
    context.phys_read = age_resident_phys_read;
    context.phys_context = resident;
    context.read_virtual = age_resident_direct_read;
    context.write_virtual = age_resident_direct_write;
    context.virtual_context = resident;
    context.dispatch = age_resident_direct_dispatch;
    context.dispatch_context = resident;
    context.request_buffer = buffer;
    context.response_buffer = buffer;
    context.request_capacity = AGE_IPC_CONTROL_DATA_SIZE;
    context.response_capacity = AGE_IPC_CONTROL_DATA_SIZE;
    context.task_comm = AGE_DIRECT_TASK_COMM;
    context.mailbox_va = AGE_DIRECT_MAILBOX_VA;
    (void)age_direct_mailbox_poll(&context);
}

static void age_resident_control(struct age_resident *resident)
{
    volatile struct age_ipc_mailbox *mailbox = &resident->ipc->control;
    uint32_t response_size = 0;
    uint32_t expected = AGE_IPC_REQUEST;
    uint64_t sequence;
    age_status_t status;

    if (!age_ipc_state_compare_exchange(mailbox, &expected,
                                          AGE_IPC_PROCESSING))
        return;
    sequence = mailbox->sequence;
    if (mailbox->request_size > AGE_IPC_CONTROL_DATA_SIZE ||
        mailbox->response_capacity > AGE_IPC_CONTROL_DATA_SIZE) {
        status = AGE_EINVAL;
    } else {
        age_resident_control_buffer =
            (uint8_t *)(uintptr_t)resident->ipc->control_data;
        status = age_resident_dispatch(
            resident, mailbox->opcode, mailbox->request_size,
            mailbox->response_capacity, &response_size);
    }
    mailbox->status = status;
    mailbox->response_size = response_size;
    if (mailbox->sequence != sequence) {
        age_resident_log(resident, 4U,
                           "ipc: control sequence changed while processing");
        age_ipc_state_store(mailbox, AGE_IPC_IDLE);
        return;
    }
    expected = AGE_IPC_PROCESSING;
    if (!age_ipc_state_compare_exchange(mailbox, &expected,
                                          AGE_IPC_RESPONSE)) {
        if (expected == AGE_IPC_CANCELLED)
            age_ipc_state_store(mailbox, AGE_IPC_IDLE);
        else {
            age_resident_log(resident, 4U,
                               "ipc: invalid control mailbox transition");
            age_ipc_state_store(mailbox, AGE_IPC_IDLE);
        }
    }
}

static void age_resident_ring_poll(struct age_resident *resident)
{
    volatile struct age_ipc_ring *ring = &resident->ipc->control_ring;
    uint32_t slot_count = ring->slot_count;

    if (!slot_count)
        return;
    for (;;) {
        uint32_t index = __atomic_load_n(&ring->consumer,
                                         __ATOMIC_ACQUIRE);
        struct age_ipc_ring_slot *slot =
            (struct age_ipc_ring_slot *)&ring->slots[index % slot_count];
        uint32_t expected = AGE_IPC_RING_REQUEST;
        uint32_t request_size;
        uint32_t response_size = 0;
        age_status_t status;

        if (!__atomic_compare_exchange_n((volatile uint32_t *)&slot->state,
                                          &expected, AGE_IPC_RING_PROCESSING,
                                          false, __ATOMIC_ACQ_REL,
                                          __ATOMIC_ACQUIRE))
            return;
        request_size = slot->request_size;
        if (request_size > AGE_IPC_RING_SLOT_DATA_SIZE) {
            status = AGE_EINVAL;
        } else {
            age_resident_control_buffer =
                (uint8_t *)(uintptr_t)slot->payload;
            status = age_resident_dispatch(
                resident, slot->opcode, request_size,
                AGE_IPC_RING_SLOT_DATA_SIZE, &response_size);
        }
        slot->status = status;
        slot->response_size = response_size;
        __atomic_store_n((volatile uint32_t *)&slot->state,
                         AGE_IPC_RING_RESPONSE, __ATOMIC_RELEASE);
        __atomic_store_n(&ring->consumer, index + 1U, __ATOMIC_RELEASE);
    }
}

static void age_resident_async_complete(struct age_resident *resident)
{
    volatile struct age_ipc_mailbox *mailbox = &resident->ipc->service;
    uint32_t response_size;

    if (!resident->ipc_async_ticket ||
        age_ipc_state_load(mailbox) != AGE_IPC_RESPONSE)
        return;
    response_size = mailbox->response_size;
    if (response_size > resident->ipc_async_response_capacity ||
        response_size > AGE_IPC_SERVICE_DATA_SIZE) {
        (void)age_async_complete(resident->core,
                                   resident->ipc_async_ticket,
                                   AGE_ENOSPC, NULL, 0);
    } else {
        (void)age_async_complete(
            resident->core, resident->ipc_async_ticket, mailbox->status,
            response_size ? (const void *)resident->ipc->service_data : NULL,
            response_size);
    }
    resident->ipc_async_ticket = 0;
    resident->ipc_async_response_capacity = 0;
    age_ipc_state_store(mailbox, AGE_IPC_IDLE);
}

static void age_resident_async_submit(struct age_resident *resident)
{
    volatile struct age_ipc_mailbox *mailbox = &resident->ipc->service;
    struct age_ipc_async_claim wire;
    struct age_async_claim claim;
    age_status_t status;

    if (resident->ipc_async_ticket ||
        age_ipc_state_load(mailbox) != AGE_IPC_IDLE)
        return;
    status = age_async_claim_next(resident->core, &claim);
    if (status != AGE_OK)
        return;
    if (claim.request_size > AGE_IPC_SERVICE_DATA_SIZE - sizeof(wire) ||
        claim.response_capacity > AGE_IPC_SERVICE_DATA_SIZE) {
        (void)age_async_complete(resident->core, claim.ticket,
                                   AGE_ENOSPC, NULL, 0);
        return;
    }
    age_resident_zero(&wire, sizeof(wire));
    wire.ticket = claim.ticket;
    wire.service_uuid = claim.service_uuid;
    wire.interface_version = claim.interface_version;
    wire.method_id = claim.method_id;
    wire.consumer_module = claim.consumer_module;
    wire.provider_module = claim.provider_module;
    wire.request_size = (uint32_t)claim.request_size;
    wire.response_capacity = (uint32_t)claim.response_capacity;
    age_resident_copy((void *)resident->ipc->service_data, &wire,
                        sizeof(wire));
    if (claim.request_size) {
        age_resident_copy(
            (uint8_t *)resident->ipc->service_data + sizeof(wire),
            claim.request, claim.request_size);
    }
    resident->ipc_async_ticket = claim.ticket;
    resident->ipc_async_response_capacity = claim.response_capacity;
    ++mailbox->sequence;
    mailbox->opcode = AGE_IPC_SERVICE_CALL;
    mailbox->status = AGE_EPENDING;
    mailbox->request_size = sizeof(wire) + claim.request_size;
    mailbox->response_capacity = claim.response_capacity;
    mailbox->response_size = 0;
    age_ipc_state_store(mailbox, AGE_IPC_REQUEST);
}

static age_status_t age_resident_initialize(struct age_resident *resident,
                                                uint64_t mpidr,
                                                uint32_t psci_conduit)
{
    struct age_xox_loader_config loader_config;
    struct age_xox_executor_ops executor;
    struct age_core_config core_config;
    struct age_host_ops host;
    uintptr_t arena_start = (uintptr_t)age_runtime_end;
    size_t execution_stack_stride =
        AGE_MODULE_EXECUTION_STACK_SIZE + 2U * AGE_PAGE_SIZE;
    size_t execution_stack_size;
    uint32_t execution_index;
    age_status_t status;

    age_resident_zero(resident, sizeof(*resident));
    resident->log_next_sequence = 1U;
    resident->ipc = (volatile struct age_ipc_region *)AGE_IPC_ADDR;
    age_resident_agent_init(resident);
    resident->resident_mpidr = mpidr;
    resident->psci_conduit = psci_conduit;
    status = age_mmu_protect(age_resident_stack_start,
                               AGE_PAGE_SIZE, AGE_MMU_NONE);
    if (status != AGE_OK)
        return status;
    status = age_mmu_protect(age_resident_exception_stack_start,
                               AGE_PAGE_SIZE, AGE_MMU_NONE);
    if (status != AGE_OK)
        return status;
    if (arena_start >= AGE_RESIDENT_ARENA_LIMIT)
        return AGE_ENOSPC;
    status = age_arena_init(&resident->arena, (void *)arena_start,
                              AGE_RESIDENT_ARENA_LIMIT - arena_start);
    if (status != AGE_OK)
        return status;
    if (execution_stack_stride >
        SIZE_MAX / AGE_MODULE_EXECUTION_DEPTH)
        return AGE_EINVAL;
    execution_stack_size = execution_stack_stride *
                           AGE_MODULE_EXECUTION_DEPTH;
    resident->execution_stack_allocation = age_arena_alloc(
        &resident->arena, execution_stack_size, AGE_PAGE_SIZE);
    if (!resident->execution_stack_allocation)
        return AGE_ENOMEM;
    resident->execution_stack_allocation_size = execution_stack_size;
    age_resident_zero(resident->execution_stack_allocation,
                        execution_stack_size);
    for (execution_index = 0;
         execution_index < AGE_MODULE_EXECUTION_DEPTH;
         ++execution_index) {
        uintptr_t stack_region =
            (uintptr_t)resident->execution_stack_allocation +
            (uintptr_t)execution_index * execution_stack_stride;

        status = age_mmu_protect((void *)stack_region, AGE_PAGE_SIZE,
                                   AGE_MMU_NONE);
        if (status != AGE_OK)
            return status;
        status = age_mmu_protect(
            (void *)(stack_region + AGE_PAGE_SIZE +
                     AGE_MODULE_EXECUTION_STACK_SIZE),
            AGE_PAGE_SIZE, AGE_MMU_NONE);
        if (status != AGE_OK)
            return status;
    }
    status = age_page_pool_init(&resident->xox_pool,
                                  (void *)AGE_XOX_POOL_ADDR,
                                  AGE_XOX_POOL_SIZE);
    if (status != AGE_OK)
        return status;
    status = age_arena_init(&resident->module_arena,
                              (void *)AGE_MODULE_HEAP_ADDR,
                              AGE_MODULE_ARENA_SIZE);
    if (status != AGE_OK)
        return status;
    resident->module_allocation_capacity =
        AGE_MODULE_ALLOCATION_CAPACITY;
    resident->module_allocations = age_arena_alloc(
        &resident->arena,
        (size_t)resident->module_allocation_capacity *
            sizeof(*resident->module_allocations),
        16U);
    if (!resident->module_allocations)
        return AGE_ENOMEM;
    status = age_persist_init(&resident->persist,
                                (void *)AGE_PERSIST_ADDR,
                                AGE_PERSIST_SIZE);
    if (status != AGE_OK)
        return status;
    if (age_clean_data_range(AGE_PERSIST_ADDR,
                               AGE_PERSIST_SIZE) != 0)
        return AGE_ECORRUPT;
    status = age_platform_discover((const void *)AGE_DTB_ADDR,
                                     AGE_DTB_CAPACITY,
                                     &resident->platform);
    if (status != AGE_OK)
        return status;
    status = age_interrupt_init(&resident->interrupts,
                                  &resident->platform,
                                  resident->resident_mpidr);
    if (status != AGE_OK)
        return status;
    age_resident_zero(&host, sizeof(host));
    host.abi_version = AGE_HOST_ABI_VERSION;
    host.struct_size = sizeof(host);
    host.capabilities = AGE_HOST_CAP_PERSISTENCE |
                        AGE_HOST_CAP_REBOOT |
                        AGE_HOST_CAP_EXECUTION_SLOTS |
                        AGE_HOST_CAP_GUARDED_EXECUTION |
                        AGE_HOST_CAP_PHYSICAL_MEMORY |
                        AGE_HOST_CAP_PAGE_TABLE_WALK |
                        AGE_HOST_CAP_KERNEL_PROFILE |
                        AGE_HOST_CAP_AGE_API;
    host.context = resident;
    host.alloc = age_resident_alloc;
    host.free = age_resident_free;
    host.time_ns = age_resident_time_ns;
    host.execution_slot = age_resident_execution_slot;
    host.relax = age_resident_relax;
    host.persist_read = age_resident_persist_read;
    host.persist_write = age_resident_persist_write;
    host.verify_xox_image = 0;
    host.emergency_reboot = age_resident_reboot;
    host.log = age_resident_log;
    host.async_notify = age_resident_async_notify;
    host.invoke_module = age_resident_invoke_module;
    host.agent_resolve = age_resident_agent_resolve_host;
    host.phys_read = age_resident_phys_read_host;
    host.phys_write = age_resident_phys_write_host;
    host.translate = age_resident_translate_host;
    host.kernel_profile_install =
        age_resident_kernel_profile_install_host;
    host.process_root = age_resident_process_root_host;
    host.api_snapshot_begin = age_resident_api_snapshot_begin;
    host.api_snapshot_end = age_resident_api_snapshot_end;
    host.api_task_open = age_resident_api_task_open;
    host.api_task_read = age_resident_api_task_read;
    host.api_task_write = age_resident_api_task_write;
    host.api_memory_regions = age_resident_api_memory_regions;
    host.api_module_find = age_resident_api_module_find;
    host.api_module_iterate = age_resident_api_module_iterate;
    host.api_vaddr_to_paddr = age_resident_api_vaddr_to_paddr;
    host.api_memory_watch = age_resident_api_memory_watch;
    host.api_event_subscribe = age_resident_api_event_subscribe;
    host.api_event_poll = age_resident_api_event_poll;
    host.api_handle_close = age_resident_api_handle_close;
    host.api_release_owner = age_resident_api_release_owner;
    age_core_default_config(&core_config);
    core_config.max_execution_slots = 1;
    status = age_core_create(&host, &core_config, &resident->core);
    if (status != AGE_OK)
        return status;
    status = age_resident_register_linux(resident);
    if (status != AGE_OK)
        return status;
    age_resident_executor_init(resident, &executor);
    age_xox_loader_default_config(&loader_config);
    loader_config.max_modules = 32;
    loader_config.executor = executor;
    status = age_xox_loader_create(resident->core, &loader_config,
                                     &resident->loader);
    if (status != AGE_OK)
        return status;
    if (&age_embedded_kernel_profile && &age_embedded_kernel_anchors) {
        age_resident_embedded_profile = &age_embedded_kernel_profile;
        age_resident_embedded_anchors = &age_embedded_kernel_anchors;
        age_resident_next_profile_resolve = 0;
    } else if (&age_embedded_kernel_profile) {
        (void)age_resident_kernel_profile_install(
            resident, &age_embedded_kernel_profile);
    }
    resident->watchdog_deadline = age_resident_add_u64(
        age_resident_time_ns(resident),
        AGE_RESIDENT_WATCHDOG_PERIOD_NS);
    return AGE_OK;
}

void age_resident_run(uint64_t mpidr, uint32_t psci_conduit)
{
    struct age_resident *resident = &age_resident_state;
    age_status_t status;

    status = age_resident_initialize(resident, mpidr, psci_conduit);
    if (status != AGE_OK) {
        volatile struct age_ipc_region *ipc =
            (volatile struct age_ipc_region *)AGE_IPC_ADDR;

        __atomic_store_n(&ipc->runtime_state, AGE_IPC_RUNTIME_PANIC,
                         __ATOMIC_RELEASE);
        for (;;)
            age_resident_relax(NULL);
    }
    resident->ipc->linux_provider_module = resident->linux_provider_module;
    resident->ipc->resident_mpidr = resident->resident_mpidr;
    __atomic_store_n(&resident->ipc->runtime_state,
                     AGE_IPC_RUNTIME_READY, __ATOMIC_RELEASE);
    for (;;) {
        uint64_t now;

        age_resident_control(resident);
        age_resident_ring_poll(resident);
        age_resident_async_complete(resident);
        age_resident_async_submit(resident);
        now = age_resident_time_ns(resident);
        (void)age_thread_dispatch(resident->core, now);
        if (now >= resident->watchdog_deadline) {
            if (resident->loader)
                (void)age_xox_loader_tick(resident->loader);
            (void)age_core_watchdog_poll(resident->core);
            age_resident_memory_health(resident);
            age_resident_direct_poll(resident);
            resident->watchdog_deadline = age_resident_add_u64(
                now, AGE_RESIDENT_WATCHDOG_PERIOD_NS);
        }
        age_resident_relax(NULL);
    }
}
