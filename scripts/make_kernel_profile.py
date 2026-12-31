#!/usr/bin/env python3
"""Generate an Arrogance kernel profile from vmlinux DWARF and symbols.

The generator intentionally emits the fixed-width little-endian profile
consumed by the resident runtime.  Physical layout values are supplied by the
caller because they are boot-device properties, not DWARF properties.
"""

from __future__ import annotations

import argparse
import binascii
import json
import re
import struct
import subprocess
import sys
from pathlib import Path
from typing import Iterable


MAGIC = 0x4B454741
VERSION = (1 << 16) | 2
LEGACY_SIZE = 160
PROFILE_SIZE = 256
BUILD_ID_SIZE = 32

ANCHORS_MAGIC = 0x414B4741
ANCHORS_VERSION = 1 << 16
ANCHORS_SIZE = 128
ANCHOR_HAS_PHYS_BASE = 1 << 0
ANCHOR_HAS_KIMAGE_VOFFSET = 1 << 1
ANCHOR_HAS_MEMSTART_ADDR = 1 << 2
ANCHOR_SCAN_PHYS_BASE = 1 << 3

HAS_BUILD_ID = 1 << 0
HAS_KERNEL_ROOT = 1 << 1
HAS_INIT_TASK = 1 << 2
HAS_PAGE_OFFSET = 1 << 3
HAS_VMA_MODEL = 1 << 4
HAS_MODULE_MODEL = 1 << 5

OFFSET_NAMES = (
    "task_tasks", "task_pid", "task_tgid", "task_comm", "task_mm",
    "task_start_boottime", "mm_pgd", "mm_mt", "mm_arg_start",
    "mm_arg_end", "mm_mt_root", "vma_vm_start", "vma_vm_end",
    "vma_vm_flags", "vma_vm_file", "vma_vm_next", "file_f_inode",
    "inode_i_ino", "inode_i_generation", "inode_i_sb",
    "super_block_s_dev", "module_list", "module_name", "module_state",
    "module_text_base", "module_text_size", "module_data_base",
    "module_data_size", "module_name_size", "module_memory_count",
    "module_memory_stride",
)

TYPE_MEMBERS = {
    "task_struct": {
        "tasks": "task_tasks", "pid": "task_pid", "tgid": "task_tgid",
        "comm": "task_comm", "mm": "task_mm",
        "start_boottime": "task_start_boottime",
    },
    "mm_struct": {
        "pgd": "mm_pgd", "mm_mt": "mm_mt", "arg_start": "mm_arg_start",
        "arg_end": "mm_arg_end",
    },
    "vm_area_struct": {
        "vm_start": "vma_vm_start", "vm_end": "vma_vm_end",
        "vm_flags": "vma_vm_flags", "vm_file": "vma_vm_file",
        "vm_next": "vma_vm_next",
    },
    "file": {"f_inode": "file_f_inode"},
    "inode": {
        "i_ino": "inode_i_ino", "i_generation": "inode_i_generation",
        "i_sb": "inode_i_sb",
    },
    "super_block": {"s_dev": "super_block_s_dev"},
    "module": {
        "list": "module_list", "name": "module_name", "state": "module_state",
        "text_layout.base": "module_text_base",
        "text_layout.size": "module_text_size",
        "data_layout.base": "module_data_base",
        "data_layout.size": "module_data_size",
    },
}

MAPLE_TREE_ROOT_OFFSET = 8
DEFAULT_MODULE_NAME_SIZE = 56


def integer(value: object, label: str, minimum: int = 0,
            maximum: int = (1 << 64) - 1) -> int:
    if isinstance(value, bool):
        raise ValueError(f"{label} must be an integer")
    if isinstance(value, str):
        value = int(value, 0)
    if not isinstance(value, int) or not minimum <= value <= maximum:
        raise ValueError(f"{label} is outside [{minimum:#x}, {maximum:#x}]")
    return value


def run(command: list[str]) -> str:
    try:
        result = subprocess.run(command, check=True, text=True,
                                stdout=subprocess.PIPE,
                                stderr=subprocess.PIPE)
    except (OSError, subprocess.CalledProcessError) as exc:
        detail = getattr(exc, "stderr", "") or str(exc)
        raise RuntimeError(f"command failed: {' '.join(command)}: {detail.strip()}") from exc
    return result.stdout


