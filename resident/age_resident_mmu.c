#include "age/mmu.h"
#include "age/page_pool.h"
#include "include/age_config.h"

#define AGE_MMU_ENTRIES 512U
#define AGE_MMU_L3_COUNT (AGE_STAGE_SIZE / (2ULL * 1024ULL * 1024ULL))
#define AGE_MMU_MODULE_L3_COUNT \
    (AGE_MODULE_HEAP_SIZE / (2ULL * 1024ULL * 1024ULL))
#define AGE_MMU_DEVICE_L2_COUNT 4U
#define AGE_MMU_DEVICE_L3_COUNT 80U
#define AGE_MMU_TTBR0_SPAN (1ULL << 39)
#define AGE_MMU_PHYS_L2_INDEX \
    ((uint32_t)((AGE_PHYS_WINDOW_ADDR >> 21) & 0x1ffU))

#define AGE_MMU_DESC_VALID (1ULL << 0)
#define AGE_MMU_DESC_TABLE_OR_PAGE (1ULL << 1)
#define AGE_MMU_ATTR_NORMAL_WB (0ULL << 2)
#define AGE_MMU_ATTR_DEVICE_NGNRE (1ULL << 2)
#define AGE_MMU_AP_RO (2ULL << 6)
#define AGE_MMU_SH_INNER (3ULL << 8)
#define AGE_MMU_SH_OUTER (2ULL << 8)
#define AGE_MMU_AF (1ULL << 10)
#define AGE_MMU_PXN (1ULL << 53)
#define AGE_MMU_UXN (1ULL << 54)
#define AGE_MMU_ADDRESS_MASK 0x0000fffffffff000ULL

#define AGE_SCTLR_M (1ULL << 0)
#define AGE_SCTLR_C (1ULL << 2)
#define AGE_SCTLR_I (1ULL << 12)
#define AGE_SCTLR_WXN (1ULL << 19)

_Static_assert((AGE_LOAD_ADDR & ((2ULL * 1024ULL * 1024ULL) - 1U)) == 0,
               "Arrogance carveout must be 2 MiB aligned");
_Static_assert((AGE_STAGE_SIZE & ((2ULL * 1024ULL * 1024ULL) - 1U)) == 0,
               "Arrogance carveout size must use complete L3 tables");
_Static_assert(AGE_STAGE_SIZE <= 1024ULL * 1024ULL * 1024ULL,
               "Arrogance carveout must fit one L1 entry");
_Static_assert((AGE_MODULE_HEAP_ADDR &
                ((2ULL * 1024ULL * 1024ULL) - 1U)) == 0 &&
                   (AGE_MODULE_HEAP_SIZE &
                    ((2ULL * 1024ULL * 1024ULL) - 1U)) == 0,
               "Arrogance module heap must use complete L3 tables");
_Static_assert(AGE_MODULE_HEAP_SIZE <= 1024ULL * 1024ULL * 1024ULL,
               "Arrogance module heap must fit one L1 entry");
_Static_assert((AGE_XOX_POOL_ADDR & (AGE_PAGE_SIZE - 1U)) == 0 &&
                   (AGE_XOX_POOL_SIZE & (AGE_PAGE_SIZE - 1U)) == 0,
               "Arrogance XOX pool must be page aligned");
_Static_assert((AGE_PHYS_WINDOW_ADDR & (AGE_PAGE_SIZE - 1U)) == 0 &&
                   AGE_PHYS_WINDOW_SIZE == AGE_PAGE_SIZE,
               "Arrogance physical window must be one page");
_Static_assert((AGE_PHYS_WINDOW_ADDR + AGE_PHYS_WINDOW_SIZE <=
                AGE_LOAD_ADDR) ||
                   (AGE_PHYS_WINDOW_ADDR >= AGE_LOAD_ADDR +
                    AGE_STAGE_SIZE),
               "Arrogance physical window overlaps stage");
_Static_assert((AGE_PHYS_WINDOW_ADDR + AGE_PHYS_WINDOW_SIZE <=
                AGE_MODULE_HEAP_ADDR) ||
                   (AGE_PHYS_WINDOW_ADDR >= AGE_MODULE_HEAP_END),
               "Arrogance physical window overlaps module heap");

extern uint8_t age_runtime_text_start[];
extern uint8_t age_runtime_text_end[];
extern uint8_t age_runtime_rodata_start[];
extern uint8_t age_runtime_rodata_end[];

