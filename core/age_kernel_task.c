#include "age/kernel_task.h"

#define AGE_KERNEL_TASK_WALK_LIMIT 32768U

static bool age_kernel_range_contains(uint64_t start,
                                        uint64_t size,
                                        uint64_t address,
                                        size_t length)
{
    if (!size || start > UINT64_MAX - size || address < start ||
        address - start >= size)
        return false;
    return length <= size - (address - start);
}

static bool age_kernel_add_offset(uint64_t base,
                                    uint32_t offset,
                                    uint64_t *address_out)
{
    if (!address_out || base > UINT64_MAX - offset)
        return false;
    *address_out = base + offset;
    return true;
}

age_status_t age_kernel_profile_va_to_pa(
    const struct age_kernel_profile *profile,
    uint64_t virtual_address,
    uint64_t *physical_out)
{
    uint64_t physical_size;

    if (age_kernel_profile_validate(profile) != AGE_OK ||
        !physical_out || !profile->physical_end ||
        profile->physical_end <= profile->physical_start)
        return AGE_EINVAL;
    physical_size = profile->physical_end - profile->physical_start;
    if ((profile->flags & AGE_KERNEL_PROFILE_HAS_PAGE_OFFSET) &&
        age_kernel_range_contains(profile->page_offset, physical_size,
                                    virtual_address, 1U)) {
        *physical_out = profile->physical_start +
                        (virtual_address - profile->page_offset);
        return AGE_OK;
    }
    if (profile->kimage_vaddr && profile->kimage_voffset &&
        age_kernel_range_contains(profile->kimage_vaddr, physical_size,
                                    virtual_address, 1U)) {
        if (virtual_address < profile->kimage_voffset)
            return AGE_EINVAL;
        *physical_out = virtual_address - profile->kimage_voffset;
        if (*physical_out < profile->physical_start ||
            *physical_out >= profile->physical_end)
            return AGE_EINVAL;
        return AGE_OK;
    }
    return AGE_ENOENT;
}

static age_status_t age_kernel_read_va(
    const struct age_kernel_profile *profile,
    age_phys_read_fn read,
    void *context,
    uint64_t virtual_address,
    void *buffer,
    size_t size)
{
    uint64_t physical;
    uint64_t physical_size;

    if (!profile || profile->physical_end <= profile->physical_start ||
        !read || (!buffer && size) ||
        virtual_address > UINT64_MAX - size)
        return AGE_EINVAL;
    if (!size)
        return AGE_OK;
    physical_size = profile->physical_end - profile->physical_start;
    if (!age_kernel_range_contains(profile->page_offset, physical_size,
                                     virtual_address, size) &&
        (!profile->kimage_vaddr ||
         !age_kernel_range_contains(profile->kimage_vaddr, physical_size,
                                      virtual_address, size)))
        return AGE_EINVAL;
    if (age_kernel_profile_va_to_pa(profile, virtual_address,
                                      &physical) != AGE_OK)
        return AGE_ENOENT;
    return read(context, physical, buffer, size);
}

age_status_t age_kernel_find_process(
    const struct age_kernel_profile *profile,
    age_phys_read_fn read,
    void *context,
    uint32_t pid,
    uint64_t process_start_time,
    struct age_kernel_process *process_out)
{
    uint64_t first_task;
    uint64_t current_task;
    uint64_t first_node;
    uint32_t iteration;

