#include "age/kernel_anchors.h"

#include "age/kernel_task.h"
#include <stdio.h>
#include <string.h>

#define KERNEL_PHYS_BASE 0x40000000ULL
#define MEMORY_SIZE (2ULL * 1024ULL * 1024ULL)
#define LINK_TEXT_VA 0xFFFFFF8008000000ULL
#define PAGE_OFFSET_LINK 0xFFFF800000000000ULL
#define KASLR_SLIDE 0x600000ULL
#define MEMSTART_RUNTIME 0x3F000000ULL
#define PGD_PHYS (KERNEL_PHYS_BASE + 0x1A0000ULL)
#define MM_PHYS (KERNEL_PHYS_BASE + 0x180000ULL)
#define TASK1_OFFSET 0x1000ULL
#define TASK2_OFFSET 0x1400ULL
#define VOID_ANCHOR_OFFSET 0x8000ULL
#define MEMSTART_ANCHOR_OFFSET 0x8008ULL

struct memory {
    unsigned char bytes[MEMORY_SIZE];
};

#define CHECK(expression)                                                      \
    do {                                                                       \
        if (!(expression)) {                                                   \
            fprintf(stderr, "CHECK failed at %s:%d: %s\n", __FILE__,           \
                    __LINE__, #expression);                                    \
            return 1;                                                          \
        }                                                                      \
    } while (0)

static age_status_t read_memory(void *context, uint64_t physical,
                                  void *buffer, size_t size)
{
    struct memory *memory = context;
    uint64_t offset;

    if (physical < KERNEL_PHYS_BASE)
        return AGE_ECORRUPT;
    offset = physical - KERNEL_PHYS_BASE;
    if (offset > MEMORY_SIZE || size > MEMORY_SIZE - offset)
        return AGE_ECORRUPT;
    memcpy(buffer, &memory->bytes[offset], size);
    return AGE_OK;
}

static void write_at(struct memory *memory, uint64_t offset,
                      const void *data, size_t size)
{
    memcpy(&memory->bytes[offset], data, size);
}

static uint64_t runtime_linear_va(uint64_t physical)
{
    uint64_t page_offset = PAGE_OFFSET_LINK + KERNEL_PHYS_BASE -
                           MEMSTART_RUNTIME;

    return page_offset + physical - KERNEL_PHYS_BASE;
}

static void setup_link_profile(struct age_kernel_profile *profile)
{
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
    profile->kernel_root_pa = KERNEL_PHYS_BASE + 0x80000ULL;
    profile->init_task_va = LINK_TEXT_VA + TASK1_OFFSET;
    profile->page_offset = PAGE_OFFSET_LINK;
    profile->kimage_vaddr = LINK_TEXT_VA;
    profile->kimage_voffset = LINK_TEXT_VA - KERNEL_PHYS_BASE;
    profile->physical_start = KERNEL_PHYS_BASE;
    profile->physical_end = KERNEL_PHYS_BASE + MEMORY_SIZE;
    profile->offsets.task_tasks = 0x10U;
    profile->offsets.task_pid = 0x20U;
    profile->offsets.task_tgid = 0x24U;
    profile->offsets.task_comm = 0x30U;
    profile->offsets.task_mm = 0x40U;
    profile->offsets.mm_pgd = 0x8U;
}

static void setup_memory(struct memory *memory)
{
    uint64_t runtime_text = LINK_TEXT_VA + KASLR_SLIDE;
    uint64_t task1_va = runtime_text + TASK1_OFFSET;
    uint64_t task2_va = runtime_text + TASK2_OFFSET;
    uint64_t node1 = task1_va + 0x10U;
    uint64_t node2 = task2_va + 0x10U;
    uint64_t voffset = runtime_text - KERNEL_PHYS_BASE;
    uint64_t memstart = MEMSTART_RUNTIME;
    uint64_t mm_va = runtime_linear_va(MM_PHYS);
    uint64_t pgd_va = runtime_linear_va(PGD_PHYS);

    memset(memory, 0, sizeof(*memory));
    write_at(memory, TASK1_OFFSET + 0x10U, &node2, sizeof(node2));
    write_at(memory, TASK1_OFFSET + 0x20U, &(uint32_t){0}, 4U);
    write_at(memory, TASK1_OFFSET + 0x24U, &(uint32_t){0}, 4U);
    write_at(memory, TASK1_OFFSET + 0x30U, "swapper/0", 10U);
    write_at(memory, TASK1_OFFSET + 0x40U, &(uint64_t){0}, sizeof(uint64_t));

    write_at(memory, TASK2_OFFSET + 0x10U, &node1, sizeof(node1));
    write_at(memory, TASK2_OFFSET + 0x20U, &(uint32_t){4242}, 4U);
    write_at(memory, TASK2_OFFSET + 0x24U, &(uint32_t){4242}, 4U);
    write_at(memory, TASK2_OFFSET + 0x30U, "worker", 7U);
    write_at(memory, TASK2_OFFSET + 0x40U, &mm_va, sizeof(mm_va));
    write_at(memory, MM_PHYS - KERNEL_PHYS_BASE + 0x8U, &pgd_va,
             sizeof(pgd_va));
    write_at(memory, VOID_ANCHOR_OFFSET, &voffset, sizeof(voffset));
    write_at(memory, MEMSTART_ANCHOR_OFFSET, &memstart, sizeof(memstart));
}

static void setup_anchors(struct age_kernel_anchors *anchors)
{
    memset(anchors, 0, sizeof(*anchors));
    anchors->magic = AGE_KERNEL_ANCHORS_MAGIC;
    anchors->version = AGE_KERNEL_ANCHORS_VERSION;
    anchors->struct_size = AGE_KERNEL_ANCHORS_SIZE;
    anchors->flags = AGE_KERNEL_ANCHOR_HAS_PHYS_BASE |
                     AGE_KERNEL_ANCHOR_HAS_KIMAGE_VOFFSET |
                     AGE_KERNEL_ANCHOR_HAS_MEMSTART_ADDR;
    anchors->text_link_va = LINK_TEXT_VA;
    anchors->kernel_phys_base = KERNEL_PHYS_BASE;
    anchors->kimage_voffset_va = LINK_TEXT_VA + VOID_ANCHOR_OFFSET;
    anchors->memstart_addr_va = LINK_TEXT_VA + MEMSTART_ANCHOR_OFFSET;
}

static int test_relocation(void)
{
    struct memory memory;
    struct age_kernel_profile link_profile;
    struct age_kernel_profile runtime_profile;
    struct age_kernel_anchors anchors;
    struct age_kernel_process process;
    age_status_t status;

    setup_link_profile(&link_profile);
    setup_memory(&memory);
    setup_anchors(&anchors);
    status = age_kernel_anchors_validate(&anchors);
    CHECK(status == AGE_OK);
    status = age_kernel_anchors_relocate(
        &link_profile, &anchors, read_memory, &memory, &runtime_profile);
    CHECK(status == AGE_OK);
    CHECK(runtime_profile.init_task_va ==
          link_profile.init_task_va + KASLR_SLIDE);
    CHECK(runtime_profile.kimage_vaddr == LINK_TEXT_VA + KASLR_SLIDE);
    CHECK(runtime_profile.kimage_voffset ==
          link_profile.kimage_voffset + KASLR_SLIDE);
    CHECK(runtime_profile.page_offset ==
          PAGE_OFFSET_LINK + KERNEL_PHYS_BASE - MEMSTART_RUNTIME);
    CHECK(runtime_profile.kernel_root_pa == link_profile.kernel_root_pa);
    status = age_kernel_profile_probe(&runtime_profile, read_memory, &memory);
    CHECK(status == AGE_OK);
    status = age_kernel_find_process_by_comm(
        &runtime_profile, read_memory, &memory, "worker", &process);
    CHECK(status == AGE_OK);
    CHECK(process.pid == 4242U);
    CHECK(process.pgd_pa == PGD_PHYS);
    return 0;
}

static int test_scan_fallback(void)
{
    struct memory memory;
    struct age_kernel_profile link_profile;
    struct age_kernel_profile runtime_profile;
    struct age_kernel_anchors anchors;
    age_status_t status;

    setup_link_profile(&link_profile);
    setup_memory(&memory);
    setup_anchors(&anchors);
    anchors.kernel_phys_base = KERNEL_PHYS_BASE + 0x200000ULL;
    anchors.flags |= AGE_KERNEL_ANCHOR_SCAN_PHYS_BASE;
    anchors.kernel_phys_scan_start = KERNEL_PHYS_BASE;
    anchors.kernel_phys_scan_end = KERNEL_PHYS_BASE + 0x400000ULL;
    status = age_kernel_anchors_relocate(
        &link_profile, &anchors, read_memory, &memory, &runtime_profile);
    CHECK(status == AGE_OK);
    CHECK(runtime_profile.init_task_va ==
          link_profile.init_task_va + KASLR_SLIDE);
    return 0;
}

static int test_fail_closed(void)
{
    struct memory memory;
    struct age_kernel_profile link_profile;
    struct age_kernel_profile runtime_profile;
    struct age_kernel_anchors anchors;
    age_status_t status;

    setup_link_profile(&link_profile);
    setup_memory(&memory);
    setup_anchors(&anchors);
    write_at(&memory, TASK1_OFFSET + 0x10U, &(uint64_t){0}, 8U);
    status = age_kernel_anchors_relocate(
        &link_profile, &anchors, read_memory, &memory, &runtime_profile);
    CHECK(status != AGE_OK);
    return 0;
}

int main(void)
{
    if (test_relocation() != 0)
        return 1;
    if (test_scan_fallback() != 0)
        return 1;
    if (test_fail_closed() != 0)
        return 1;
    printf("age kernel anchors harness: OK\n");
    return 0;
}
