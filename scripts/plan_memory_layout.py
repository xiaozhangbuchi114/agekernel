#!/usr/bin/env python3
"""Scan a runtime DTB and suggest a valid AGE memory layout for a new device."""

from __future__ import annotations

import argparse
import sys
from dataclasses import dataclass
from pathlib import Path

_SCRIPT_DIR = Path(__file__).resolve().parent
if str(_SCRIPT_DIR) not in sys.path:
    sys.path.insert(0, str(_SCRIPT_DIR))

from analyze_boot_layout import (
    MemoryRegion,
    RuntimeLayout,
    parse_int,
    runtime_layout_from_dtb,
    validate_runtime_layout,
)

ALIGN_2M = 2 * 1024 * 1024
SLOT_SIZE = 1024 * 1024 * 1024
ALIGN_2M_MASK = ALIGN_2M - 1
SLOT_MASK = SLOT_SIZE - 1

DEFAULT_DTB_CAPACITY = 0x00200000
DEFAULT_IPC_SIZE = 0x00C00000
DEFAULT_PERSIST_SIZE = 0x00080000
DEFAULT_XOX_POOL_SIZE = 0x01800000
DEFAULT_MIN_KERNEL_WINDOW = 0x04000000
DEFAULT_AGE_STAGE_SIZE = 0x03E00000
DEFAULT_MODULE_HEAP_SIZE = 0x0C800000


@dataclass(frozen=True)
class MemoryPlan:
    kernel_start: int
    kernel_size: int
    max_kernel_size: int
    age_load_addr: int
    age_stage_size: int
    age_resident_limit: int
    age_inner_limit: int
    age_dtb_capacity: int
    age_ipc_size: int
    age_persist_size: int
    age_xox_pool_size: int
    module_heap_addr: int
    module_heap_size: int
    module_heap_min_addr: int
    module_heap_max_addr: int
    linear_phys_base: int
    linear_phys_size: int


def align_up(value: int, alignment: int) -> int:
    if alignment <= 0 or alignment & (alignment - 1):
        raise ValueError("alignment must be a power of two")
    return (value + alignment - 1) & ~(alignment - 1)


def _clip_regions(
    ranges: list[tuple[int, int]],
    blockers: list[MemoryRegion],
) -> list[tuple[int, int]]:
    result = list(ranges)
    for blocker in blockers:
        next_result: list[tuple[int, int]] = []
        for start, end in result:
            if blocker.end <= start or blocker.start >= end:
                next_result.append((start, end))
                continue
            if start < blocker.start:
                next_result.append((start, min(end, blocker.start)))
            if blocker.end < end:
                next_result.append((max(start, blocker.end), end))
        result = next_result
    return result


def free_ranges(
    layout: RuntimeLayout,
    blockers: list[MemoryRegion] | None = None,
) -> list[MemoryRegion]:
    protected = list(layout.reserved)
    if layout.initrd is not None:
        protected.append(layout.initrd)
    if blockers:
        protected.extend(blockers)

    ranges: list[MemoryRegion] = []
    for bank in sorted(layout.memory, key=lambda region: region.start):
        pieces = sorted(_clip_regions([(bank.start, bank.end)], protected))
        merged: list[tuple[int, int]] = []
        for start, end in pieces:
            if start >= end:
                continue
            if merged and start <= merged[-1][1]:
                merged[-1] = (merged[-1][0], max(merged[-1][1], end))
            else:
                merged.append((start, end))
        for start, end in merged:
            ranges.append(MemoryRegion("free", start, end - start))
    ranges.sort(key=lambda region: region.start)
    return ranges


def _find_age_stage(
    layout: RuntimeLayout,
    *,
    kernel_start: int,
    kernel_size: int,
    min_kernel_window: int,
    age_size: int,
) -> tuple[int, int]:
    if kernel_size <= 0 or age_size <= 0:
        raise ValueError("kernel region and AGE stage sizes must be positive")
    if age_size & ALIGN_2M_MASK:
        raise ValueError("AGE stage size must be 2 MiB aligned")
    if age_size > SLOT_SIZE:
        raise ValueError("AGE stage size must fit in one 1 GiB L1 slot")

    kernel_end = kernel_start + kernel_size
    min_window = align_up(min_kernel_window, ALIGN_2M)
    if min_window + age_size > kernel_size:
        raise ValueError("kernel window leaves no room for the AGE stage")

    for region in free_ranges(layout, [
        MemoryRegion("kernel-window", kernel_start, min_window),
    ]):
        start = align_up(max(region.start, kernel_start + min_window), ALIGN_2M)
        while start + age_size <= region.end and start + age_size <= kernel_end:
            if (start >> 30) == ((start + age_size - 1) >> 30):
                return start, start - kernel_start
            start = align_up(start + SLOT_SIZE, ALIGN_2M)
    raise ValueError(
        "no free 2 MiB-aligned block for the AGE stage inside the kernel region"
    )


