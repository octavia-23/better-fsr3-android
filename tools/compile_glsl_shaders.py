#!/usr/bin/env python3
# Copyright  © 2026 Arm Limited.
# SPDX-License-Identifier: MIT
"""Cross-platform GLSL -> SPIR-V permutation compiler and C header packer.

Compiles the JSON manifest in tools/shader_manifest.json with glslc (shipped
with the Android NDK and the Vulkan SDK), reflects descriptor bindings directly
from the SPIR-V module, deduplicates identical blobs, and writes C++ headers in
the layout expected by POPULATE_SHADER_BLOB_FFX.

No Windows-only FidelityFX_SC.exe / dxcompiler.dll is required.
"""

import argparse
import hashlib
import json
import os
import struct
import subprocess
import sys
import tempfile
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

# SPIR-V opcodes / enums used for descriptor reflection.
OP_NAME = 5
OP_DECORATE = 71
OP_TYPE_POINTER = 32
OP_TYPE_IMAGE = 25
OP_TYPE_SAMPLER = 26
OP_TYPE_STRUCT = 30
OP_TYPE_ARRAY = 28
OP_VARIABLE = 59
OP_FUNCTION = 54
OP_ENTRY_POINT = 15

DECORATION_BINDING = 33
DECORATION_DESCRIPTOR_SET = 34
DECORATION_BLOCK = 2

STORAGE_UNIFORM_CONSTANT = 0
STORAGE_UNIFORM = 2
STORAGE_PUSH_CONSTANT = 9
STORAGE_STORAGE_BUFFER = 12