static uint64_t age_mmu_l0[AGE_MMU_ENTRIES]
    __attribute__((aligned(4096)));
static uint64_t age_mmu_l1[AGE_MMU_ENTRIES]
    __attribute__((aligned(4096)));
static uint64_t age_mmu_l2[AGE_MMU_ENTRIES]
    __attribute__((aligned(4096)));
static uint64_t age_mmu_l3[AGE_MMU_L3_COUNT][AGE_MMU_ENTRIES]
    __attribute__((aligned(4096)));
static uint64_t age_mmu_module_l2[AGE_MMU_ENTRIES]
    __attribute__((aligned(4096)));
static uint64_t
    age_mmu_module_l3[AGE_MMU_MODULE_L3_COUNT][AGE_MMU_ENTRIES]
    __attribute__((aligned(4096)));
static uint64_t age_mmu_device_l2[AGE_MMU_DEVICE_L2_COUNT]
                                    [AGE_MMU_ENTRIES]
    __attribute__((aligned(4096)));
static uint64_t age_mmu_device_l3[AGE_MMU_DEVICE_L3_COUNT]
                                    [AGE_MMU_ENTRIES]
    __attribute__((aligned(4096)));
static uint64_t age_mmu_phys_l2[AGE_MMU_ENTRIES]
    __attribute__((aligned(4096)));
static uint64_t age_mmu_phys_l3[AGE_MMU_ENTRIES]
    __attribute__((aligned(4096)));
/* Linear pre-map: each L2 table covers 1 GiB using 2 MiB block descriptors. */
#define AGE_MMU_LINEAR_L2_COUNT \
    ((uint32_t)(AGE_LINEAR_PHYS_SIZE / (1024ULL * 1024ULL * 1024ULL)))
/* L1 has 512 entries; the linear range starts at 128 GiB and must fit in the remaining slots. */
_Static_assert(AGE_LINEAR_VA_BASE % (1024ULL * 1024ULL * 1024ULL) == 0,
               "linear base must be 1 GiB aligned");
_Static_assert(128U + AGE_MMU_LINEAR_L2_COUNT <= AGE_MMU_ENTRIES,
               "linear map exceeds L1 slots");
static uint64_t age_mmu_linear_l2[AGE_MMU_LINEAR_L2_COUNT][AGE_MMU_ENTRIES]
    __attribute__((aligned(4096)));
static bool age_mmu_linear_ready;
static bool age_mmu_device_l2_used[AGE_MMU_DEVICE_L2_COUNT];
static uint16_t age_mmu_device_l2_index[AGE_MMU_DEVICE_L2_COUNT];
static bool age_mmu_device_l3_used[AGE_MMU_DEVICE_L3_COUNT];
static uint16_t age_mmu_device_l3_l2_slot[AGE_MMU_DEVICE_L3_COUNT];
static uint16_t age_mmu_device_l3_index[AGE_MMU_DEVICE_L3_COUNT];
static bool age_mmu_enabled;
static bool age_mmu_phys_mapped;

static uint64_t age_mmu_page_descriptor_at(
    uint64_t physical,
    enum age_mmu_protection protection)
{
    if (protection == AGE_MMU_NONE)
        return 0;

    uint64_t descriptor = (physical & AGE_MMU_ADDRESS_MASK) |
                          AGE_MMU_DESC_VALID |
                          AGE_MMU_DESC_TABLE_OR_PAGE |
                          AGE_MMU_ATTR_NORMAL_WB |
                          AGE_MMU_SH_INNER |
                          AGE_MMU_AF |
                          AGE_MMU_UXN;

    if (protection != AGE_MMU_RW_NX)
        descriptor |= AGE_MMU_AP_RO;
    if (protection != AGE_MMU_RO_X)
        descriptor |= AGE_MMU_PXN;
    return descriptor;
}

static uint64_t age_mmu_page_descriptor(uint64_t address,
                                          enum age_mmu_protection protection)
{
    return age_mmu_page_descriptor_at(address, protection);
}

static uint64_t age_mmu_device_descriptor(uint64_t address)
{
    return (address & AGE_MMU_ADDRESS_MASK) |
           AGE_MMU_DESC_VALID | AGE_MMU_DESC_TABLE_OR_PAGE |
           AGE_MMU_ATTR_DEVICE_NGNRE | AGE_MMU_SH_OUTER |
           AGE_MMU_AF | AGE_MMU_PXN | AGE_MMU_UXN;
}