def symbols(vmlinux: Path, nm: str) -> dict[str, int]:
    output = run([nm, "-n", "--defined-only", str(vmlinux)])
    result: dict[str, int] = {}
    for line in output.splitlines():
        fields = line.split()
        if len(fields) < 3 or not re.fullmatch(r"[0-9a-fA-F]+", fields[0]):
            continue
        result.setdefault(fields[2], int(fields[0], 16))
    return result


def system_map(path: Path | None) -> dict[str, int]:
    if path is None:
        return {}
    try:
        lines = path.read_text(encoding="ascii").splitlines()
    except OSError as exc:
        raise ValueError(f"cannot read System.map: {exc}") from exc
    result: dict[str, int] = {}
    for line in lines:
        fields = line.split()
        if len(fields) >= 3 and re.fullmatch(r"[0-9a-fA-F]+", fields[0]):
            result.setdefault(fields[2], int(fields[0], 16))
    return result


def build_id(vmlinux: Path, readelf: str) -> bytes:
    try:
        output = run([readelf, "-n", str(vmlinux)])
    except RuntimeError:
        return b""
    match = re.search(r"Build ID:\s*([0-9a-fA-F]+)", output)
    if not match:
        return b""
    raw = binascii.unhexlify(match.group(1))
    return raw[:BUILD_ID_SIZE]


def attribute_value(line: str) -> int | None:
    patterns = (
        r"\((?:0x)?([0-9a-fA-F]+)\)",
        r"\(DW_OP_plus_uconst:\s*(?:0x)?([0-9a-fA-F]+)\)",
    )
    for pattern in patterns:
        match = re.search(pattern, line)
        if match:
            return int(match.group(1), 16)
    return None


def dwarf_type(dwarfdump: str, vmlinux: Path, type_name: str) -> dict[str, int]:
    output = run([dwarfdump, "--debug-info", f"--name={type_name}",
                  str(vmlinux)])
    die_re = re.compile(r"^(\s*)0x[0-9a-fA-F]+:\s+DW_TAG_(\w+)")
    name_re = re.compile(r'DW_AT_name\s+\("([^"]+)"\)')
    active_indent: int | None = None
    current_member: str | None = None
    current_tag: str | None = None
    current_indent = 0
    members: dict[str, int] = {}
    for line in output.splitlines():
        match = die_re.match(line)
        if match:
            indent = len(match.group(1))
            tag = match.group(2)
            current_tag = tag
            current_indent = indent
            if tag == "structure_type":
                current_member = None
                if active_indent is not None and indent <= active_indent:
                    active_indent = None
            elif active_indent is not None and indent <= active_indent:
                active_indent = None
                current_member = None
            elif active_indent is not None and tag == "member":
                current_member = None
        if active_indent is None:
            name_match = name_re.search(line)
            if name_match and name_match.group(1) in {
                    type_name, f"struct {type_name}", f"union {type_name}"}:
                if current_tag == "structure_type":
                    active_indent = current_indent
            continue
        name_match = name_re.search(line)
        if name_match and current_tag == "member":
            current_member = name_match.group(1)
            continue
        if current_member is not None and "DW_AT_data_member_location" in line:
            offset = attribute_value(line)
            if offset is not None:
                members.setdefault(current_member, offset)
                current_member = None
    return members


def load_overrides(path: Path | None) -> dict[str, object]:
    if path is None:
        return {}
    try:
        value = json.loads(path.read_text(encoding="utf-8"))
    except (OSError, json.JSONDecodeError) as exc:
        raise ValueError(f"cannot read overrides: {exc}") from exc
    if not isinstance(value, dict):
        raise ValueError("override file must contain a JSON object")
    return value


def btf_members(path: Path | None) -> dict[str, dict[str, int]]:
    if path is None:
        return {}
    try:
        value = json.loads(path.read_text(encoding="utf-8"))
    except (OSError, json.JSONDecodeError) as exc:
        raise ValueError(f"cannot read BTF JSON: {exc}") from exc
    records = value.get("types") if isinstance(value, dict) else value
    if not isinstance(records, list):
        raise ValueError("BTF JSON must contain a types array")
    result: dict[str, dict[str, int]] = {}
    for record in records:
        if not isinstance(record, dict) or record.get("kind", "").upper() not in {
                "STRUCT", "UNION"}:
            continue
        name = record.get("name")
        members = record.get("members", [])
        if not isinstance(name, str) or not isinstance(members, list):
            continue
        parsed: dict[str, int] = {}
        for member in members:
            if not isinstance(member, dict) or not isinstance(member.get("name"), str):
                continue
            bit_offset = member.get("bit_offset", member.get("offset"))
            if isinstance(bit_offset, str):
                bit_offset = int(bit_offset, 0)
            if isinstance(bit_offset, int) and bit_offset >= 0:
                parsed[member["name"]] = bit_offset // 8
        result[name] = parsed
    return result


