"""Compile the Vulkan GS raster shaders into the .inc arrays gs_vk.cpp includes.

Run from the repository root:  python ps2xRuntime/src/lib/gs/build_shaders.py
"""
import struct
import subprocess
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[3]
GLSLANG = ROOT / "third_party" / "glslang" / "glslang.exe"

# source, defines, spv output, inc output, array name
SHADERS = [
    ("gs_vk_rast.vert", [], "gs_vk_rast.vert.spv", "gs_vk_rast_vert.inc", "kGsVkRastVert"),
    ("gs_vk_rast.frag", [], "gs_vk_rast.frag.spv", "gs_vk_rast_frag.inc", "kGsVkRastFrag"),
    ("gs_vk_rast.frag", ["GS_EARLY"], "gs_vk_rast_early.frag.spv", "gs_vk_rast_frag_early.inc", "kGsVkRastFragEarly"),
    ("gs_vk_rast_color.frag", [], "gs_vk_rast_color.frag.spv", "gs_vk_rast_color.inc", "kGsVkRastColor"),
    ("gs_vk_rast_color.frag", ["GS_EARLY"], "gs_vk_rast_color_early.frag.spv", "gs_vk_rast_color_early.inc",
     "kGsVkRastColorEarly"),
    ("gs_vk_present.frag", [], "gs_vk_present.frag.spv", "gs_vk_present_frag.inc", "kGsVkPresentFrag"),
    ("gs_vk_resolve.comp", [], "gs_vk_resolve.comp.spv", "gs_vk_resolve.inc", "kGsVkResolve"),
    ("gs_vk_occlusion.comp", [], "gs_vk_occlusion.comp.spv", "gs_vk_occlusion.inc", "kGsVkOcclusion"),
]


def build(source, defines, spv, inc, name, check):
    command = [str(GLSLANG), "-V", "--target-env", "vulkan1.2", "--quiet"]
    command += [f"-D{d}" for d in defines]
    command += ["-o", str(HERE / spv), str(HERE / source)]
    result = subprocess.run(command, capture_output=True, text=True)
    if result.returncode != 0:
        print(result.stdout + result.stderr)
        return False
    data = (HERE / spv).read_bytes()
    words = struct.unpack(f"<{len(data) // 4}I", data)
    lines = [f"static const uint32_t {name}[] = {{"]
    for i in range(0, len(words), 8):
        lines.append("    " + " ".join(f"0x{w:08x}u," for w in words[i:i + 8]))
    lines.append("};")
    text = "\n".join(lines) + "\n"
    path = HERE / inc
    if check:
        same = path.read_text().replace("\r\n", "\n").strip() == text.strip()
        print(f"{inc}: {'matches' if same else 'DIFFERS'}")
        return same
    path.write_text(text, newline="\n")
    print(f"{inc}: {len(words)} words")
    return True


def main():
    check = "--check" in sys.argv
    ok = True
    for shader in SHADERS:
        ok = build(*shader, check) and ok
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