    if (age_kernel_profile_validate(profile) != AGE_OK || !read ||
        !pid || !process_out ||
        !(profile->flags & AGE_KERNEL_PROFILE_HAS_INIT_TASK) ||
        !(profile->flags & AGE_KERNEL_PROFILE_HAS_KERNEL_ROOT) ||
        !profile->offsets.task_tasks || !profile->offsets.task_pid ||
        !profile->offsets.task_mm || !profile->offsets.mm_pgd)
        return AGE_EINVAL;
    if (process_start_time &&
        (!profile->clock_hz || !profile->offsets.task_start_boottime))
        return AGE_EINVAL;
    first_task = profile->init_task_va;
    if (first_task > UINT64_MAX - profile->offsets.task_tasks)
        return AGE_ECORRUPT;
    first_node = first_task + profile->offsets.task_tasks;
    current_task = first_task;
    for (iteration = 0; iteration < AGE_KERNEL_TASK_WALK_LIMIT;
         ++iteration) {
        int32_t task_pid;
        int32_t task_tgid;
        uint64_t task_start_boottime = 0U;
        uint64_t mm_va;
        uint64_t next_node;
        uint64_t pgd_va;
        uint64_t pgd_pa;
        uint64_t field_va;
        age_status_t status;

        if (!age_kernel_add_offset(current_task,
                                     profile->offsets.task_pid,
                                     &field_va))
            return AGE_ECORRUPT;
        status = age_kernel_read_va(
            profile, read, context, field_va,
            &task_pid, sizeof(task_pid));
        if (status != AGE_OK)
            return status;
        if (task_pid == (int32_t)pid) {
            bool identity_match = true;

            if (profile->clock_hz && profile->offsets.task_start_boottime) {
                uint64_t quantum;

                quantum = 1000000000ULL / profile->clock_hz;

                if (!age_kernel_add_offset(
                        current_task, profile->offsets.task_start_boottime,
                        &field_va))
                    return AGE_ECORRUPT;
                status = age_kernel_read_va(
                    profile, read, context, field_va, &task_start_boottime,
                    sizeof(task_start_boottime));
                if (status != AGE_OK)
                    return status;
                if (process_start_time)
                    identity_match = task_start_boottime / quantum ==
                                     process_start_time;
            }
            if (!identity_match)
                goto next_task;
            if (!age_kernel_add_offset(current_task,
                                         profile->offsets.task_mm,
                                         &field_va))
                return AGE_ECORRUPT;
            status = age_kernel_read_va(profile, read, context, field_va,
                                          &mm_va, sizeof(mm_va));
            if (status != AGE_OK || !mm_va)
                return status == AGE_OK ? AGE_ENOENT : status;
            if (!age_kernel_add_offset(mm_va, profile->offsets.mm_pgd,
                                         &field_va))
                return AGE_ECORRUPT;
            status = age_kernel_read_va(profile, read, context, field_va,
                                          &pgd_va, sizeof(pgd_va));
            if (status != AGE_OK)
                return status;
            status = age_kernel_profile_va_to_pa(profile, pgd_va, &pgd_pa);
            if (status != AGE_OK ||
                (pgd_pa & ((1ULL << profile->page_shift) - 1U)))
                return status == AGE_OK ? AGE_ECORRUPT : status;
            process_out->pid = (uint32_t)task_pid;
            process_out->tgid = 0;
            if (profile->offsets.task_tgid) {
                if (!age_kernel_add_offset(current_task,
                                             profile->offsets.task_tgid,
                                             &field_va))
                    return AGE_ECORRUPT;
                status = age_kernel_read_va(profile, read, context, field_va,
                                              &task_tgid, sizeof(task_tgid));
                if (status != AGE_OK)
                    return status;
                process_out->tgid = (uint32_t)task_tgid;
            }
            process_out->task_va = current_task;
            process_out->mm_va = mm_va;
            process_out->pgd_pa = pgd_pa;
            process_out->start_boottime = task_start_boottime;
            return AGE_OK;
        }
next_task:
        if (current_task > UINT64_MAX - profile->offsets.task_tasks)
            return AGE_ECORRUPT;
        if (!age_kernel_add_offset(current_task,
                                     profile->offsets.task_tasks,
                                     &field_va))
            return AGE_ECORRUPT;
        status = age_kernel_read_va(profile, read, context, field_va,
                                      &next_node, sizeof(next_node));
        if (status != AGE_OK || !next_node)
            return status == AGE_OK ? AGE_ECORRUPT : status;
        if (next_node == first_node)
            break;
        if (next_node < profile->offsets.task_tasks)
            return AGE_ECORRUPT;
        current_task = next_node - profile->offsets.task_tasks;
    }
    return AGE_ENOENT;
}

static bool age_kernel_comm_matches(const uint8_t comm[16],
                                      const char *target)
{
    size_t index;

    if (!target || !target[0])
        return false;
    for (index = 0; index < 16U; ++index) {
        char expected = target[index];

        if (!expected)
            return comm[index] == 0;
        if ((char)comm[index] != expected)
            return false;
    }
    return false;
}