def member_offsets(vmlinux: Path, dwarfdump: str,
                   overrides: dict[str, object],
                   btf: dict[str, dict[str, int]] | None = None) -> dict[str, int]:
    output: dict[str, int] = {}
    override_offsets = overrides.get("offsets", {})
    if override_offsets and not isinstance(override_offsets, dict):
        raise ValueError("offsets override must be an object")
    for type_name, mapping in TYPE_MEMBERS.items():
        members = dict((btf or {}).get(type_name, {}))
        if not members:
            try:
                members = dwarf_type(dwarfdump, vmlinux, type_name)
            except RuntimeError:
                members = {}
        for member, output_name in mapping.items():
            key = f"{type_name}.{member}"
            if isinstance(override_offsets, dict) and key in override_offsets:
                output[output_name] = integer(override_offsets[key], key,
                                               1, 0xFFFF)
                continue
            if member in members:
                output[output_name] = members[member]
    required = ("task_tasks", "task_pid", "task_mm", "mm_pgd")
    if not all(name in output for name in required):
        missing = ", ".join(name for name in required if name not in output)
        raise ValueError(f"missing required kernel offsets: {missing}; "
                         "provide DWARF/BTF JSON or --overrides")
    return output


def value(overrides: dict[str, object], key: str, default: int | None) -> int | None:
    if key in overrides:
        return integer(overrides[key], key)
    return default


def pack_profile(args: argparse.Namespace, offsets: dict[str, int],
                 symbols_map: dict[str, int], build_hash: bytes,
                 overrides: dict[str, object]) -> bytes:
    physical_start = value(overrides, "physical_start", args.physical_start)
    physical_end = value(overrides, "physical_end", args.physical_end)
    root_pa = value(overrides, "kernel_root_pa", args.kernel_root_pa)
    page_offset = value(overrides, "page_offset", args.page_offset)
    if physical_end is None or physical_end <= (physical_start or 0):
        raise ValueError("physical_end must be greater than physical_start")
    if root_pa is None:
        raise ValueError("kernel_root_pa is required")
    init_task = value(overrides, "init_task_va",
                      symbols_map.get("init_task") or symbols_map.get("init_task_data"))
    if init_task is None:
        raise ValueError("init_task_va is missing; pass --init-task-va")
    modules_head = value(overrides, "modules_head_va", symbols_map.get("modules"))
    if "mm_mt_root" not in offsets and "mm_mt" in offsets:
        offsets["mm_mt_root"] = integer(
            overrides.get("mm_mt_root_relative", args.mm_mt_root_relative),
            "mm_mt_root_relative", 0, 0xFFFF)
    offsets.setdefault("module_name_size", integer(
        overrides.get("module_name_size", args.module_name_size),
        "module_name_size", 1, 128))
    page_shift = integer(overrides.get("page_shift", args.page_shift),
                         "page_shift", 12, 12)
    levels = integer(overrides.get("levels", args.levels), "levels", 3, 4)
    va_bits = page_shift + levels * 9
    pa_bits = integer(overrides.get("pa_bits", args.pa_bits), "pa_bits", 32, 52)
    clock_hz = integer(overrides.get("clock_hz", args.clock_hz), "clock_hz", 0, 1000)
    if clock_hz and 1_000_000_000 % clock_hz:
        raise ValueError("clock_hz must divide 1GHz")
    flags = HAS_KERNEL_ROOT | HAS_INIT_TASK
    if page_offset:
        flags |= HAS_PAGE_OFFSET
    vma_required = ("mm_mt", "mm_mt_root", "vma_vm_end", "vma_vm_flags")
    if all(name in offsets and offsets[name] for name in vma_required):
        flags |= HAS_VMA_MODEL
    module_required = ("module_list", "module_name", "module_name_size")
    if modules_head and all(name in offsets and offsets[name] for name in module_required):
        flags |= HAS_MODULE_MODEL
    if build_hash:
        flags |= HAS_BUILD_ID
    if len(build_hash) > BUILD_ID_SIZE:
        build_hash = build_hash[:BUILD_ID_SIZE]
    blob = bytearray(PROFILE_SIZE)
    struct.pack_into("<IIII", blob, 0, MAGIC, VERSION, PROFILE_SIZE, flags)
    blob[16:16 + len(build_hash)] = build_hash
    struct.pack_into("<BBBBB", blob, 48, len(build_hash), page_shift,
                     levels, va_bits, pa_bits)
    struct.pack_into("<QQQQQQQ", blob, 56, root_pa, init_task,
                     page_offset or 0,
                     value(overrides, "kimage_vaddr", args.kimage_vaddr) or 0,
                     value(overrides, "kimage_voffset", args.kimage_voffset) or 0,
                     physical_start or 0, physical_end)
    struct.pack_into("<II", blob, 112, clock_hz, 0)
    for index, name in enumerate(OFFSET_NAMES):
        struct.pack_into("<I", blob, 120 + index * 4, offsets.get(name, 0))
    struct.pack_into("<Q", blob, 248, modules_head or 0)
    if flags & HAS_MODULE_MODEL:
        name_size = offsets.get("module_name_size", 0)
        if name_size > 128:
            raise ValueError("module_name_size exceeds Arrogance ABI limit")
    return bytes(blob)


