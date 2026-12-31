#!/usr/bin/env python3
"""Pack, sign, and structurally verify AGE XOX4.1 images."""

from __future__ import annotations

import argparse
import hashlib
import json
import subprocess
import struct
import tempfile
import uuid
from pathlib import Path
from typing import Any


MAGIC = 0x34584F58
FORMAT_VERSION = (4 << 16) | 1
def _read_abi_version() -> int:
    """Read AGE_ABI_VERSION from include/age/types.h to keep script and firmware versions in sync."""
    header = Path(__file__).resolve().parent.parent / "include" / "age" / "types.h"
    try:
        text = header.read_text()
    except OSError:
        return (4 << 16) | 12
    minor = 0
    for line in text.splitlines():
        line = line.strip()
        if line.startswith("#define AGE_ABI_MINOR"):
            minor = int(line.split()[-1].rstrip("U"), 0)
        elif line.startswith("#define AGE_ABI_MAJOR"):
            major = int(line.split()[-1].rstrip("U"), 0)
    if "major" not in dir():
        return (4 << 16) | 12
    return (major << 16) | minor


ABI_VERSION = _read_abi_version()
ARCH_AARCH64 = 1
IMAGE_PATCH = 1 << 0
MANIFEST_STATEFUL_UPDATE = 1 << 0
SIGNATURE_MAX = 512
PATCH_MAX = 32
IMPORT_MAX = 64
RELOCATION_MAX = 512
CONTEXT_NONE = 0xFFFFFFFFFFFFFFFF

HEADER = struct.Struct("<6IQ11Q2IQ2I2Q2I")
MANIFEST = struct.Struct("<16s32s48sQQII")
PATCH = struct.Struct("<16sHHIIiQQ")
IMPORT = struct.Struct("<16sII")
RELOCATION = struct.Struct("<IIQqII")
CHECKSUM_OFFSET = HEADER.size - 4

SECTIONS = {"text": 1, "rodata": 2, "data": 3}
PATCH_MODES = {"before": 1, "after": 2, "wrap": 3, "replace": 4}
SYMBOL_KINDS = {"section": 1, "import": 2, "runtime": 3}
RELOCATION_TYPES = {
    "abs64": 1,
    "prel32": 2,
    "call26": 3,
    "jump26": 4,
    "adr_prel_pg_hi21": 5,
    "add_abs_lo12_nc": 6,
    "ldst8_abs_lo12_nc": 7,
    "ldst16_abs_lo12_nc": 8,
    "ldst32_abs_lo12_nc": 9,
    "ldst64_abs_lo12_nc": 10,
    "ldst128_abs_lo12_nc": 11,
}
RELOCATION_WIDTHS = {1: 8, 2: 4, 3: 4, 4: 4, 5: 4, 6: 4,
                     7: 4, 8: 4, 9: 4, 10: 4, 11: 4}
INSTRUCTION_RELOCATIONS = {3, 4, 5, 6, 7, 8, 9, 10, 11}


def integer(value: Any, label: str, minimum: int, maximum: int) -> int:
    if isinstance(value, bool) or not isinstance(value, int):
        raise ValueError(f"{label} must be an integer")
    if value < minimum or value > maximum:
        raise ValueError(f"{label} is outside [{minimum}, {maximum}]")
    return value


def version(value: Any, label: str) -> int:
    if isinstance(value, str):
        fields = value.split(".")
        if len(fields) != 2 or not all(field.isdecimal() for field in fields):
            raise ValueError(f"{label} must use MAJOR.MINOR")
        major = integer(int(fields[0]), f"{label} major", 1, 0xFFFF)
        minor = integer(int(fields[1]), f"{label} minor", 0, 0xFFFF)
        return (major << 16) | minor
    encoded = integer(value, label, 0, 0xFFFFFFFF)
    if not encoded >> 16:
        raise ValueError(f"{label} major version must be non-zero")
    return encoded


def uuid_bytes(value: Any, label: str) -> bytes:
    if not isinstance(value, str):
        raise ValueError(f"{label} must be a UUID string")
    try:
        encoded = uuid.UUID(value).bytes
    except ValueError as exc:
        raise ValueError(f"{label} is not a valid UUID") from exc
    if not any(encoded):
        raise ValueError(f"{label} cannot be zero")
    return encoded