age_status_t age_kernel_find_process_by_comm(
    const struct age_kernel_profile *profile,
    age_phys_read_fn read,
    void *context,
    const char *comm,
    struct age_kernel_process *process_out)
{
    uint64_t first_task;
    uint64_t current_task;
    uint64_t first_node;
    uint32_t iteration;

    if (age_kernel_profile_validate(profile) != AGE_OK || !read ||
        !comm || !comm[0] || !process_out ||
        !(profile->flags & AGE_KERNEL_PROFILE_HAS_INIT_TASK) ||
        !(profile->flags & AGE_KERNEL_PROFILE_HAS_KERNEL_ROOT) ||
        !profile->offsets.task_tasks || !profile->offsets.task_pid ||
        !profile->offsets.task_mm || !profile->offsets.mm_pgd ||
        !profile->offsets.task_comm)
        return AGE_EINVAL;
    first_task = profile->init_task_va;
    if (first_task > UINT64_MAX - profile->offsets.task_tasks)
        return AGE_ECORRUPT;
    first_node = first_task + profile->offsets.task_tasks;
    current_task = first_task;
    for (iteration = 0; iteration < AGE_KERNEL_TASK_WALK_LIMIT;
         ++iteration) {
        uint8_t task_comm[16];
        uint64_t field_va;
        uint64_t next_node;
        age_status_t status;

        if (!age_kernel_add_offset(current_task,
                                     profile->offsets.task_comm,
                                     &field_va))
            return AGE_ECORRUPT;
        status = age_kernel_read_va(profile, read, context, field_va,
                                      task_comm, sizeof(task_comm));
        if (status != AGE_OK)
            return status;
        if (age_kernel_comm_matches(task_comm, comm)) {
            uint64_t mm_va;
            uint64_t pgd_va;
            uint64_t pgd_pa;
            uint64_t task_start_boottime = 0U;
            int32_t task_pid;
            int32_t task_tgid = 0;

            if (!age_kernel_add_offset(current_task,
                                         profile->offsets.task_pid,
                                         &field_va))
                return AGE_ECORRUPT;
            status = age_kernel_read_va(profile, read, context, field_va,
                                          &task_pid, sizeof(task_pid));
            if (status != AGE_OK)
                return status;
            if (!age_kernel_add_offset(current_task,
                                         profile->offsets.task_mm,
                                         &field_va))
                return AGE_ECORRUPT;
            status = age_kernel_read_va(profile, read, context, field_va,
                                          &mm_va, sizeof(mm_va));
            if (status != AGE_OK || !mm_va)
                return status == AGE_OK ? AGE_ENOENT : status;
            if (!age_kernel_add_offset(mm_va, profile->offsets.mm_pgd,
                                         &field_va))
                return AGE_ECORRUPT;
            status = age_kernel_read_va(profile, read, context, field_va,
                                          &pgd_va, sizeof(pgd_va));
            if (status != AGE_OK)
                return status;
            status = age_kernel_profile_va_to_pa(profile, pgd_va, &pgd_pa);
            if (status != AGE_OK ||
                (pgd_pa & ((1ULL << profile->page_shift) - 1U)))
                return status == AGE_OK ? AGE_ECORRUPT : status;
            if (profile->offsets.task_tgid) {
                if (!age_kernel_add_offset(current_task,
                                             profile->offsets.task_tgid,
                                             &field_va))
                    return AGE_ECORRUPT;
                status = age_kernel_read_va(profile, read, context, field_va,
                                              &task_tgid, sizeof(task_tgid));
                if (status != AGE_OK)
                    return status;
            }
            if (profile->offsets.task_start_boottime) {
                if (!age_kernel_add_offset(
                        current_task, profile->offsets.task_start_boottime,
                        &field_va))
                    return AGE_ECORRUPT;
                status = age_kernel_read_va(
                    profile, read, context, field_va,
                    &task_start_boottime, sizeof(task_start_boottime));
                if (status != AGE_OK)
                    return status;
            }
            process_out->pid = (uint32_t)task_pid;
            process_out->tgid = (uint32_t)task_tgid;
            process_out->task_va = current_task;
            process_out->mm_va = mm_va;
            process_out->pgd_pa = pgd_pa;
            process_out->start_boottime = task_start_boottime;
            return AGE_OK;
        }
        if (!age_kernel_add_offset(current_task,
                                     profile->offsets.task_tasks,
                                     &field_va))
            return AGE_ECORRUPT;
        status = age_kernel_read_va(profile, read, context, field_va,
                                      &next_node, sizeof(next_node));
        if (status != AGE_OK || !next_node)
            return status == AGE_OK ? AGE_ECORRUPT : status;
        if (next_node == first_node)
            break;
        if (next_node < profile->offsets.task_tasks)
            return AGE_ECORRUPT;
        current_task = next_node - profile->offsets.task_tasks;
    }
    return AGE_ENOENT;
}