def pack_anchors(args: argparse.Namespace,
                 symbols_map: dict[str, int], build_hash: bytes,
                 overrides: dict[str, object]) -> bytes:
    text_link_va = value(overrides, "text_link_va", args.text_link_va)
    if not text_link_va:
        text_link_va = symbols_map.get("_text") or symbols_map.get("_stext")
    if not text_link_va:
        raise ValueError("text_link_va is missing; pass --text-link-va")
    kimage_voffset_va = value(overrides, "kimage_voffset_va",
                              args.kimage_voffset_va)
    if not kimage_voffset_va:
        kimage_voffset_va = symbols_map.get("kimage_voffset")
    if not kimage_voffset_va:
        raise ValueError("kimage_voffset symbol is missing; "
                         "pass --kimage-voffset-va")
    kernel_phys_base = value(overrides, "kernel_phys_base",
                             args.kernel_phys_base)
    if not kernel_phys_base:
        kimage_vaddr = value(overrides, "kimage_vaddr",
                             args.kimage_vaddr) or 0
        kimage_voffset = value(overrides, "kimage_voffset",
                               args.kimage_voffset) or 0
        if kimage_vaddr and kimage_voffset and kimage_vaddr > kimage_voffset:
            kernel_phys_base = kimage_vaddr - kimage_voffset
    if not kernel_phys_base:
        raise ValueError("kernel_phys_base is required for KASLR anchors")
    memstart_addr_va = value(overrides, "memstart_addr_va",
                             args.memstart_addr_va)
    if not memstart_addr_va:
        memstart_addr_va = symbols_map.get("memstart_addr") or 0
    flags = ANCHOR_HAS_PHYS_BASE | ANCHOR_HAS_KIMAGE_VOFFSET
    if memstart_addr_va:
        flags |= ANCHOR_HAS_MEMSTART_ADDR
    scan_start = value(overrides, "kernel_phys_scan_start",
                       args.kernel_phys_scan_start) or 0
    scan_end = value(overrides, "kernel_phys_scan_end",
                     args.kernel_phys_scan_end) or 0
    if scan_start and scan_end:
        flags |= ANCHOR_SCAN_PHYS_BASE
    else:
        scan_start = scan_end = 0
    if len(build_hash) > BUILD_ID_SIZE:
        build_hash = build_hash[:BUILD_ID_SIZE]
    blob = bytearray(ANCHORS_SIZE)
    struct.pack_into("<IIII", blob, 0, ANCHORS_MAGIC, ANCHORS_VERSION,
                     ANCHORS_SIZE, flags)
    struct.pack_into("<QQQQQQ", blob, 16, text_link_va, kernel_phys_base,
                     scan_start, scan_end, kimage_voffset_va,
                     memstart_addr_va)
    blob[64:64 + len(build_hash)] = build_hash
    struct.pack_into("<B", blob, 96, len(build_hash))
    return bytes(blob)