def hash_bytes(value: Any, label: str) -> bytes:
    if not isinstance(value, str) or len(value) != 64:
        raise ValueError(f"{label} must be 64 hexadecimal characters")
    try:
        return bytes.fromhex(value)
    except ValueError as exc:
        raise ValueError(f"{label} must be hexadecimal") from exc


def named_value(value: Any, names: dict[str, int], label: str) -> int:
    if isinstance(value, str):
        try:
            return names[value.lower()]
        except KeyError as exc:
            raise ValueError(f"unsupported {label}: {value}") from exc
    return integer(value, label, min(names.values()), max(names.values()))


def read_json(path: Path) -> Any:
    try:
        return json.loads(path.read_text(encoding="utf-8"))
    except (OSError, json.JSONDecodeError) as exc:
        raise ValueError(f"cannot read {path}: {exc}") from exc


def records(path: Path | None, key: str) -> list[dict[str, Any]]:
    if path is None:
        return []
    value = read_json(path)
    if isinstance(value, dict):
        value = value.get(key)
    if not isinstance(value, list) or not all(isinstance(item, dict) for item in value):
        raise ValueError(f"{path} must contain a {key} array")
    return value


def align(blob: bytearray, alignment: int) -> None:
    blob.extend(b"\0" * ((-len(blob)) % alignment))


def append_region(blob: bytearray, content: bytes, alignment: int) -> tuple[int, int]:
    if not content:
        return 0, 0
    align(blob, alignment)
    offset = len(blob)
    blob.extend(content)
    return offset, len(content)


def fnv1a_signed_prefix(blob: bytes) -> int:
    checksum = 2166136261
    for offset, original in enumerate(blob):
        value = 0 if CHECKSUM_OFFSET <= offset < CHECKSUM_OFFSET + 4 else original
        checksum ^= value
        checksum = (checksum * 16777619) & 0xFFFFFFFF
    return checksum


def encode_manifest(value: Any, content_hash: bytes) -> bytes:
    if not isinstance(value, dict):
        raise ValueError("manifest must be a JSON object")
    name = value.get("name")
    if not isinstance(name, str):
        raise ValueError("manifest.name must be a string")
    try:
        encoded_name = name.encode("ascii")
    except UnicodeEncodeError as exc:
        raise ValueError("manifest.name must be ASCII") from exc
    if not encoded_name or len(encoded_name) >= 48:
        raise ValueError("manifest.name must contain 1 to 47 bytes")
    capabilities = integer(value.get("capabilities", 0), "manifest.capabilities", 0, 0xFFFFFFFFFFFFFFFF)
    watchdog = integer(value.get("watchdog_timeout_ns"), "manifest.watchdog_timeout_ns", 1, 0xFFFFFFFFFFFFFFFF)
    flags = integer(value.get("flags", 0), "manifest.flags", 0, 0xFFFFFFFF)
    if flags & ~MANIFEST_STATEFUL_UPDATE:
        raise ValueError("manifest.flags contains unsupported bits")
    build_hash_value = value.get("build_hash")
    build_hash = content_hash if build_hash_value == "auto" else hash_bytes(
        build_hash_value, "manifest.build_hash")
    return MANIFEST.pack(
        uuid_bytes(value.get("uuid"), "manifest.uuid"),
        build_hash,
        encoded_name + b"\0" * (48 - len(encoded_name)),
        capabilities,
        watchdog,
        flags,
        0,
    )


def encode_patches(items: list[dict[str, Any]]) -> bytes:
    if len(items) > PATCH_MAX:
        raise ValueError(f"patch count exceeds {PATCH_MAX}")
    output = bytearray()
    for index, item in enumerate(items):
        prefix = f"patches[{index}]"
        interface_major = integer(item.get("interface_major"), f"{prefix}.interface_major", 1, 0xFFFF)
        method_id = integer(item.get("method_id"), f"{prefix}.method_id", 1, 0xFFFFFFFF)
        mode = named_value(item.get("mode"), PATCH_MODES, f"{prefix}.mode")
        priority = integer(item.get("priority", 0), f"{prefix}.priority", -(1 << 31), (1 << 31) - 1)
        function_offset = integer(item.get("function_offset"), f"{prefix}.function_offset", 0, 0xFFFFFFFFFFFFFFFF)
        context_value = item.get("context_offset", "none")
        if context_value is None or context_value == "none":
            context_offset = CONTEXT_NONE
        else:
            context_offset = integer(context_value, f"{prefix}.context_offset", 0, CONTEXT_NONE - 1)
        output.extend(PATCH.pack(uuid_bytes(item.get("service_uuid"), f"{prefix}.service_uuid"), interface_major, 0, method_id, mode, priority, function_offset, context_offset))
    return bytes(output)


