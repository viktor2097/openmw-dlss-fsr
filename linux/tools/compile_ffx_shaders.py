#!/usr/bin/env python3
"""
Native Linux FidelityFX SDK v1.1.4 GLSL->SPIR-V shader permutation compiler
and SPIR-V reflection header generator.

Replaces Windows-only FidelityFX_SC.exe using system glslangValidator +
built-in SPIR-V binary reflection (zero external Python dependencies).
Generates the exact *_permutations.h and *_<md5>.h headers consumed by
ffx_fsr3upscaler_shaderblobs.cpp, ffx_opticalflow_shaderblobs.cpp, and
ffx_frameinterpolation_shaderblobs.cpp.
"""

import concurrent.futures
import glob
import hashlib
import itertools
import os
import shutil
import struct
import subprocess
import sys
import tempfile

# SPIR-V constants
SPV_MAGIC = 0x07230203
OP_NAME = 5
OP_TYPE_IMAGE = 25
OP_TYPE_SAMPLER = 26
OP_TYPE_SAMPLED_IMAGE = 27
OP_TYPE_ARRAY = 28
OP_TYPE_RUNTIME_ARRAY = 29
OP_TYPE_STRUCT = 30
OP_TYPE_POINTER = 32
OP_CONSTANT = 43
OP_VARIABLE = 59
OP_DECORATE = 71
OP_MEMBER_DECORATE = 72

DEC_BLOCK = 2
DEC_BUFFER_BLOCK = 3
DEC_NON_WRITABLE = 24
DEC_BINDING = 33
DEC_DESCRIPTOR_SET = 34

SC_UNIFORM_CONSTANT = 0
SC_UNIFORM = 2
SC_STORAGE_BUFFER = 12


def decode_spv_string(words):
    raw = struct.pack(f"<{len(words)}I", *words)
    nul = raw.find(b"\x00")
    if nul >= 0:
        raw = raw[:nul]
    return raw.decode("utf-8", errors="replace")