static int32_t age_mmu_device_l2_find(uint32_t l1_index)
{
    uint32_t slot;

    for (slot = 0; slot < AGE_MMU_DEVICE_L2_COUNT; ++slot) {
        if (age_mmu_device_l2_used[slot] &&
            age_mmu_device_l2_index[slot] == l1_index)
            return (int32_t)slot;
    }
    return -1;
}

static int32_t age_mmu_device_l3_find(uint32_t l2_slot,
                                        uint32_t l2_index)
{
    uint32_t slot;

    for (slot = 0; slot < AGE_MMU_DEVICE_L3_COUNT; ++slot) {
        if (age_mmu_device_l3_used[slot] &&
            age_mmu_device_l3_l2_slot[slot] == l2_slot &&
            age_mmu_device_l3_index[slot] == l2_index)
            return (int32_t)slot;
    }
    return -1;
}

static int32_t age_mmu_device_l2_alloc(uint32_t l1_index)
{
    uint32_t slot;

    for (slot = 0; slot < AGE_MMU_DEVICE_L2_COUNT; ++slot) {
        if (age_mmu_device_l2_used[slot])
            continue;
        age_mmu_device_l2_used[slot] = true;
        age_mmu_device_l2_index[slot] = (uint16_t)l1_index;
        age_mmu_l1[l1_index] =
            ((uintptr_t)age_mmu_device_l2[slot] &
             AGE_MMU_ADDRESS_MASK) |
            AGE_MMU_DESC_VALID | AGE_MMU_DESC_TABLE_OR_PAGE;
        return (int32_t)slot;
    }
    return -1;
}

static int32_t age_mmu_device_l3_alloc(uint32_t l2_slot,
                                         uint32_t l2_index)
{
    uint32_t slot;

    for (slot = 0; slot < AGE_MMU_DEVICE_L3_COUNT; ++slot) {
        if (age_mmu_device_l3_used[slot])
            continue;
        age_mmu_device_l3_used[slot] = true;
        age_mmu_device_l3_l2_slot[slot] = (uint16_t)l2_slot;
        age_mmu_device_l3_index[slot] = (uint16_t)l2_index;
        age_mmu_device_l2[l2_slot][l2_index] =
            ((uintptr_t)age_mmu_device_l3[slot] &
             AGE_MMU_ADDRESS_MASK) |
            AGE_MMU_DESC_VALID | AGE_MMU_DESC_TABLE_OR_PAGE;
        return (int32_t)slot;
    }
    return -1;
}

static uint64_t *age_mmu_pte(uintptr_t address)
{
    uint64_t offset;
    uint32_t table;
    uint32_t page;

    if (address >= AGE_LOAD_ADDR &&
        address < AGE_LOAD_ADDR + AGE_STAGE_SIZE) {
        offset = address - AGE_LOAD_ADDR;
        table = (uint32_t)(offset >> 21);
        page = (uint32_t)((offset >> 12) & 0x1ffU);
        if (table < AGE_MMU_L3_COUNT)
            return &age_mmu_l3[table][page];
        return NULL;
    }
    if (address >= AGE_MODULE_HEAP_ADDR &&
        address < AGE_MODULE_HEAP_END) {
        offset = address - AGE_MODULE_HEAP_ADDR;
        table = (uint32_t)(offset >> 21);
        page = (uint32_t)((offset >> 12) & 0x1ffU);
        if (table < AGE_MMU_MODULE_L3_COUNT)
            return &age_mmu_module_l3[table][page];
    }
    return NULL;
}

static uint64_t *age_mmu_phys_pte(void)
{
    return &age_mmu_phys_l3[0];
}

static void age_mmu_zero(void *address, size_t size)
{
    uint8_t *bytes = address;

    while (size--)
        *bytes++ = 0;
}

static age_status_t age_mmu_set_range(
    uintptr_t address,
    size_t size,
    enum age_mmu_protection protection)
{
    uintptr_t end;

    if (!size || (address & 0xfffU) || (size & 0xfffU) ||
        address > UINTPTR_MAX - size)
        return AGE_EINVAL;
    end = address + size;
    while (address < end) {
        uint64_t *pte = age_mmu_pte(address);

        if (!pte)
            return AGE_EINVAL;
        *pte = age_mmu_page_descriptor(address, protection);
        address += 4096U;
    }
    return AGE_OK;
}