def encode_imports(items: list[dict[str, Any]]) -> bytes:
    if len(items) > IMPORT_MAX:
        raise ValueError(f"import count exceeds {IMPORT_MAX}")
    output = bytearray()
    for index, item in enumerate(items):
        prefix = f"imports[{index}]"
        flags = integer(item.get("flags", 0), f"{prefix}.flags", 0, 0xFFFFFFFF)
        if flags:
            raise ValueError(f"{prefix}.flags must be zero in XOX4.1")
        output.extend(IMPORT.pack(uuid_bytes(item.get("service_uuid"), f"{prefix}.service_uuid"), version(item.get("minimum_version"), f"{prefix}.minimum_version"), flags))
    return bytes(output)


def encode_relocations(items: list[dict[str, Any]]) -> bytes:
    if len(items) > RELOCATION_MAX:
        raise ValueError(f"relocation count exceeds {RELOCATION_MAX}")
    output = bytearray()
    for index, item in enumerate(items):
        prefix = f"relocations[{index}]"
        target = named_value(item.get("target_section"), SECTIONS, f"{prefix}.target_section")
        relocation_type = named_value(item.get("type"), RELOCATION_TYPES, f"{prefix}.type")
        offset = integer(item.get("offset"), f"{prefix}.offset", 0, 0xFFFFFFFFFFFFFFFF)
        addend = integer(item.get("addend", 0), f"{prefix}.addend", -(1 << 63), (1 << 63) - 1)
        symbol_kind = named_value(item.get("symbol_kind"), SYMBOL_KINDS, f"{prefix}.symbol_kind")
        symbol_index_value = item.get("symbol_index", 0)
        if symbol_kind == SYMBOL_KINDS["section"] and isinstance(symbol_index_value, str):
            symbol_index = named_value(symbol_index_value, SECTIONS, f"{prefix}.symbol_index")
        else:
            symbol_index = integer(symbol_index_value, f"{prefix}.symbol_index", 0, 0xFFFFFFFF)
        output.extend(RELOCATION.pack(target, relocation_type, offset, addend, symbol_kind, symbol_index))
    return bytes(output)


def pack_image(args: argparse.Namespace) -> dict[str, int | str]:
    text = args.text.read_bytes()
    rodata = args.rodata.read_bytes() if args.rodata else b""
    data = args.data.read_bytes() if args.data else b""
    if not text:
        raise ValueError("text section cannot be empty")
    entry_offset = integer(args.entry_offset, "entry offset", 0, len(text) - 1)
    if entry_offset % 4:
        raise ValueError("entry offset must be 4-byte aligned")
    bss_size = integer(args.bss_size, "bss size", 0, 0xFFFFFFFFFFFFFFFF)
    patch_items = records(args.patches, "patches")
    import_items = records(args.imports, "imports")
    relocation_items = records(args.relocations, "relocations")
    patch_bytes = encode_patches(patch_items)
    import_bytes = encode_imports(import_items)
    relocation_bytes = encode_relocations(relocation_items)
    content_hash = hashlib.sha256(text + rodata + data).digest()
    manifest_bytes = encode_manifest(read_json(args.manifest), content_hash)
    image_flags = integer(args.image_flags, "image flags", 0, 0xFFFFFFFF)
    if patch_items:
        image_flags |= IMAGE_PATCH
    elif image_flags & IMAGE_PATCH:
        raise ValueError("patch image flag requires at least one patch record")
    if args.signature and args.signature_size is not None:
        raise ValueError("use either --signature or --signature-size")
    if args.signature:
        signature = args.signature.read_bytes()
    elif args.signature_size is not None:
        signature = b"\0" * args.signature_size
    else:
        # Signing is optional: default to unsigned for easy module distribution.
        signature = b""
    if len(signature) > SIGNATURE_MAX:
        raise ValueError(f"signature size must be within 0..{SIGNATURE_MAX}")

    blob = bytearray(HEADER.size)
    text_offset, text_size = append_region(blob, text, 16)
    rodata_offset, rodata_size = append_region(blob, rodata, 8)
    data_offset, data_size = append_region(blob, data, 8)
    manifest_offset, manifest_size = append_region(blob, manifest_bytes, 8)
    patch_offset, _ = append_region(blob, patch_bytes, 8)
    import_offset, _ = append_region(blob, import_bytes, 8)
    relocation_offset, _ = append_region(blob, relocation_bytes, 8)
    align(blob, 8)
    signature_offset = len(blob)
    blob.extend(signature)
    image_size = len(blob)
    values = (
        MAGIC, HEADER.size, FORMAT_VERSION, ABI_VERSION, ARCH_AARCH64,
        image_flags, image_size, text_offset, text_size, rodata_offset,
        rodata_size, data_offset, data_size, bss_size, entry_offset,
        manifest_offset, manifest_size, patch_offset, len(patch_items), 0,
        import_offset, len(import_items), len(relocation_items),
        relocation_offset, signature_offset, len(signature), 0,
    )
    HEADER.pack_into(blob, 0, *values)
    checksum = fnv1a_signed_prefix(blob[:signature_offset])
    values = values[:-1] + (checksum,)
    HEADER.pack_into(blob, 0, *values)
    result = verify_image(bytes(blob))
    args.output.write_bytes(blob)
    if args.signed_data_output:
        args.signed_data_output.write_bytes(blob[:signature_offset])
    return result