def reflect_spirv(spv_bytes):
    """Extract descriptor bindings matching SPIRV-Reflect + GLSLCompiler."""
    if len(spv_bytes) < 20 or (len(spv_bytes) % 4) != 0:
        raise RuntimeError("Invalid SPIR-V binary length")
    words = struct.unpack(f"<{len(spv_bytes) // 4}I", spv_bytes)
    if words[0] != SPV_MAGIC:
        raise RuntimeError(f"Invalid SPIR-V magic: 0x{words[0]:08x}")

    names = {}
    decorations = {}          # id -> dict(dec -> val)
    member_nonwritable = {}   # struct_id -> set(member_idx)
    struct_members = {}       # struct_id -> member_count
    types = {}                # id -> (opcode, payload)
    constants = {}            # id -> int value
    variables = []            # (type_id, var_id, storage_class)

    i = 5
    n = len(words)
    while i < n:
        wc = words[i] >> 16
        op = words[i] & 0xFFFF
        if wc == 0 or i + wc > n:
            raise RuntimeError("Malformed SPIR-V instruction")
        ops = words[i + 1 : i + wc]
        i += wc

        if op == OP_NAME and len(ops) >= 2:
            names[ops[0]] = decode_spv_string(ops[1:])
        elif op == OP_DECORATE and len(ops) >= 2:
            tid, dec = ops[0], ops[1]
            val = ops[2] if len(ops) >= 3 else True
            decorations.setdefault(tid, {})[dec] = val
        elif op == OP_MEMBER_DECORATE and len(ops) >= 3:
            if ops[2] == DEC_NON_WRITABLE:
                member_nonwritable.setdefault(ops[0], set()).add(ops[1])
        elif op == OP_TYPE_IMAGE:
            types[ops[0]] = ("image", ops[2], ops[6])  # (dim, sampled)
        elif op == OP_TYPE_SAMPLER:
            types[ops[0]] = ("sampler",)
        elif op == OP_TYPE_SAMPLED_IMAGE:
            types[ops[0]] = ("sampled_image", ops[1])
        elif op == OP_TYPE_ARRAY:
            types[ops[0]] = ("array", ops[1], ops[2])
        elif op == OP_TYPE_RUNTIME_ARRAY:
            types[ops[0]] = ("runtime_array", ops[1])
        elif op == OP_TYPE_STRUCT:
            types[ops[0]] = ("struct",)
            struct_members[ops[0]] = len(ops) - 1
        elif op == OP_TYPE_POINTER:
            types[ops[0]] = ("ptr", ops[1], ops[2])
        elif op == OP_CONSTANT and len(ops) >= 3:
            constants[ops[1]] = ops[2]
        elif op == OP_VARIABLE and len(ops) >= 3:
            variables.append((ops[0], ops[1], ops[2]))

    cbvs = []
    srv_textures = []
    uav_textures = []
    srv_buffers = []
    uav_buffers = []
    samplers = []

    for ptr_type_id, var_id, sc in variables:
        if sc not in (SC_UNIFORM_CONSTANT, SC_UNIFORM, SC_STORAGE_BUFFER):
            continue
        vdec = decorations.get(var_id, {})
        if DEC_BINDING not in vdec:
            continue
        binding = int(vdec[DEC_BINDING])
        desc_set = int(vdec.get(DEC_DESCRIPTOR_SET, 0))

        ptr_t = types.get(ptr_type_id)
        if not ptr_t or ptr_t[0] != "ptr":
            continue
        cur_tid = ptr_t[2]
        count = 1
        while cur_tid in types and types[cur_tid][0] in ("array", "runtime_array"):
            arr = types[cur_tid]
            if arr[0] == "array":
                count *= int(constants.get(arr[2], 1))
                cur_tid = arr[1]
            else:
                count = 0
                cur_tid = arr[1]

        base = types.get(cur_tid)
        if not base:
            continue

        var_name = names.get(var_id, "")
        if not var_name and base[0] == "struct":
            var_name = names.get(cur_tid, "")

        entry = (var_name, binding, count, desc_set)
        kind = base[0]
        if kind == "sampler":
            samplers.append(entry)
        elif kind == "image":
            sampled = base[2]
            if sampled == 1:
                srv_textures.append(entry)
            elif sampled == 2:
                uav_textures.append(entry)
            else:
                raise RuntimeError(f"Unsupported image sampled={sampled} on {var_name}")
        elif kind == "struct":
            sdec = decorations.get(cur_tid, {})
            is_ssbo = (sc == SC_STORAGE_BUFFER) or (DEC_BUFFER_BLOCK in sdec)
            if is_ssbo:
                num_m = struct_members.get(cur_tid, 0)
                all_ro = (DEC_NON_WRITABLE in vdec) or (
                    num_m > 0 and len(member_nonwritable.get(cur_tid, set())) == num_m
                )
                if all_ro:
                    srv_buffers.append(entry)
                else:
                    uav_buffers.append(entry)
            else:
                cbvs.append(entry)
        else:
            raise RuntimeError(f"Unsupported descriptor kind '{kind}' on {var_name}")

    # Deterministic ordering by (set, binding)
    for lst in (cbvs, srv_textures, uav_textures, srv_buffers, uav_buffers, samplers):
        lst.sort(key=lambda x: (x[3], x[1]))

    return {
        "CBV": cbvs,
        "TextureSRV": srv_textures,
        "TextureUAV": uav_textures,
        "BufferSRV": srv_buffers,
        "BufferUAV": uav_buffers,
        "Sampler": samplers,
        "RTAccelerationStructure": [],
    }


def write_binary_header(out_dir, perm_name, spv_bytes, refl):
    path = os.path.join(out_dir, f"{perm_name}.h")
    lines = [
        f"// {perm_name}.h",
        "// Auto generated by compile_ffx_shaders.py",
        "",
    ]

    for rtype in (
        "CBV",
        "TextureSRV",
        "TextureUAV",
        "BufferSRV",
        "BufferUAV",
        "Sampler",
        "RTAccelerationStructure",
    ):
        items = refl[rtype]
        if not items:
            continue
        names_s = ", ".join(f'"{x[0]}"' for x in items)
        binds_s = ", ".join(str(x[1]) for x in items)
        cnts_s = ", ".join(str(x[2]) for x in items)
        sets_s = ", ".join(str(x[3]) for x in items)
        lines.append(f"static const char* g_{perm_name}_{rtype}ResourceNames[] = {{ {names_s} }};")
        lines.append(f"static const uint32_t g_{perm_name}_{rtype}ResourceBindings[] = {{ {binds_s} }};")
        lines.append(f"static const uint32_t g_{perm_name}_{rtype}ResourceCounts[] = {{ {cnts_s} }};")
        lines.append(f"static const uint32_t g_{perm_name}_{rtype}ResourceSets[] = {{ {sets_s} }};")
        lines.append("")

    lines.append(f"static const uint32_t g_{perm_name}_size = {len(spv_bytes)};")
    lines.append("")
    lines.append(f"static const unsigned char g_{perm_name}_data[] = {{")
    for off in range(0, len(spv_bytes), 16):
        chunk = spv_bytes[off : off + 16]
        hex_row = ",".join(f"0x{b:02x}" for b in chunk)
        comma = "," if (off + 16) < len(spv_bytes) else ""
        lines.append(f"{hex_row}{comma}")
    lines.append("};")
    lines.append("")

    with open(path, "w", encoding="utf-8", newline="\n") as f:
        f.write("\n".join(lines))


