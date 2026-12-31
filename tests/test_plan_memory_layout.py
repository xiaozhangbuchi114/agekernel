from __future__ import annotations

import importlib.util
import sys
import unittest
from pathlib import Path


ROOT = Path(__file__).parents[1]
SCRIPTS = ROOT / "scripts"
if str(SCRIPTS) not in sys.path:
    sys.path.insert(0, str(SCRIPTS))


def load_script(name: str):
    spec = importlib.util.spec_from_file_location(name, SCRIPTS / f"{name}.py")
    assert spec and spec.loader
    module = importlib.util.module_from_spec(spec)
    sys.modules[spec.name] = module
    spec.loader.exec_module(module)
    return module


ANALYZE = load_script("analyze_boot_layout")
PLAN = load_script("plan_memory_layout")
MemoryRegion = ANALYZE.MemoryRegion


def synthetic_layout() -> ANALYZE.RuntimeLayout:
    return ANALYZE.RuntimeLayout(
        memory=[
            MemoryRegion("low", 0x80000000, 0x80000000),
            MemoryRegion("high", 0x840000000, 0x200000000),
        ],
        reserved=[
            MemoryRegion("firmware", 0xAFFFE000, 0x2000),
            MemoryRegion("modem", 0xB8000000, 0x4000000),
        ],
        initrd=MemoryRegion("initrd", 0xB6800000, 0x1800000),
    )


class PlanMemoryLayoutTests(unittest.TestCase):
    def test_scans_free_stage_and_largest_high_heap(self) -> None:
        plan = PLAN.plan_runtime_layout(
            synthetic_layout(),
            kernel_start=0xA8000000,
            kernel_size=0x10000000,
            age_size=0x03E00000,
            module_heap_size=0x1C000000,
            min_kernel_window=0x04000000,
        )
        self.assertEqual(plan.age_load_addr, 0xAC000000)
        self.assertEqual(plan.max_kernel_size, 0x04000000)
        self.assertEqual(plan.age_resident_limit, 0xAD780000)
        self.assertEqual(plan.age_inner_limit, 0xAEF80000)
        self.assertEqual(plan.module_heap_addr, 0x840000000)
        self.assertEqual(plan.module_heap_size, 0x1C000000)
        self.assertEqual(plan.module_heap_min_addr, 0x840000000)
        self.assertEqual(plan.module_heap_max_addr, 0x880000000)
        self.assertEqual(plan.linear_phys_base, 0x80000000)
        self.assertEqual(plan.linear_phys_size, 0x9C0000000)

    def test_reserved_stage_forces_next_free_window(self) -> None:
        layout = synthetic_layout()
        layout = ANALYZE.RuntimeLayout(
            memory=layout.memory,
            reserved=layout.reserved + [
                MemoryRegion("stage-blocker", 0xAC000000, 0x01000000),
            ],
            initrd=layout.initrd,
        )
        plan = PLAN.plan_runtime_layout(
            layout,
            kernel_start=0xA8000000,
            kernel_size=0x10000000,
            age_size=0x03E00000,
            module_heap_size=0x1C000000,
            min_kernel_window=0x04000000,
        )
        self.assertEqual(plan.age_load_addr, 0xB0000000)
        self.assertEqual(plan.max_kernel_size, 0x08000000)
        self.assertGreaterEqual(plan.module_heap_addr, 0x840000000)

    def test_kernel_image_size_raises_minimum_window(self) -> None:
        plan = PLAN.plan_runtime_layout(
            synthetic_layout(),
            kernel_start=0xA8000000,
            kernel_size=0x10000000,
            age_size=0x03E00000,
            module_heap_size=0x1C000000,
            kernel_image_size=0x05000000,
        )
        self.assertEqual(plan.age_load_addr, 0xB0000000)
        self.assertEqual(plan.max_kernel_size, 0x08000000)

    def test_requires_separate_heap_l1_slot(self) -> None:
        layout = ANALYZE.RuntimeLayout(
            memory=[
                MemoryRegion("low", 0x80000000, 0x40000000),
            ],
            reserved=[],
            initrd=None,
        )
        with self.assertRaisesRegex(ValueError, "module heap"):
            PLAN.plan_runtime_layout(
                layout,
                kernel_start=0xA8000000,
                kernel_size=0x10000000,
                age_size=0x03E00000,
                module_heap_size=0x1C000000,
                min_kernel_window=0x04000000,
            )

    def test_rejects_stage_larger_than_kernel_region(self) -> None:
        with self.assertRaisesRegex(ValueError, "kernel window|kernel region"):
            PLAN.plan_runtime_layout(
                synthetic_layout(),
                kernel_start=0xA8000000,
                kernel_size=0x10000000,
                age_size=0x0F000000,
                module_heap_size=0x1C000000,
                min_kernel_window=0x04000000,
            )

    def test_cli_renders_platform_variables(self) -> None:
        self.assertIn("AGE_LOAD_ADDR := 0x", PLAN.format_plan(
            PLAN.plan_runtime_layout(
                synthetic_layout(),
                kernel_start=0xA8000000,
                kernel_size=0x10000000,
            )
        ))


if __name__ == "__main__":
    unittest.main()