def verify_image(blob: bytes) -> dict[str, int | str]:
    if len(blob) < HEADER.size:
        raise ValueError("image is smaller than the XOX4.1 header")
    fields = HEADER.unpack_from(blob)
    (
        magic, header_size, format_version, required_abi, architecture, flags,
        image_size, text_offset, text_size, rodata_offset, rodata_size,
        data_offset, data_size, bss_size, entry_offset, manifest_offset,
        manifest_size, patch_offset, patch_count, reserved, import_offset,
        import_count, relocation_count, relocation_offset, signature_offset,
        signature_size, checksum,
    ) = fields
    if magic != MAGIC or header_size != HEADER.size or format_version != FORMAT_VERSION:
        raise ValueError("invalid XOX4.1 header identity")
    if (required_abi >> 16 != ABI_VERSION >> 16 or
            required_abi > ABI_VERSION or architecture != ARCH_AARCH64):
        raise ValueError("unsupported ABI or architecture")
    if image_size != len(blob) or reserved:
        raise ValueError("invalid image size or reserved header field")
    if not text_size or entry_offset >= text_size or entry_offset % 4:
        raise ValueError("invalid text entry point")
    if manifest_size != MANIFEST.size or signature_size > SIGNATURE_MAX:
        raise ValueError("invalid manifest or signature size")
    if patch_count > PATCH_MAX or import_count > IMPORT_MAX or relocation_count > RELOCATION_MAX:
        raise ValueError("record count exceeds XOX4.1 limits")
    ranges = [
        (text_offset, text_size, 16, "text"),
        (rodata_offset, rodata_size, 8, "rodata"),
        (data_offset, data_size, 8, "data"),
        (manifest_offset, manifest_size, 8, "manifest"),
        (patch_offset, patch_count * PATCH.size, 8, "patch table"),
        (import_offset, import_count * IMPORT.size, 8, "import table"),
        (relocation_offset, relocation_count * RELOCATION.size, 8, "relocation table"),
        (signature_offset, signature_size, 8, "signature"),
    ]
    for offset, size, alignment, label in ranges:
        if not size:
            # Empty regions (typically an optional signature) only need to lie within the image; offset 0 is not required.
            if offset and offset > len(blob):
                raise ValueError(f"empty {label} must stay inside the image")
            continue
        if offset < HEADER.size or offset % alignment or offset + size > len(blob):
            raise ValueError(f"invalid {label} range")
    for index, left in enumerate(ranges):
        if not left[1]:
            continue
        for right in ranges[index + 1:]:
            if right[1] and left[0] < right[0] + right[1] and right[0] < left[0] + left[1]:
                raise ValueError(f"overlapping {left[3]} and {right[3]}")
    if signature_offset + signature_size != len(blob):
        raise ValueError("signature must be the final image region")
    if checksum != fnv1a_signed_prefix(blob[:signature_offset]):
        raise ValueError("signed-prefix checksum mismatch")

    identity_uuid, build_hash, raw_name, capabilities, watchdog, manifest_flags, manifest_reserved = MANIFEST.unpack_from(blob, manifest_offset)
    if not any(identity_uuid) or not any(build_hash) or b"\0" not in raw_name or not raw_name.split(b"\0", 1)[0] or not watchdog or manifest_reserved or manifest_flags & ~MANIFEST_STATEFUL_UPDATE:
        raise ValueError("invalid manifest")
    if (manifest_flags & MANIFEST_STATEFUL_UPDATE and
            required_abi < ((4 << 16) | 4)):
        raise ValueError("stateful update requires ABI 4.4 or newer")
    try:
        name = raw_name.split(b"\0", 1)[0].decode("ascii")
    except UnicodeDecodeError as exc:
        raise ValueError("manifest name is not ASCII") from exc
    if bool(patch_count) != bool(flags & IMAGE_PATCH):
        raise ValueError("patch flag does not match patch table")
    for index in range(patch_count):
        record = PATCH.unpack_from(blob, patch_offset + index * PATCH.size)
        service_uuid, interface_major, patch_reserved, method_id, mode, _priority, function_offset, context_offset = record
        if not any(service_uuid) or not interface_major or patch_reserved or not method_id or mode not in PATCH_MODES.values() or function_offset >= text_size or function_offset % 4 or (context_offset != CONTEXT_NONE and context_offset >= data_size + bss_size):
            raise ValueError(f"invalid patch record {index}")
    for index in range(import_count):
        service_uuid, minimum_version, import_flags = IMPORT.unpack_from(blob, import_offset + index * IMPORT.size)
        if not any(service_uuid) or not minimum_version >> 16 or import_flags:
            raise ValueError(f"invalid import record {index}")
    if data_size > 0xFFFFFFFFFFFFFFFF - bss_size:
        raise ValueError("data and bss size overflow")
    section_sizes = {1: text_size, 2: rodata_size, 3: data_size + bss_size}
    for index in range(relocation_count):
        target, relocation_type, offset, _addend, symbol_kind, symbol_index = RELOCATION.unpack_from(blob, relocation_offset + index * RELOCATION.size)
        width = RELOCATION_WIDTHS.get(relocation_type, 0)
        target_size = section_sizes.get(target, 0)
        if not target_size or not width or offset % width or offset + width > target_size:
            raise ValueError(f"invalid relocation target {index}")
        if relocation_type in INSTRUCTION_RELOCATIONS and target != SECTIONS["text"]:
            raise ValueError(f"instruction relocation {index} does not target text")
        if relocation_type in {RELOCATION_TYPES["call26"], RELOCATION_TYPES["jump26"]} and (symbol_kind != SYMBOL_KINDS["section"] or symbol_index != SECTIONS["text"]):
            raise ValueError(f"branch relocation {index} must target text")
        if symbol_kind == SYMBOL_KINDS["section"]:
            valid_symbol = bool(section_sizes.get(symbol_index, 0))
        elif symbol_kind == SYMBOL_KINDS["import"]:
            valid_symbol = symbol_index < import_count
        elif symbol_kind == SYMBOL_KINDS["runtime"]:
            valid_symbol = symbol_index == 0
        else:
            valid_symbol = False
        if not valid_symbol:
            raise ValueError(f"invalid relocation symbol {index}")
    return {
        "image_size": len(blob),
        "name": name,
        "uuid": str(uuid.UUID(bytes=identity_uuid)),
        "build_hash": build_hash.hex(),
        "capabilities": capabilities,
        "manifest_flags": manifest_flags,
        "bss_size": bss_size,
        "patch_count": patch_count,
        "import_count": import_count,
        "relocation_count": relocation_count,
        "signature_offset": signature_offset,
        "signature_size": signature_size,
        "signed_sha256": hashlib.sha256(blob[:signature_offset]).hexdigest(),
    }