age_status_t age_mmu_protect(void *address,
                                 size_t size,
                                 enum age_mmu_protection protection)
{
    age_status_t status;

    if (!age_mmu_enabled || protection > AGE_MMU_NONE)
        return AGE_ESTATE;
    status = age_mmu_set_range((uintptr_t)address, size, protection);
    if (status != AGE_OK)
        return status;
    __asm__ volatile("dsb ishst\n"
                     "tlbi vmalle1is\n"
                     "dsb ish\n"
                     "isb"
                     : : : "memory");
    return AGE_OK;
}

age_status_t age_mmu_map_device(uint64_t address, size_t size)
{
    uint64_t start;
    uint64_t end;
    uint64_t cursor;
    uint32_t free_l2 = 0;
    uint32_t free_l3 = 0;
    uint32_t required_l2 = 0;
    uint32_t required_l3 = 0;
    uint32_t slot;

    if (!age_mmu_enabled || !size || address > UINT64_MAX - size)
        return AGE_EINVAL;
    start = address & ~((uint64_t)AGE_PAGE_SIZE - 1U);
    end = address + size;
    if (end > UINT64_MAX - (AGE_PAGE_SIZE - 1U))
        return AGE_EINVAL;
    end = (end + AGE_PAGE_SIZE - 1U) &
          ~((uint64_t)AGE_PAGE_SIZE - 1U);
    if (end <= start || end > AGE_MMU_TTBR0_SPAN ||
        end - 1U > AGE_MMU_ADDRESS_MASK)
        return AGE_EINVAL;
    for (slot = 0; slot < AGE_MMU_DEVICE_L2_COUNT; ++slot) {
        if (!age_mmu_device_l2_used[slot])
            ++free_l2;
    }
    for (slot = 0; slot < AGE_MMU_DEVICE_L3_COUNT; ++slot) {
        if (!age_mmu_device_l3_used[slot])
            ++free_l3;
    }
    for (cursor = start & ~((1ULL << 30) - 1U); cursor < end;
         cursor += 1ULL << 30) {
        uint32_t l1_index = (uint32_t)((cursor >> 30) & 0x1ffU);

        if (age_mmu_l1[l1_index] &&
            age_mmu_device_l2_find(l1_index) < 0)
            return AGE_EPERM;
        if (age_mmu_device_l2_find(l1_index) < 0)
            ++required_l2;
        if (cursor > UINT64_MAX - (1ULL << 30))
            break;
    }
    for (cursor = start & ~((1ULL << 21) - 1U); cursor < end;
         cursor += 1ULL << 21) {
        uint32_t l1_index = (uint32_t)((cursor >> 30) & 0x1ffU);
        uint32_t l2_index = (uint32_t)((cursor >> 21) & 0x1ffU);
        int32_t l2_slot = age_mmu_device_l2_find(l1_index);

        if (l2_slot < 0 || age_mmu_device_l3_find(
                               (uint32_t)l2_slot, l2_index) < 0)
            ++required_l3;
        if (cursor > UINT64_MAX - (1ULL << 21))
            break;
    }
    if (required_l2 > free_l2 || required_l3 > free_l3)
        return AGE_ENOSPC;
    for (cursor = start; cursor < end; cursor += AGE_PAGE_SIZE) {
        uint32_t l1_index = (uint32_t)((cursor >> 30) & 0x1ffU);
        uint32_t l2_index = (uint32_t)((cursor >> 21) & 0x1ffU);
        uint32_t l3_index = (uint32_t)((cursor >> 12) & 0x1ffU);
        int32_t l2_slot = age_mmu_device_l2_find(l1_index);
        int32_t l3_slot;
        uint64_t descriptor = age_mmu_device_descriptor(cursor);

        if (l2_slot < 0)
            l2_slot = age_mmu_device_l2_alloc(l1_index);
        if (l2_slot < 0)
            return AGE_ENOSPC;
        l3_slot = age_mmu_device_l3_find((uint32_t)l2_slot, l2_index);
        if (l3_slot < 0)
            l3_slot = age_mmu_device_l3_alloc((uint32_t)l2_slot,
                                                l2_index);
        if (l3_slot < 0)
            return AGE_ENOSPC;
        if (age_mmu_device_l3[l3_slot][l3_index] &&
            age_mmu_device_l3[l3_slot][l3_index] != descriptor)
            return AGE_EEXIST;
        age_mmu_device_l3[l3_slot][l3_index] = descriptor;
    }
    __asm__ volatile("dsb ishst\n"
                     "tlbi vmalle1is\n"
                     "dsb ish\n"
                     "isb"
                     : : : "memory");
    return AGE_OK;
}