def write_header(path: Path, blob: bytes) -> None:
    words = ", ".join(f"0x{byte:02x}" for byte in blob)
    path.write_text("/* generated by make_kernel_profile.py */\n"
                    "#include <stdint.h>\n\n"
                    "const uint8_t age_kernel_profile_blob[256] = {\n    "
                    + words + "\n};\n", encoding="ascii")


def parse_args(argv: Iterable[str]) -> argparse.Namespace:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--vmlinux", type=Path, required=True)
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument("--overrides", type=Path)
    parser.add_argument("--btf-json", type=Path,
                        help="bpftool btf dump ... format json output")
    parser.add_argument("--header", type=Path)
    parser.add_argument("--dwarfdump", default="llvm-dwarfdump")
    parser.add_argument("--readelf", default="readelf")
    parser.add_argument("--nm", default="nm")
    parser.add_argument("--system-map", type=Path)
    parser.add_argument("--physical-start", type=lambda x: int(x, 0), default=0)
    parser.add_argument("--physical-end", type=lambda x: int(x, 0))
    parser.add_argument("--kernel-root-pa", type=lambda x: int(x, 0))
    parser.add_argument("--init-task-va", type=lambda x: int(x, 0))
    parser.add_argument("--modules-head-va", type=lambda x: int(x, 0))
    parser.add_argument("--page-offset", type=lambda x: int(x, 0), default=0)
    parser.add_argument("--kimage-vaddr", type=lambda x: int(x, 0), default=0)
    parser.add_argument("--kimage-voffset", type=lambda x: int(x, 0), default=0)
    parser.add_argument("--page-shift", type=int, default=12)
    parser.add_argument("--levels", type=int, default=4)
    parser.add_argument("--pa-bits", type=int, default=48)
    parser.add_argument("--clock-hz", type=int, default=100)
    parser.add_argument("--mm-mt-root-relative", type=lambda x: int(x, 0),
                        default=MAPLE_TREE_ROOT_OFFSET)
    parser.add_argument("--module-name-size", type=int,
                        default=DEFAULT_MODULE_NAME_SIZE)
    parser.add_argument("--anchors-output", type=Path,
                        help="write KASLR runtime anchor blob")
    parser.add_argument("--kernel-phys-base", type=lambda x: int(x, 0),
                        default=0)
    parser.add_argument("--text-link-va", type=lambda x: int(x, 0),
                        default=0)
    parser.add_argument("--kimage-voffset-va", type=lambda x: int(x, 0),
                        default=0)
    parser.add_argument("--memstart-addr-va", type=lambda x: int(x, 0),
                        default=0)
    parser.add_argument("--kernel-phys-scan-start", type=lambda x: int(x, 0),
                        default=0)
    parser.add_argument("--kernel-phys-scan-end", type=lambda x: int(x, 0),
                        default=0)
    return parser.parse_args(argv)


def main(argv: Iterable[str] | None = None) -> int:
    args = parse_args(argv or sys.argv[1:])
    try:
        overrides = load_overrides(args.overrides)
        symbol_map = symbols(args.vmlinux, args.nm)
        for name, address in system_map(args.system_map).items():
            symbol_map.setdefault(name, address)
        if args.init_task_va is not None:
            symbol_map["init_task"] = args.init_task_va
        if args.modules_head_va is not None:
            symbol_map["modules"] = args.modules_head_va
        offsets = member_offsets(args.vmlinux, args.dwarfdump, overrides,
                                 btf_members(args.btf_json))
        build_hash = build_id(args.vmlinux, args.readelf)
        blob = pack_profile(args, offsets, symbol_map, build_hash,
                            overrides)
        args.output.write_bytes(blob)
        if args.header:
            write_header(args.header, blob)
        summary = {"output": str(args.output), "size": len(blob),
                   "offsets": offsets}
        if args.anchors_output:
            anchors = pack_anchors(args, symbol_map, build_hash, overrides)
            args.anchors_output.write_bytes(anchors)
            summary["anchors_output"] = str(args.anchors_output)
            summary["anchors_size"] = len(anchors)
        print(json.dumps(summary, sort_keys=True))
    except (OSError, RuntimeError, ValueError) as exc:
        print(f"make_kernel_profile: {exc}", file=sys.stderr)
        return 2
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