def attach_signature(image_path: Path, signature_path: Path, output: Path) -> dict[str, int | str]:
    blob = bytearray(image_path.read_bytes())
    result = verify_image(blob)
    signature = signature_path.read_bytes()
    if len(signature) != result["signature_size"]:
        raise ValueError(f"signature must contain exactly {result['signature_size']} bytes")
    blob[result["signature_offset"]:] = signature
    output.write_bytes(blob)
    return verify_image(blob)


def sign_ed25519(image_path: Path, private_key: Path, output: Path) -> dict[str, int | str]:
    blob = bytearray(image_path.read_bytes())
    result = verify_image(blob)
    if result["signature_size"] != 64:
        raise ValueError("Ed25519 requires a 64-byte signature slot")
    with tempfile.TemporaryDirectory(prefix="age-xox-sign-") as directory:
        signed_data = Path(directory) / "signed.bin"
        signature = Path(directory) / "signature.bin"
        signed_data.write_bytes(blob[:result["signature_offset"]])
        try:
            subprocess.run(
                [
                    "openssl", "pkeyutl", "-sign", "-rawin",
                    "-inkey", str(private_key), "-in", str(signed_data),
                    "-out", str(signature),
                ],
                check=True,
                capture_output=True,
                text=True,
            )
        except FileNotFoundError as exc:
            raise ValueError("openssl is not installed") from exc
        except subprocess.CalledProcessError as exc:
            detail = exc.stderr.strip() or exc.stdout.strip() or str(exc)
            raise ValueError(f"Ed25519 signing failed: {detail}") from exc
        signature_bytes = signature.read_bytes()
    if len(signature_bytes) != 64:
        raise ValueError("openssl returned a non-Ed25519 signature")
    blob[result["signature_offset"]:] = signature_bytes
    output.write_bytes(blob)
    return verify_image(blob)