def _find_module_heap(
    layout: RuntimeLayout,
    *,
    kernel_start: int,
    kernel_size: int,
    age_load_addr: int,
    heap_size: int,
) -> int:
    if heap_size <= 0 or heap_size & ALIGN_2M_MASK:
        raise ValueError("module heap size must be positive and 2 MiB aligned")
    if heap_size > SLOT_SIZE:
        raise ValueError("module heap size must fit in one 1 GiB L1 slot")

    stage_slot = age_load_addr >> 30
    kernel_end = kernel_start + kernel_size
    candidates: list[tuple[int, int, int, int, int]] = []
    for region in free_ranges(layout, [
        MemoryRegion("kernel-region", kernel_start, kernel_size),
    ]):
        if region.end <= kernel_end or region.size < heap_size:
            continue
        first_slot = max(region.start, kernel_end) >> 30
        last_slot = (region.end - 1) >> 30
        for slot in range(first_slot, last_slot + 1):
            if slot == stage_slot:
                continue
            slot_base = slot << 30
            slot_end = slot_base + SLOT_SIZE
            low = max(region.start, slot_base, kernel_end)
            high = min(region.end, slot_end)
            if high - low < heap_size:
                continue
            start = align_up(low, ALIGN_2M)
            if start + heap_size > high:
                continue
            high_memory = 1 if start >= (1 << 32) else 0
            aligned_1g = 1 if (start & SLOT_MASK) == 0 else 0
            candidates.append((high_memory, region.size, aligned_1g,
                               -start, start))
    if not candidates:
        raise ValueError("no free 1 GiB slot for the AGE module heap")
    return max(candidates)[4]


def _linear_map(layout: RuntimeLayout) -> tuple[int, int]:
    banks = sorted(layout.memory, key=lambda region: region.start)
    if not banks:
        raise ValueError("runtime layout has no memory banks")
    base = banks[0].start & ~SLOT_MASK
    highest = max(bank.end for bank in banks)
    size = align_up(highest - base, SLOT_SIZE)
    if size == 0:
        raise ValueError("empty linear map")
    return base, size


def plan_runtime_layout(
    layout: RuntimeLayout,
    *,
    kernel_start: int,
    kernel_size: int,
    age_size: int = DEFAULT_AGE_STAGE_SIZE,
    module_heap_size: int = DEFAULT_MODULE_HEAP_SIZE,
    min_kernel_window: int = DEFAULT_MIN_KERNEL_WINDOW,
    kernel_image_size: int = 0,
    dtb_capacity: int = DEFAULT_DTB_CAPACITY,
    ipc_size: int = DEFAULT_IPC_SIZE,
    persist_size: int = DEFAULT_PERSIST_SIZE,
    xox_pool_size: int = DEFAULT_XOX_POOL_SIZE,
) -> MemoryPlan:
    if kernel_image_size > 0:
        min_kernel_window = max(
            min_kernel_window,
            align_up(kernel_image_size, ALIGN_2M),
        )
    age_load_addr, max_kernel_size = _find_age_stage(
        layout,
        kernel_start=kernel_start,
        kernel_size=kernel_size,
        min_kernel_window=min_kernel_window,
        age_size=age_size,
    )
    module_heap_addr = _find_module_heap(
        layout,
        kernel_start=kernel_start,
        kernel_size=kernel_size,
        age_load_addr=age_load_addr,
        heap_size=module_heap_size,
    )

    stage_end = age_load_addr + age_size
    inner_limit = stage_end - dtb_capacity - ipc_size - persist_size
    resident_limit = inner_limit - xox_pool_size
    if inner_limit <= age_load_addr or resident_limit <= age_load_addr:
        raise ValueError("AGE stage is too small for the configured pools")
    if (stage_end - dtb_capacity) & ALIGN_2M_MASK:
        raise ValueError("relocated DTB address must be 2 MiB aligned")

    heap_slot_base = module_heap_addr & ~SLOT_MASK
    linear_base, linear_size = _linear_map(layout)
    plan = MemoryPlan(
        kernel_start=kernel_start,
        kernel_size=kernel_size,
        max_kernel_size=max_kernel_size,
        age_load_addr=age_load_addr,
        age_stage_size=age_size,
        age_resident_limit=resident_limit,
        age_inner_limit=inner_limit,
        age_dtb_capacity=dtb_capacity,
        age_ipc_size=ipc_size,
        age_persist_size=persist_size,
        age_xox_pool_size=xox_pool_size,
        module_heap_addr=module_heap_addr,
        module_heap_size=module_heap_size,
        module_heap_min_addr=heap_slot_base,
        module_heap_max_addr=heap_slot_base + SLOT_SIZE,
        linear_phys_base=linear_base,
        linear_phys_size=linear_size,
    )

    errors = validate_runtime_layout(
        layout,
        kernel_start=plan.kernel_start,
        kernel_size=plan.kernel_size,
        age_start=plan.age_load_addr,
        age_size=plan.age_stage_size,
        module_heap_start=plan.module_heap_addr,
        module_heap_size=plan.module_heap_size,
    )
    if errors:
        raise ValueError("; ".join(errors))
    return plan