def write_permutations_header(out_dir, shader_name, perm_options, unique_perms, key_to_idx):
    path = os.path.join(out_dir, f"{shader_name}_permutations.h")
    lines = []

    for perm_name, _refl in unique_perms:
        lines.append(f'#include "{perm_name}.h"')
    lines.append("")

    lines.append(f"typedef union {shader_name}_PermutationKey {{")
    lines.append("    struct {")
    for opt_name, _vals in perm_options:
        lines.append(f"        uint32_t {opt_name} : 1;")
    lines.append("    };")
    lines.append("    uint32_t index;")
    lines.append(f"}} {shader_name}_PermutationKey;")
    lines.append("")

    lines.append(f"typedef struct {shader_name}_PermutationInfo {{")
    lines.append("    const uint32_t       blobSize;")
    lines.append("    const unsigned char* blobData;")
    for field_prefix in (
        ("numConstantBuffers", "constantBuffer"),
        ("numSRVTextures", "srvTexture"),
        ("numUAVTextures", "uavTexture"),
        ("numSRVBuffers", "srvBuffer"),
        ("numUAVBuffers", "uavBuffer"),
        ("numSamplers", "sampler"),
        ("numRTAccelerationStructures", "rtAccelerationStructure"),
    ):
        num_f, base_f = field_prefix
        lines.append("")
        lines.append(f"    const uint32_t  {num_f};")
        lines.append(f"    const char**    {base_f}Names;")
        lines.append(f"    const uint32_t* {base_f}Bindings;")
        lines.append(f"    const uint32_t* {base_f}Counts;")
        lines.append(f"    const uint32_t* {base_f}Spaces;")
    lines.append(f"}} {shader_name}_PermutationInfo;")
    lines.append("")

    total = 1 << len(perm_options)
    lines.append(f"static const uint32_t g_{shader_name}_IndirectionTable[] = {{")
    for k in range(total):
        lines.append(f"    {key_to_idx.get(k, 0)},")
    lines.append("};")
    lines.append("")

    lines.append(f"static const {shader_name}_PermutationInfo g_{shader_name}_PermutationInfo[] = {{")
    for perm_name, refl in unique_perms:
        parts = [f"g_{perm_name}_size", f"g_{perm_name}_data"]
        for rtype in (
            "CBV",
            "TextureSRV",
            "TextureUAV",
            "BufferSRV",
            "BufferUAV",
            "Sampler",
            "RTAccelerationStructure",
        ):
            cnt = len(refl[rtype])
            if cnt == 0:
                parts.extend(["0", "0", "0", "0", "0"])
            else:
                parts.extend([
                    str(cnt),
                    f"g_{perm_name}_{rtype}ResourceNames",
                    f"g_{perm_name}_{rtype}ResourceBindings",
                    f"g_{perm_name}_{rtype}ResourceCounts",
                    f"g_{perm_name}_{rtype}ResourceSets",
                ])
        lines.append("    { " + ", ".join(parts) + " },")
    lines.append("};")
    lines.append("")

    with open(path, "w", encoding="utf-8", newline="\n") as f:
        f.write("\n".join(lines))


def compile_one_spv(glslang, shader_path, base_defines, include_dirs, tmp_dir, tag):
    out_spv = os.path.join(tmp_dir, f"{tag}.spv")
    cmd = [glslang, "--target-env", "vulkan1.2", "-S", "comp", "-Os"]
    for d in base_defines:
        cmd.append(f"-D{d}")
    for inc in include_dirs:
        cmd.append(f"-I{inc}")
    cmd.extend(["-o", out_spv, shader_path])
    res = subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
    if res.returncode != 0:
        raise RuntimeError(
            f"glslangValidator failed for {os.path.basename(shader_path)} ({tag}):\n"
            f"CMD: {' '.join(cmd)}\nSTDOUT: {res.stdout}\nSTDERR: {res.stderr}"
        )
    with open(out_spv, "rb") as f:
        data = f.read()
    os.remove(out_spv)
    return data


