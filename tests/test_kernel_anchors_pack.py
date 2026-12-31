from __future__ import annotations

import argparse
import importlib.util
import struct
import unittest
from pathlib import Path

ROOT = Path(__file__).parents[1]
SPEC = importlib.util.spec_from_file_location(
    "make_kernel_profile", ROOT / "scripts" / "make_kernel_profile.py")
assert SPEC and SPEC.loader
PROFILE = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(PROFILE)


class KernelAnchorPackingTests(unittest.TestCase):
    def test_anchor_blob_layout(self) -> None:
        args = argparse.Namespace(
            text_link_va=0xFFFFFF8008000000,
            kimage_voffset_va=0,
            kernel_phys_base=0x40000000,
            kimage_vaddr=0,
            kimage_voffset=0,
            memstart_addr_va=0,
            kernel_phys_scan_start=0,
            kernel_phys_scan_end=0,
        )
        symbols = {
            "_text": args.text_link_va,
            "kimage_voffset": args.text_link_va + 0x8000,
            "memstart_addr": args.text_link_va + 0x8008,
        }
        build_id = bytes(range(32))
        blob = PROFILE.pack_anchors(args, symbols, build_id, {})
        self.assertEqual(len(blob), 128)
        magic, version, size, flags = struct.unpack_from("<IIII", blob, 0)
        self.assertEqual(magic, PROFILE.ANCHORS_MAGIC)
        self.assertEqual(version, PROFILE.ANCHORS_VERSION)
        self.assertEqual(size, 128)
        self.assertEqual(
            flags,
            PROFILE.ANCHOR_HAS_PHYS_BASE |
            PROFILE.ANCHOR_HAS_KIMAGE_VOFFSET |
            PROFILE.ANCHOR_HAS_MEMSTART_ADDR,
        )
        fields = struct.unpack_from("<QQQQQQ", blob, 16)
        self.assertEqual(
            fields,
            (
                args.text_link_va,
                0x40000000,
                0,
                0,
                args.text_link_va + 0x8000,
                args.text_link_va + 0x8008,
            ),
        )
        self.assertEqual(blob[64:96], build_id)
        self.assertEqual(blob[96], 32)


if __name__ == "__main__":
    unittest.main()