age_status_t age_kernel_profile_probe(
    const struct age_kernel_profile *profile,
    age_phys_read_fn read,
    void *context)
{
    uint64_t first_task;
    uint64_t current_task;
    uint64_t first_node;
    uint32_t iteration;
    uint32_t seen = 0;

    if (age_kernel_profile_validate(profile) != AGE_OK || !read ||
        !(profile->flags & AGE_KERNEL_PROFILE_HAS_INIT_TASK) ||
        !(profile->flags & AGE_KERNEL_PROFILE_HAS_KERNEL_ROOT) ||
        !profile->offsets.task_tasks || !profile->offsets.task_pid ||
        !profile->offsets.task_mm || !profile->offsets.mm_pgd)
        return AGE_EINVAL;
    first_task = profile->init_task_va;
    if (first_task > UINT64_MAX - profile->offsets.task_tasks)
        return AGE_ECORRUPT;
    first_node = first_task + profile->offsets.task_tasks;
    current_task = first_task;
    for (iteration = 0; iteration < 512U; ++iteration) {
        uint64_t field_va;
        uint64_t next_node;
        uint64_t mm_va;
        int32_t pid;
        age_status_t status;

        if (!age_kernel_add_offset(current_task,
                                     profile->offsets.task_pid,
                                     &field_va))
            return AGE_ECORRUPT;
        status = age_kernel_read_va(profile, read, context, field_va,
                                      &pid, sizeof(pid));
        if (status != AGE_OK)
            return status;
        if (iteration == 0U && pid != 0)
            return AGE_ECORRUPT;
        if (!age_kernel_add_offset(current_task,
                                     profile->offsets.task_mm,
                                     &field_va))
            return AGE_ECORRUPT;
        status = age_kernel_read_va(profile, read, context, field_va,
                                      &mm_va, sizeof(mm_va));
        if (status != AGE_OK)
            return status;
        if (mm_va) {
            uint64_t pgd_va;
            uint64_t pgd_pa;

            if (!age_kernel_add_offset(mm_va, profile->offsets.mm_pgd,
                                         &field_va))
                return AGE_ECORRUPT;
            status = age_kernel_read_va(profile, read, context, field_va,
                                          &pgd_va, sizeof(pgd_va));
            if (status != AGE_OK)
                return status;
            status = age_kernel_profile_va_to_pa(profile, pgd_va, &pgd_pa);
            if (status != AGE_OK ||
                (pgd_pa & ((1ULL << profile->page_shift) - 1U)))
                return status == AGE_OK ? AGE_ECORRUPT : status;
            /* A valid user mm and aligned pgd proves the task walk and page
             * table geometry; no need to walk further on every retry. */
            return AGE_OK;
        }
        ++seen;
        if (!age_kernel_add_offset(current_task,
                                     profile->offsets.task_tasks,
                                     &field_va))
            return AGE_ECORRUPT;
        status = age_kernel_read_va(profile, read, context, field_va,
                                      &next_node, sizeof(next_node));
        if (status != AGE_OK || !next_node)
            return status == AGE_OK ? AGE_ECORRUPT : status;
        if (next_node == first_node)
            break;
        if (next_node < profile->offsets.task_tasks)
            return AGE_ECORRUPT;
        current_task = next_node - profile->offsets.task_tasks;
    }
    return seen ? AGE_OK : AGE_ENOENT;
}