def build_shader_variants(glslang, shader_path, out_dir, base_defines, perm_options, include_dirs, variants, executor, tmp_dir):
    """
    variants: list of (suffix, ffx_half_val)
    Since Vulkan GLSL SPIR-V is identical between wave32 and wave64 (subgroup size is a pipeline flag),
    we compile each (ffx_half, permutation) once and emit all requested variant headers cleanly.
    """
    base_name = os.path.splitext(os.path.basename(shader_path))[0]

    # Group variants by ffx_half so wave32 & wave64 share the exact compiled SPIR-V
    by_half = {}
    for suffix, half_val in variants:
        by_half.setdefault(half_val, []).append(suffix)

    combos = list(itertools.product(*[vals for _name, vals in perm_options]))

    for half_val, suffixes in by_half.items():
        futures = {}
        for combo in combos:
            key = 0
            perm_defs = list(base_defines) + [f"FFX_HALF={half_val}"]
            for bit_idx, ((opt_name, _vals), val) in enumerate(zip(perm_options, combo)):
                key |= (int(val) << bit_idx)
                perm_defs.append(f"{opt_name}={val}")
            tag = f"{base_name}_h{half_val}_k{key}"
            futures[key] = executor.submit(
                compile_one_spv, glslang, shader_path, perm_defs, include_dirs, tmp_dir, tag
            )

        compiled = {}
        for key, fut in futures.items():
            spv = fut.result()
            digest = hashlib.md5(spv).hexdigest()
            compiled[key] = (digest, spv)

        # Deduplicate by MD5 hash
        hash_to_idx = {}
        unique_blobs = []  # (digest, spv, refl)
        key_to_idx = {}
        for key in sorted(compiled.keys()):
            digest, spv = compiled[key]
            if digest not in hash_to_idx:
                hash_to_idx[digest] = len(unique_blobs)
                unique_blobs.append((digest, spv, reflect_spirv(spv)))
            key_to_idx[key] = hash_to_idx[digest]

        # Emit headers for each suffix sharing this FFX_HALF (e.g. "" and "_wave64")
        for suffix in suffixes:
            sname = f"{base_name}{suffix}"
            unique_perms = []
            for digest, spv, refl in unique_blobs:
                pname = f"{sname}_{digest}"
                write_binary_header(out_dir, pname, spv, refl)
                unique_perms.append((pname, refl))
            write_permutations_header(out_dir, sname, perm_options, unique_perms, key_to_idx)

    return base_name