/* Only invalidate the window VA: vmalle1is flushes every EL1 entry on all
 * CPUs and is too expensive per page. vae1is invalidates precisely by VA,
 * which is sufficient and much cheaper. */
static void age_mmu_invalidate_window(void)
{
    uint64_t va = (uint64_t)AGE_PHYS_WINDOW_ADDR;

    __asm__ volatile("dsb ishst\n"
                     "tlbi vae1is, %0\n"
                     "dsb ish\n"
                     "isb"
                     : : "r"(va) : "memory");
}

age_status_t age_mmu_map_ram_page(uint64_t physical, void **address_out)
{
    if (!age_mmu_enabled || !address_out ||
        (physical & (AGE_PAGE_SIZE - 1U)) ||
        physical > AGE_MMU_ADDRESS_MASK)
        return AGE_EINVAL;
    if (age_mmu_phys_mapped)
        return AGE_EBUSY;
    *age_mmu_phys_pte() = age_mmu_page_descriptor_at(
        physical, AGE_MMU_RW_NX);
    age_mmu_phys_mapped = true;
    age_mmu_invalidate_window();
    *address_out = (void *)(uintptr_t)AGE_PHYS_WINDOW_ADDR;
    return AGE_OK;
}

age_status_t age_mmu_remap_ram_page(uint64_t physical, void **address_out)
{
    if (!age_mmu_enabled || !address_out ||
        (physical & (AGE_PAGE_SIZE - 1U)) ||
        physical > AGE_MMU_ADDRESS_MASK)
        return AGE_EINVAL;
    *age_mmu_phys_pte() = age_mmu_page_descriptor_at(
        physical, AGE_MMU_RW_NX);
    age_mmu_phys_mapped = true;
    age_mmu_invalidate_window();
    *address_out = (void *)(uintptr_t)AGE_PHYS_WINDOW_ADDR;
    return AGE_OK;
}

bool age_mmu_phys_window_active(void)
{
    return age_mmu_enabled && age_mmu_phys_mapped;
}

age_status_t age_mmu_unmap_ram_page(void)
{
    if (!age_mmu_enabled || !age_mmu_phys_mapped)
        return AGE_ESTATE;
    *age_mmu_phys_pte() = 0;
    age_mmu_phys_mapped = false;
    age_mmu_invalidate_window();
    return AGE_OK;
}

/* 2 MiB block descriptor: L1/L2 entry bits[1:0]=0b01. */
static uint64_t age_mmu_block_descriptor_at(uint64_t physical)
{
    return (physical & AGE_MMU_ADDRESS_MASK) |
           AGE_MMU_DESC_VALID |
           AGE_MMU_ATTR_NORMAL_WB |
           AGE_MMU_SH_INNER |
           AGE_MMU_AF | AGE_MMU_PXN | AGE_MMU_UXN;
}

/*
 * Map [AGE_LINEAR_PHYS_BASE, +AGE_LINEAR_PHYS_SIZE) once to the VA range at
 * AGE_LINEAR_VA_BASE. Each L2 table covers 1 GiB using 2 MiB blocks. After
 * this, physical access needs no PTE updates or TLB invalidations.
 */
static void age_mmu_install_linear(void)
{
    uint32_t chunk;

    for (chunk = 0; chunk < AGE_MMU_LINEAR_L2_COUNT; ++chunk) {
        uint64_t va = AGE_LINEAR_VA_BASE + (uint64_t)chunk * 0x40000000ULL;
        uint64_t physical = AGE_LINEAR_PHYS_BASE +
            (uint64_t)chunk * 0x40000000ULL;
        uint32_t l1_index = (uint32_t)((va >> 30) & 0x1ffU);
        uint32_t block;

        for (block = 0; block < AGE_MMU_ENTRIES; ++block) {
            age_mmu_linear_l2[chunk][block] = age_mmu_block_descriptor_at(
                physical + (uint64_t)block * 0x200000ULL);
        }
        age_mmu_l1[l1_index] =
            ((uintptr_t)age_mmu_linear_l2[chunk] & AGE_MMU_ADDRESS_MASK) |
            AGE_MMU_DESC_VALID | AGE_MMU_DESC_TABLE_OR_PAGE;
    }
    age_mmu_linear_ready = true;
}