def print_result(path: Path, result: dict[str, int | str]) -> None:
    print(f"OK: {path} ({result['image_size']} bytes)")
    print(f"  module: {result['name']} ({result['uuid']})")
    print(f"  imports: {result['import_count']}, relocations: {result['relocation_count']}, patches: {result['patch_count']}")
    print(f"  signature: offset=0x{result['signature_offset']:x}, size={result['signature_size']}")
    print(f"  signed sha256: {result['signed_sha256']}")


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    subparsers = parser.add_subparsers(dest="command", required=True)
    pack_parser = subparsers.add_parser("pack", help="build an XOX4.1 image")
    pack_parser.add_argument("--text", type=Path, required=True)
    pack_parser.add_argument("--rodata", type=Path)
    pack_parser.add_argument("--data", type=Path)
    pack_parser.add_argument("--bss-size", type=int, default=0)
    pack_parser.add_argument("--entry-offset", type=int, default=0)
    pack_parser.add_argument("--manifest", type=Path, required=True)
    pack_parser.add_argument("--patches", type=Path)
    pack_parser.add_argument("--imports", type=Path)
    pack_parser.add_argument("--relocations", type=Path)
    pack_parser.add_argument("--image-flags", type=lambda value: int(value, 0), default=0)
    pack_parser.add_argument("--signature", type=Path)
    pack_parser.add_argument("--signature-size", type=int)
    pack_parser.add_argument("--signed-data-output", type=Path)
    pack_parser.add_argument("-o", "--output", type=Path, required=True)
    attach_parser = subparsers.add_parser("attach-signature", help="replace the fixed signature slot")
    attach_parser.add_argument("image", type=Path)
    attach_parser.add_argument("signature", type=Path)
    attach_parser.add_argument("-o", "--output", type=Path, required=True)
    sign_parser = subparsers.add_parser("sign-ed25519", help="sign an XOX4.1 image with an Ed25519 private key")
    sign_parser.add_argument("image", type=Path)
    sign_parser.add_argument("private_key", type=Path)
    sign_parser.add_argument("-o", "--output", type=Path, required=True)
    verify_parser = subparsers.add_parser("verify", help="validate an XOX4.1 image")
    verify_parser.add_argument("image", type=Path)
    args = parser.parse_args()
    try:
        if args.command == "pack":
            result = pack_image(args)
            path = args.output
        elif args.command == "attach-signature":
            result = attach_signature(args.image, args.signature, args.output)
            path = args.output
        elif args.command == "sign-ed25519":
            result = sign_ed25519(args.image, args.private_key, args.output)
            path = args.output
        else:
            result = verify_image(args.image.read_bytes())
            path = args.image
    except (OSError, ValueError) as exc:
        parser.error(str(exc))
    print_result(path, result)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