def main():
    if len(sys.argv) != 3:
        print(f"Usage: {sys.argv[0]} <fidelityfx_sdk_dir> <output_header_dir>", file=sys.stderr)
        sys.exit(2)

    sdk_dir = os.path.abspath(sys.argv[1])
    out_dir = os.path.abspath(sys.argv[2])
    os.makedirs(out_dir, exist_ok=True)

    marker = os.path.join(out_dir, ".ffx_shaders_v114.ok")
    if os.path.exists(marker):
        print(f"[FFX-SC] Up-to-date shader headers in {out_dir}")
        return

    glslang = shutil.which("glslangValidator")
    if not glslang:
        print("[FFX-SC] ERROR: glslangValidator not found in PATH", file=sys.stderr)
        sys.exit(1)

    gpu_dir = os.path.join(sdk_dir, "include", "FidelityFX", "gpu")
    vk_shaders = os.path.join(sdk_dir, "src", "backends", "vk", "shaders")

    all_4_variants = [("", 0), ("_wave64", 0), ("_16bit", 1), ("_wave64_16bit", 1)]
    # OpticalFlow & FrameInterpolation blob accessors include *_16bit headers too (all 4 headers must exist).
    # Note: OpticalFlow and FrameInterpolation only dispatch 32-bit tables in their blob accessors,
    # so emitting identical 32-bit tables for *_16bit avoids unused shader bloat while keeping all includes valid.
    of_fi_variants = [("", 0), ("_wave64", 0), ("_16bit", 0), ("_wave64_16bit", 0)]

    jobs = []

    # 1. FSR 3.1 Upscaler (all 10 passes)
    fsr3_base = [
        "FFX_GLSL=1",
        "FFX_GPU=1",
        "FFX_FSR3UPSCALER_OPTION_UPSAMPLE_SAMPLERS_USE_DATA_HALF=0",
        "FFX_FSR3UPSCALER_OPTION_ACCUMULATE_SAMPLERS_USE_DATA_HALF=0",
        "FFX_FSR3UPSCALER_OPTION_REPROJECT_SAMPLERS_USE_DATA_HALF=1",
        "FFX_FSR3UPSCALER_OPTION_POSTPROCESSLOCKSTATUS_SAMPLERS_USE_DATA_HALF=0",
        "FFX_FSR3UPSCALER_OPTION_UPSAMPLE_USE_LANCZOS_TYPE=2",
    ]
    fsr3_perms = [
        ("FFX_FSR3UPSCALER_OPTION_REPROJECT_USE_LANCZOS_TYPE", [0, 1]),
        ("FFX_FSR3UPSCALER_OPTION_HDR_COLOR_INPUT", [0, 1]),
        ("FFX_FSR3UPSCALER_OPTION_LOW_RESOLUTION_MOTION_VECTORS", [0, 1]),
        ("FFX_FSR3UPSCALER_OPTION_JITTERED_MOTION_VECTORS", [0, 1]),
        ("FFX_FSR3UPSCALER_OPTION_INVERTED_DEPTH", [0, 1]),
        ("FFX_FSR3UPSCALER_OPTION_APPLY_SHARPENING", [0, 1]),
    ]
    fsr3_incs = [gpu_dir, os.path.join(gpu_dir, "fsr3upscaler")]
    for sp in sorted(glob.glob(os.path.join(vk_shaders, "fsr3upscaler", "*.glsl"))):
        jobs.append((sp, fsr3_base, fsr3_perms, fsr3_incs, all_4_variants))

    # 2. Optical Flow (all 7 passes)
    of_base = ["FFX_GLSL=1", "FFX_GPU=1"]
    of_perms = [("FFX_OPTICALFLOW_OPTION_HDR_COLOR_INPUT", [0, 1])]
    of_incs = [gpu_dir, os.path.join(gpu_dir, "opticalflow")]
    of_files = [
        "ffx_opticalflow_prepare_luma_pass.glsl",
        "ffx_opticalflow_compute_luminance_pyramid_pass.glsl",
        "ffx_opticalflow_generate_scd_histogram_pass.glsl",
        "ffx_opticalflow_compute_scd_divergence_pass.glsl",
        "ffx_opticalflow_compute_optical_flow_advanced_pass_v5.glsl",
        "ffx_opticalflow_filter_optical_flow_pass_v5.glsl",
        "ffx_opticalflow_scale_optical_flow_advanced_pass_v5.glsl",
    ]
    for fn in of_files:
        jobs.append((os.path.join(vk_shaders, "opticalflow", fn), of_base, of_perms, of_incs, of_fi_variants))

    # 3. Frame Interpolation (all 11 passes)
    fi_base = [
        "FFX_GLSL=1",
        "FFX_GPU=1",
        "FFX_FRAMEINTERPOLATION_OPTION_UPSAMPLE_SAMPLERS_USE_DATA_HALF=0",
        "FFX_FRAMEINTERPOLATION_OPTION_ACCUMULATE_SAMPLERS_USE_DATA_HALF=0",
        "FFX_FRAMEINTERPOLATION_OPTION_REPROJECT_SAMPLERS_USE_DATA_HALF=1",
        "FFX_FRAMEINTERPOLATION_OPTION_POSTPROCESSLOCKSTATUS_SAMPLERS_USE_DATA_HALF=0",
        "FFX_FRAMEINTERPOLATION_OPTION_UPSAMPLE_USE_LANCZOS_TYPE=2",
    ]
    fi_perms = [
        ("FFX_FRAMEINTERPOLATION_OPTION_LOW_RES_MOTION_VECTORS", [0, 1]),
        ("FFX_FRAMEINTERPOLATION_OPTION_JITTER_MOTION_VECTORS", [0, 1]),
        ("FFX_FRAMEINTERPOLATION_OPTION_INVERTED_DEPTH", [0, 1]),
    ]
    fi_incs = [gpu_dir, os.path.join(gpu_dir, "frameinterpolation")]
    for sp in sorted(glob.glob(os.path.join(vk_shaders, "frameinterpolation", "*.glsl"))):
        jobs.append((sp, fi_base, fi_perms, fi_incs, of_fi_variants))

    workers = max(2, min(os.cpu_count() or 4, 16))
    print(f"[FFX-SC] Compiling {len(jobs)} official AMD FidelityFX v1.1.4 Vulkan passes ({workers} threads)...")
    with tempfile.TemporaryDirectory(prefix="ffx_spv_") as tmp_dir:
        with concurrent.futures.ThreadPoolExecutor(max_workers=workers) as ex:
            for sp, bdefs, perms, incs, variants in jobs:
                name = build_shader_variants(glslang, sp, out_dir, bdefs, perms, incs, variants, ex, tmp_dir)
                print(f"  [OK] {name}")

    with open(marker, "w", encoding="utf-8") as f:
        f.write("ok\n")
    print(f"[FFX-SC] Successfully generated all FidelityFX v1.1.4 Vulkan shader headers in {out_dir}")


if __name__ == "__main__":
    main()