def format_plan(plan: MemoryPlan) -> str:
    return "\n".join([
        f"KERNEL_BASE_ADDR := 0x{plan.kernel_start:08X}",
        f"KERNEL_REGION_SIZE := 0x{plan.kernel_size:08X}",
        f"MAX_KERNEL_SIZE := 0x{plan.max_kernel_size:08X}",
        f"AGE_LOAD_ADDR := 0x{plan.age_load_addr:08X}",
        f"AGE_STAGE_SIZE := 0x{plan.age_stage_size:08X}",
        f"AGE_RESIDENT_LIMIT := 0x{plan.age_resident_limit:08X}",
        f"AGE_INNER_LIMIT := 0x{plan.age_inner_limit:08X}",
        f"AGE_DTB_CAPACITY := 0x{plan.age_dtb_capacity:08X}",
        f"AGE_IPC_SIZE := 0x{plan.age_ipc_size:08X}",
        f"AGE_PERSIST_SIZE := 0x{plan.age_persist_size:08X}",
        f"AGE_XOX_POOL_SIZE := 0x{plan.age_xox_pool_size:08X}",
        f"AGE_MODULE_HEAP_ADDR := 0x{plan.module_heap_addr:08X}",
        f"AGE_MODULE_HEAP_SIZE := 0x{plan.module_heap_size:08X}",
        f"AGE_MODULE_HEAP_MIN_ADDR := 0x{plan.module_heap_min_addr:08X}",
        f"AGE_MODULE_HEAP_MAX_ADDR := 0x{plan.module_heap_max_addr:08X}",
        f"AGE_LINEAR_PHYS_BASE := 0x{plan.linear_phys_base:08X}",
        f"AGE_LINEAR_PHYS_SIZE := 0x{plan.linear_phys_size:08X}",
    ])


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--runtime-dtb", type=Path, required=True)
    parser.add_argument("--kernel-start", type=parse_int, required=True)
    parser.add_argument("--kernel-size", type=parse_int, required=True)
    parser.add_argument("--kernel-window", type=parse_int,
                        default=DEFAULT_MIN_KERNEL_WINDOW)
    parser.add_argument("--kernel-image-size", type=parse_int, default=0)
    parser.add_argument("--age-size", type=parse_int,
                        default=DEFAULT_AGE_STAGE_SIZE)
    parser.add_argument("--heap-size", type=parse_int,
                        default=DEFAULT_MODULE_HEAP_SIZE)
    parser.add_argument("--dtb-capacity", type=parse_int,
                        default=DEFAULT_DTB_CAPACITY)
    parser.add_argument("--ipc-size", type=parse_int,
                        default=DEFAULT_IPC_SIZE)
    parser.add_argument("--persist-size", type=parse_int,
                        default=DEFAULT_PERSIST_SIZE)
    parser.add_argument("--xox-pool-size", type=parse_int,
                        default=DEFAULT_XOX_POOL_SIZE)
    args = parser.parse_args()

    try:
        layout = runtime_layout_from_dtb(args.runtime_dtb.read_bytes())
        plan = plan_runtime_layout(
            layout,
            kernel_start=args.kernel_start,
            kernel_size=args.kernel_size,
            age_size=args.age_size,
            module_heap_size=args.heap_size,
            min_kernel_window=args.kernel_window,
            kernel_image_size=args.kernel_image_size,
            dtb_capacity=args.dtb_capacity,
            ipc_size=args.ipc_size,
            persist_size=args.persist_size,
            xox_pool_size=args.xox_pool_size,
        )
    except (OSError, ValueError) as exc:
        parser.error(str(exc))
    print(format_plan(plan))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