def parse_spirv(data: bytes):
    """Return (names, decorations, types, variables, used_ids) from a SPIR-V binary."""
    if len(data) < 20 or data[:4] != b"\x03\x02\x23\x07":
        raise ValueError("not a SPIR-V module")
    words = struct.unpack("<" + "I" * (len(data) // 4), data[: (len(data) // 4) * 4])
    names, decorations, types, variables = {}, {}, {}, {}
    used_ids = set()
    in_code = False
    i = 5
    while i < len(words):
        word0 = words[i]
        count = word0 >> 16
        opcode = word0 & 0xFFFF
        if count == 0:
            break
        operands = words[i + 1 : i + count]
        if opcode == OP_FUNCTION:
            in_code = True
        if opcode == OP_NAME and len(operands) >= 2:
            text = struct.pack("<" + "I" * (len(operands) - 1), *operands[1:]).split(b"\0", 1)[0]
            names[operands[0]] = text.decode("utf-8", errors="replace")
        elif opcode == OP_DECORATE and len(operands) >= 2:
            dec = decorations.setdefault(operands[0], {})
            if operands[1] == DECORATION_BINDING and len(operands) >= 3:
                dec["binding"] = operands[2]
            elif operands[1] == DECORATION_DESCRIPTOR_SET and len(operands) >= 3:
                dec["set"] = operands[2]
            elif operands[1] == DECORATION_BLOCK:
                dec["block"] = True
        elif opcode in (OP_TYPE_POINTER, OP_TYPE_IMAGE, OP_TYPE_SAMPLER, OP_TYPE_STRUCT, OP_TYPE_ARRAY):
            types[operands[0]] = (opcode, operands)
        elif opcode == OP_VARIABLE and len(operands) >= 3:
            variables[operands[1]] = (operands[0], operands[2])
        elif in_code:
            # Record every operand referenced inside executable function bodies so
            # statically unused global descriptors (e.g. r_lanczos_lut, s_PointClamp,
            # r_luma_instability in Ultra Performance) are omitted like FidelityFX_SC.
            for op in operands:
                used_ids.add(op)
        i += count
    return names, decorations, types, variables, used_ids


def reflect(data: bytes):
    """Extract binding metadata grouped by CBV / SRV texture / UAV texture / sampler."""
    names, decorations, types, variables, used_ids = parse_spirv(data)
    groups = {"cbv": [], "srv": [], "uav": [], "sampler": [], "srvBuf": [], "uavBuf": [],
              "rtAccel": [], "rtTexture": []}

    for var_id, (ptr_type, storage) in variables.items():
        if storage not in (STORAGE_UNIFORM_CONSTANT, STORAGE_UNIFORM, STORAGE_PUSH_CONSTANT, STORAGE_STORAGE_BUFFER):
            continue
        if used_ids and var_id not in used_ids:
            continue
        dec = decorations.get(var_id, {})
        binding = dec.get("binding")
        if binding is None:
            continue
        descriptor_set = dec.get("set", 0)
        name = names.get(var_id) or names.get(ptr_type) or f"resource_{binding}"

        pointee = None
        if ptr_type in types and types[ptr_type][0] == OP_TYPE_POINTER:
            # OpTypePointer operands: [result_id, storage_class, pointee_type]
            pointee = types[ptr_type][1][2]

        if pointee is None:
            continue
        pointee_op, pointee_ops = types.get(pointee, (None, []))
        if pointee_op == OP_TYPE_STRUCT and (storage in (STORAGE_UNIFORM, STORAGE_PUSH_CONSTANT) or dec.get("block")):
            group = "cbv"
        elif pointee_op == OP_TYPE_SAMPLER:
            group = "sampler"
        elif pointee_op == OP_TYPE_IMAGE:
            # OpTypeImage operands: [id, sampled_type, dim, depth, arrayed, ms, sampled, format, ...]
            sampled = pointee_ops[6] if len(pointee_ops) > 6 else 1
            group = "uav" if sampled == 2 else "srv"
        elif pointee_op == OP_TYPE_STRUCT and storage == STORAGE_STORAGE_BUFFER:
            group = "uavBuf"
        else:
            continue
        groups[group].append((binding, descriptor_set, name))

    for key in groups:
        groups[key].sort(key=lambda item: (item[1], item[0]))
    return groups


def c_array_values(decl_type, name, values):
    """Emit a static C array for reflection metadata, or None for empty groups."""
    if not values:
        return None
    return f"static const {decl_type} {name}[] = {{ {', '.join(str(v) for v in values)} }};"


def write_header(path: Path, pass_name: str, axes, blobs, suffix: str = ""):
    """Write one <pass>_permutations.h (or _fp32_permutations.h) header."""
    prefix = f"g_{pass_name}{suffix}"
    key_type = f"{pass_name}{suffix}_PermutationKey"
    info_type = f"{pass_name}{suffix}_PermutationInfo"
    lines = [
        "// Copyright  © 2026 Arm Limited.",
        "// SPDX-License-Identifier: MIT",
        "// Auto-generated by tools/compile_glsl_shaders.py (glslc).",
        "#pragma once",
        "#include <stdint.h>",
        "",
    ]

    # Emit reflection tables and blob arrays for unique blobs only.
    for idx, blob in enumerate(blobs["unique"]):
        h = blob["hash"]
        g = blob["reflection"]
        for key, decl_type, label in (
            ("cbv", "char*", "CBVResourceNames"),
            ("srv", "char*", "TextureSRVResourceNames"),
            ("uav", "char*", "TextureUAVResourceNames"),
            ("srvBuf", "char*", "BufferSRVResourceNames"),
            ("uavBuf", "char*", "BufferUAVResourceNames"),
            ("sampler", "char*", "SamplerResourceNames"),
        ):
            arr = c_array_values(decl_type, f"{prefix}_{h}_{label}", [f'"{item[2]}"' for item in g[key]])
            if arr:
                lines.append(arr)
        for key, label in (
            ("cbv", "CBVResource"),
            ("srv", "TextureSRVResource"),
            ("uav", "TextureUAVResource"),
            ("srvBuf", "BufferSRVResource"),
            ("uavBuf", "BufferUAVResource"),
            ("sampler", "SamplerResource"),
            ("rtAccel", "RTAccelerationStructureResource"),
            ("rtTexture", "RTTextureResource"),
        ):
            entries = g[key]
            if not entries:
                continue
            lines.append(c_array_values("uint32_t", f"{prefix}_{h}_{label}Bindings", [e[0] for e in entries]))
            lines.append(c_array_values("uint32_t", f"{prefix}_{h}_{label}Counts", [1] * len(entries)))
            lines.append(c_array_values("uint32_t", f"{prefix}_{h}_{label}Spaces", [e[1] for e in entries]))

        lines.append(f"static const uint32_t {prefix}_{h}_size = {len(blob['data'])};")
        lines.append(f"static const unsigned char {prefix}_{h}_data[] = {{")
        data = blob["data"]
        for off in range(0, len(data), 16):
            lines.append("    " + ",".join(f"0x{b:02x}" for b in data[off : off + 16]) + ",")
        lines.append("};")
        lines.append("")

    if axes:
        lines.append("#if defined(_MSC_VER)")
        lines.append("#pragma warning(push)")
        lines.append("#pragma warning(disable: 4201)")
        lines.append("#endif")
    lines.append(f"typedef union {key_type} {{")
    if axes:
        lines.append("    struct {")
        for axis in axes:
            lines.append(f"        uint32_t {axis['define']} : 1;")
        lines.append("    };")
    lines.append("    uint32_t index;")
    lines.append(f"}} {key_type};")
    if axes:
        lines.append("#if defined(_MSC_VER)")
        lines.append("#pragma warning(pop)")
        lines.append("#endif")
    lines.append("")

    lines.append(f"typedef struct {info_type} {{")
    for field in (
        "blobSize", "blobData",
        "numConstantBuffers", "constantBufferNames", "constantBufferBindings", "constantBufferCounts", "constantBufferSpaces",
        "numSRVTextures", "srvTextureNames", "srvTextureBindings", "srvTextureCounts", "srvTextureSpaces",
        "numUAVTextures", "uavTextureNames", "uavTextureBindings", "uavTextureCounts", "uavTextureSpaces",
        "numSRVBuffers", "srvBufferNames", "srvBufferBindings", "srvBufferCounts", "srvBufferSpaces",
        "numUAVBuffers", "uavBufferNames", "uavBufferBindings", "uavBufferCounts", "uavBufferSpaces",
        "numSamplers", "samplerNames", "samplerBindings", "samplerCounts", "samplerSpaces",
        "numRTAccelerationStructures", "rtAccelerationStructureNames", "rtAccelerationStructureBindings", "rtAccelerationStructureCounts", "rtAccelerationStructureSpaces",
        "numRTTextures", "rtTextureNames", "rtTextureBindings", "rtTextureCounts", "rtTextureSpaces",
    ):
        lines.append(f"    {'const uint32_t' if field.startswith(('num', 'blobSize')) else ('const unsigned char*' if field == 'blobData' else ('const char**' if field.endswith('Names') else 'const uint32_t*'))} {field};")
    lines.append(f"}} {info_type};")
    lines.append("")

    table_size = 1 << len(axes)
    lines.append(f"static const uint32_t {prefix}_IndirectionTable[{table_size}] = {{")
    for key_idx, blob_idx in enumerate(blobs["indirection"]):
        lines.append(f"    {blob_idx}, // key 0x{key_idx:x}")
    lines.append("};")
    lines.append("")

    lines.append(f"static const {info_type} {prefix}_PermutationInfo[{len(blobs['unique'])}] = {{")
    for blob in blobs["unique"]:
        h = blob["hash"]
        g = blob["reflection"]
        fields = [f"{prefix}_{h}_size", f"{prefix}_{h}_data"]
        for key, label in (
            ("cbv", "CBVResource"),
            ("srv", "TextureSRVResource"),
            ("uav", "TextureUAVResource"),
            ("srvBuf", "BufferSRVResource"),
            ("uavBuf", "BufferUAVResource"),
            ("sampler", "SamplerResource"),
            ("rtAccel", "RTAccelerationStructureResource"),
            ("rtTexture", "RTTextureResource"),
        ):
            entries = g[key]
            if entries:
                fields.append(str(len(entries)))
                for suffix_name in ("Names", "Bindings", "Counts", "Spaces"):
                    fields.append(f"{prefix}_{h}_{label}{suffix_name}")
            else:
                fields.extend(["0", "0", "0", "0", "0"])
        lines.append("    { " + ", ".join(fields) + " },")
    lines.append("};")
    lines.append("")
    path.write_text("\n".join(lines), encoding="utf-8", newline="\n")


def compile_pass(glslc: str, root: Path, entry: dict, output_dir: Path, fp16: bool):
    axes = entry.get("axes", [])
    fixed = entry.get("defines", {})
    source = root / entry["source"]
    if not source.is_file():
        raise FileNotFoundError(source)
    include_dirs = [root / inc for inc in entry.get(
        "includes", ["include/gpu", "include/gpu/fsr3upscaler", "include/gpu/fsr1", "include/gpu/spd", "include/gpu/fsr2"])]

    base_cmd = [
        glslc,
        "-fshader-stage=" + entry.get("stage", "comp"),
        "--target-env=" + entry.get("target_env", "vulkan1.1"),
        "-DFFX_GPU=1", "-DFFXM_GPU=1",
        "-DFFX_GLSL=1", "-DFFXM_GLSL=1",
        "-DFFXM_SPD_NO_WAVE_OPERATIONS=1", "-DFFX_SPD_NO_WAVE_OPERATIONS=1",
    ]
    if fp16 is True:
        base_cmd += ["-DFFX_HALF=1", "-DFFXM_HALF=1"]
    elif fp16 is False:
        base_cmd += ["-DFFX_HALF=0", "-DFFXM_HALF=0"]
    for k, v in fixed.items():
        base_cmd.append(f"-D{k}={v}")
    for inc in include_dirs:
        base_cmd += ["-I", str(inc)]

    use_opt = bool(entry.get("optimize", False))

    def _compile_one(key_index: int):
        cmd_base = list(base_cmd)
        for bit, axis in enumerate(axes):
            cmd_base.append(f"-D{axis['define']}={(key_index >> bit) & 1}")
        with tempfile.TemporaryDirectory(prefix="ffxm_spv_") as tmp:
            spv_path = Path(tmp) / "out.spv"
            spv_opt_path = Path(tmp) / "out_opt.spv"
            # 1) Compile unoptimized once to capture human-readable OpName reflection metadata
            res = subprocess.run(cmd_base + ["-c", str(source), "-o", str(spv_path)], capture_output=True, text=True)
            if res.returncode != 0:
                raise RuntimeError(f"glslc failed for {entry['name']} key=0x{key_index:x}:\n{res.stdout}\n{res.stderr}")
            ref_data = spv_path.read_bytes()
            ref_groups = reflect(ref_data)

            if not use_opt:
                digest = hashlib.md5(ref_data).hexdigest()
                return key_index, digest, ref_data, ref_groups

            name_by_slot = {}
            for gname, items in ref_groups.items():
                for binding, dset, name in items:
                    name_by_slot[(gname, dset, binding)] = name

            # 2) Compile with -O (spirv-opt) for passes empirically proven faster on Adreno 7xx.
            #    Merge OpName strings from ref_groups onto the live bindings surviving -O.
            res_opt = subprocess.run(cmd_base + ["-O", "-c", str(source), "-o", str(spv_opt_path)], capture_output=True, text=True)
            if res_opt.returncode != 0:
                raise RuntimeError(f"glslc -O failed for {entry['name']} key=0x{key_index:x}:\n{res_opt.stdout}\n{res_opt.stderr}")
            data = spv_opt_path.read_bytes()
            opt_groups = reflect(data)
            for gname, items in opt_groups.items():
                opt_groups[gname] = [
                    (binding, dset, name_by_slot.get((gname, dset, binding), name))
                    for (binding, dset, name) in items
                ]
            digest = hashlib.md5(data).hexdigest()
            return key_index, digest, data, opt_groups

    unique = {}
    indirection = [None] * (1 << len(axes))
    total_keys = 1 << len(axes)
    workers = min(max(os.cpu_count() or 4, 4), 16, total_keys)
    with ThreadPoolExecutor(max_workers=workers) as pool:
        for key_index, digest, data, opt_groups in pool.map(_compile_one, range(total_keys)):
            if digest not in unique:
                unique[digest] = {"hash": digest, "data": data, "reflection": opt_groups}
            indirection[key_index] = digest

    by_hash = {b["hash"]: b for b in unique.values()}
    ordered = [by_hash[h] for h in dict.fromkeys(indirection)]
    index_of = {b["hash"]: i for i, b in enumerate(ordered)}
    blob_set = {
        "unique": ordered,
        "indirection": [index_of[h] for h in indirection],
    }
    suffix = "" if (fp16 or not entry.get("fp32_fallback")) else "_fp32"
    out = output_dir / f"{entry['name']}{suffix}_permutations.h"
    write_header(out, entry["name"], axes, blob_set, suffix)
    return out, len(ordered), len(indirection)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--glslc", default=os.environ.get("FFXM_GLSLC", "glslc"))
    parser.add_argument("--manifest", default=str(Path(__file__).with_name("shader_manifest.json")))
    parser.add_argument("--root", default=str(Path(__file__).resolve().parent.parent))
    parser.add_argument("--output-dir", default=str(Path(__file__).resolve().parent.parent /
                                                    "src/backends/shared/blob_accessors/prebuilt_shaders"))
    parser.add_argument("--only", nargs="*", default=None, help="Limit compilation to these pass names")
    parser.add_argument("--fp32", action="store_true", help="Also emit fp32 fallback permutation headers")
    args = parser.parse_args()

    root = Path(args.root)
    output_dir = Path(args.output_dir)
    output_dir.mkdir(parents=True, exist_ok=True)
    manifest = json.loads(Path(args.manifest).read_text(encoding="utf-8"))
    selected = set(args.only) if args.only else None

    for entry in manifest["passes"]:
        if selected and entry["name"] not in selected:
            continue
        if "fp16" in entry and not entry.get("fp32_fallback"):
            modes = [True if entry["fp16"] else False]
        elif args.fp32 or entry.get("fp32_fallback"):
            modes = [True, False]
        else:
            modes = [True]
        for fp16 in modes:
            out, unique_count, total = compile_pass(args.glslc, root, entry, output_dir, fp16)
            print(f"{out.name}: {unique_count} unique / {total} permutations")
    return 0


if __name__ == "__main__":
    sys.exit(main())