bool age_mmu_linear_window(uint64_t physical, size_t size, void **address_out)
{
    if (!age_mmu_linear_ready || !address_out || physical < AGE_LINEAR_PHYS_BASE ||
        size > AGE_LINEAR_PHYS_SIZE ||
        physical > AGE_LINEAR_PHYS_BASE + AGE_LINEAR_PHYS_SIZE - size)
        return false;
    *address_out = (void *)(uintptr_t)(AGE_LINEAR_VA_BASE +
                                       (physical - AGE_LINEAR_PHYS_BASE));
    return true;
}

age_status_t age_mmu_enable(void)
{
    uint64_t address;
    uint64_t mmfr0;
    uint64_t physical_range;
    uint64_t tcr;
    uint64_t sctlr;
    uint32_t table;
    uint32_t page;
    uint32_t l1_index = (uint32_t)((AGE_LOAD_ADDR >> 30) & 0x1ffU);
    uint32_t l2_index = (uint32_t)((AGE_LOAD_ADDR >> 21) & 0x1ffU);
    uint32_t module_l1_index =
        (uint32_t)((AGE_MODULE_HEAP_ADDR >> 30) & 0x1ffU);
    uint32_t module_l2_index =
        (uint32_t)((AGE_MODULE_HEAP_ADDR >> 21) & 0x1ffU);
    uint32_t phys_l1_index =
        (uint32_t)((AGE_PHYS_WINDOW_ADDR >> 30) & 0x1ffU);
    age_status_t status;

    if (age_mmu_enabled)
        return AGE_ESTATE;
    __asm__ volatile("mrs %0, sctlr_el1" : "=r"(sctlr));
    if (sctlr & AGE_SCTLR_M)
        return AGE_ESTATE;
    if ((AGE_LOAD_ADDR & ((2ULL * 1024ULL * 1024ULL) - 1U)) ||
        (AGE_STAGE_SIZE & ((2ULL * 1024ULL * 1024ULL) - 1U)) ||
        AGE_MMU_L3_COUNT > AGE_MMU_ENTRIES - l2_index ||
        (AGE_MODULE_HEAP_ADDR &
         ((2ULL * 1024ULL * 1024ULL) - 1U)) ||
        AGE_MMU_MODULE_L3_COUNT >
            AGE_MMU_ENTRIES - module_l2_index ||
        module_l1_index == l1_index || phys_l1_index == l1_index ||
        phys_l1_index == module_l1_index)
        return AGE_EINVAL;
    age_mmu_zero(age_mmu_l0, sizeof(age_mmu_l0));
    age_mmu_zero(age_mmu_l1, sizeof(age_mmu_l1));
    age_mmu_zero(age_mmu_l2, sizeof(age_mmu_l2));
    age_mmu_zero(age_mmu_l3, sizeof(age_mmu_l3));
    age_mmu_zero(age_mmu_module_l2, sizeof(age_mmu_module_l2));
    age_mmu_zero(age_mmu_module_l3, sizeof(age_mmu_module_l3));
    age_mmu_zero(age_mmu_device_l2, sizeof(age_mmu_device_l2));
    age_mmu_zero(age_mmu_device_l3, sizeof(age_mmu_device_l3));
    age_mmu_zero(age_mmu_phys_l2, sizeof(age_mmu_phys_l2));
    age_mmu_zero(age_mmu_phys_l3, sizeof(age_mmu_phys_l3));
    age_mmu_zero(age_mmu_device_l2_used,
                   sizeof(age_mmu_device_l2_used));
    age_mmu_zero(age_mmu_device_l3_used,
                   sizeof(age_mmu_device_l3_used));
    age_mmu_phys_mapped = false;
    age_mmu_l0[0] = ((uintptr_t)age_mmu_l1 & AGE_MMU_ADDRESS_MASK) |
                      AGE_MMU_DESC_VALID | AGE_MMU_DESC_TABLE_OR_PAGE;
    age_mmu_l1[l1_index] =
        ((uintptr_t)age_mmu_l2 & AGE_MMU_ADDRESS_MASK) |
        AGE_MMU_DESC_VALID | AGE_MMU_DESC_TABLE_OR_PAGE;
    age_mmu_l1[module_l1_index] =
        ((uintptr_t)age_mmu_module_l2 & AGE_MMU_ADDRESS_MASK) |
        AGE_MMU_DESC_VALID | AGE_MMU_DESC_TABLE_OR_PAGE;
    age_mmu_l1[(AGE_PHYS_WINDOW_ADDR >> 30) & 0x1ffU] =
        ((uintptr_t)age_mmu_phys_l2 & AGE_MMU_ADDRESS_MASK) |
        AGE_MMU_DESC_VALID | AGE_MMU_DESC_TABLE_OR_PAGE;
    age_mmu_phys_l2[AGE_MMU_PHYS_L2_INDEX] =
        ((uintptr_t)age_mmu_phys_l3 & AGE_MMU_ADDRESS_MASK) |
        AGE_MMU_DESC_VALID | AGE_MMU_DESC_TABLE_OR_PAGE;
    address = AGE_LOAD_ADDR;
    for (table = 0; table < AGE_MMU_L3_COUNT; ++table) {
        age_mmu_l2[l2_index + table] =
            ((uintptr_t)age_mmu_l3[table] & AGE_MMU_ADDRESS_MASK) |
            AGE_MMU_DESC_VALID | AGE_MMU_DESC_TABLE_OR_PAGE;
        for (page = 0; page < AGE_MMU_ENTRIES; ++page) {
            age_mmu_l3[table][page] = age_mmu_page_descriptor(
                address, AGE_MMU_RW_NX);
            address += 4096U;
        }
    }
    address = AGE_MODULE_HEAP_ADDR;
    for (table = 0; table < AGE_MMU_MODULE_L3_COUNT; ++table) {
        age_mmu_module_l2[module_l2_index + table] =
            ((uintptr_t)age_mmu_module_l3[table] &
             AGE_MMU_ADDRESS_MASK) |
            AGE_MMU_DESC_VALID | AGE_MMU_DESC_TABLE_OR_PAGE;
        for (page = 0; page < AGE_MMU_ENTRIES; ++page) {
            age_mmu_module_l3[table][page] = age_mmu_page_descriptor(
                address, AGE_MMU_RW_NX);
            address += 4096U;
        }
    }
    status = age_mmu_set_range(
        (uintptr_t)age_runtime_text_start,
        (size_t)(age_runtime_text_end - age_runtime_text_start),
        AGE_MMU_RO_X);
    if (status != AGE_OK)
        return status;
    status = age_mmu_set_range(
        (uintptr_t)age_runtime_rodata_start,
        (size_t)(age_runtime_rodata_end - age_runtime_rodata_start),
        AGE_MMU_RO_NX);
    if (status != AGE_OK)
        return status;
    age_mmu_install_linear();
    __asm__ volatile("dsb sy" : : : "memory");
    __asm__ volatile("mrs %0, id_aa64mmfr0_el1" : "=r"(mmfr0));
    if (((mmfr0 >> 28) & 0xfU) == 0xfU)
        return AGE_ENOTSUP;
    physical_range = mmfr0 & 0xfU;
    if (physical_range > 5U)
        physical_range = 5U;
    tcr = 16ULL | (1ULL << 8) | (1ULL << 10) | (3ULL << 12) |
          (1ULL << 23) | (physical_range << 32);
    __asm__ volatile("msr mair_el1, %0" : : "r"(0x04ffULL) : "memory");
    __asm__ volatile("msr tcr_el1, %0" : : "r"(tcr) : "memory");
    __asm__ volatile("msr ttbr0_el1, %0"
                     : : "r"((uint64_t)(uintptr_t)age_mmu_l0) : "memory");
    __asm__ volatile("isb\n"
                     "tlbi vmalle1is\n"
                     "dsb ish\n"
                     "isb"
                     : : : "memory");
    sctlr |= AGE_SCTLR_M | AGE_SCTLR_C | AGE_SCTLR_I |
             AGE_SCTLR_WXN;
    __asm__ volatile("msr sctlr_el1, %0\nisb"
                     : : "r"(sctlr) : "memory");
    age_mmu_enabled = true;
    return AGE_OK;
}
