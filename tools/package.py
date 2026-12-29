"""Packs a Windows release: dist/kuzo-<version>-windows-x64.zip.

    python tools/package.py 0.1.0 [--build out/build] [--llvm "C:/Program Files/LLVM"]

The release holds no game code: players make it from their own disc, with the
kit (recompiler, settings, headers) and the parts of Clang that go in here.
Only the files listed here go in, plus the DLLs the program loads, and the
script stops when the program has game code compiled into it or when anything
looks like a file from the disc.
"""
import argparse, json, pathlib, re, struct, subprocess, sys, zipfile

ROOT = pathlib.Path(__file__).resolve().parents[1]
RUNTIME = ("MSVCP140.dll", "VCRUNTIME140.dll", "VCRUNTIME140_1.dll")
MAX_PROGRAM = 20_000_000  # about 5 MB without game code, over 100 MB with it


def source(build, name):
    """Where CMake has a dependency's source."""
    cache = (build / "CMakeCache.txt").read_text(encoding="utf-8", errors="replace")
    given = re.search(rf"^FETCHCONTENT_SOURCE_DIR_{name.upper()}:PATH=(.+)$", cache, re.M)
    return pathlib.Path(given.group(1)) if given else build / "_deps" / f"{name}-src"


def licenses(build):
    volk = ROOT / "third_party/volk/LICENSE.md"
    return {
        "raylib.txt": source(build, "raylib") / "LICENSE",
        "imgui.txt": source(build, "imgui") / "LICENSE.txt",
        "rlImGui.txt": source(build, "rlimgui") / "LICENSE",
        "volk.txt": volk if volk.exists() else source(build, "volk") / "LICENSE.md",
        "fmt.txt": source(build, "fmt") / "LICENSE",
        "toml11.txt": source(build, "toml11") / "LICENSE",
        "elfio.txt": source(build, "elfio") / "LICENSE.txt",
        "rabbitizer.txt": source(build, "rabbitizer") / "LICENSE",
        "libdwarf.txt": source(build, "libdwarf") / "COPYING",
    }


def clang(llvm, kit):
    """The compiler, the linker, and the few headers of Clang's own that the game's code includes."""
    tool = llvm / "bin" / "clang.exe"
    listing = subprocess.run([tool, "-M", "-std=c++20", "--target=x86_64-pc-windows-msvc", "-march=x86-64-v3", "-nostdinc++", "-nostdlibinc",
                              "-D__MM_MALLOC_H", "-DPS2X_GAME_LIBRARY", f"-I{kit / 'include'}", kit / "game_library.cpp"],
                             capture_output=True, text=True, check=True).stdout
    paths = [pathlib.Path(p.replace("\\ ", " ")) for p in re.findall(r"(?:\\ |\S)+", listing.replace("\\\n", " "))]
    root = (llvm / "lib" / "clang").resolve()
    headers = {p.resolve() for p in paths if root in p.resolve().parents}
    if not any(p.name == "immintrin.h" for p in headers):
        sys.exit("Clang's headers not found")
    found = {f"kit/bin/{name}": llvm / "bin" / name for name in ("clang.exe", "lld-link.exe")}
    found.update({"kit/lib/clang/" + p.relative_to(root).as_posix(): p for p in headers})
    return found


def imports(path):
    """The DLL names a PE file loads at start."""
    data = path.read_bytes()
    pe = struct.unpack_from("<I", data, 0x3C)[0]
    count, optional = struct.unpack_from("<H", data, pe + 6)[0], struct.unpack_from("<H", data, pe + 20)[0]
    table = struct.unpack_from("<I", data, pe + 24 + 112 + 8)[0]
    sections = [struct.unpack_from("<IIII", data, pe + 24 + optional + i * 40 + 8) for i in range(count)]

    def at(address):
        for size, start, raw_size, raw in sections:
            if start <= address < start + max(size, raw_size):
                return raw + address - start
        raise ValueError(f"{path.name}: bad address {address:#x}")

    names, entry = [], at(table) if table else None
    while entry is not None:
        name = struct.unpack_from("<I", data, entry + 12)[0]
        if not name:
            break
        start = at(name)
        names.append(data[start:data.index(b"\0", start)].decode())
        entry += 20
    return names


def dlls(exe, build):
    ffmpeg = build / "ThirdParty" / "ffmpeg-prefix" / "src" / "ffmpeg_external" / "bin"
    here = {p.name.lower(): p for folder in (ffmpeg, exe.parent) if folder.exists() for p in folder.glob("*.dll")}
    found, queue = {}, [exe]
    while queue:
        for name in imports(queue.pop()):
            path = here.get(name.lower())
            if path and path.name not in found:
                found[path.name] = path
                queue.append(path)
    vs = sorted(pathlib.Path("C:/Program Files/Microsoft Visual Studio").glob("*/*/VC/Redist/MSVC/*/x64/Microsoft.VC*.CRT"))
    for name in RUNTIME:
        path = next((folder / name for folder in reversed(vs) if (folder / name).exists()), None)
        if not path:
            sys.exit(f"{name} not found: install the C++ redistributables of Visual Studio")
        found[name] = path
    return found


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("version", help="like 0.1.0")
    parser.add_argument("--build", type=pathlib.Path, default=ROOT / "out" / "build", help="CMake's build folder")
    parser.add_argument("--llvm", type=pathlib.Path, default=pathlib.Path("C:/Program Files/LLVM"))
    options = parser.parse_args()
    build = options.build.resolve()
    exe = build / "ps2xRuntime" / "Release" / "ps2EntryRunner.exe"
    kit = exe.parent / "kit"
    if exe.stat().st_size > MAX_PROGRAM:
        sys.exit(f"{exe} has game code compiled into it. It can't be released: build from a clean checkout.")
    manifest = json.loads((ROOT / "recomplauncher.json").read_text(encoding="utf-8"))

    files = {"kuzo.exe": exe, "recomplauncher.json": ROOT / "recomplauncher.json",
             "README.md": ROOT / "docs" / "PLAYERS.md", "LICENSE.md": ROOT / "LICENSE", **dlls(exe, build)}
    files.update({f"kit/{p.relative_to(kit).as_posix()}": p for p in kit.rglob("*") if p.is_file()})
    files.update(clang(options.llvm.resolve(), kit))
    files.update({f"licenses/{name}": path for name, path in licenses(build).items()})
    files.update({f"licenses/{p.name}": p for p in (ROOT / "docs" / "licenses").glob("*.txt")})
    missing = [f"{name} ({path})" for name, path in files.items() if not path.is_file()]
    if missing:
        sys.exit("Missing: " + ", ".join(missing))
    if not set(manifest["start"]["program"]) & set(files):
        sys.exit("recomplauncher.json starts a program that isn't in the package")
    for name in files:
        if pathlib.Path(name).suffix.lower() in (".iso", ".elf", ".irx", ".wad", ".pss", ".vag", ".img", ".40", ".bin") or name.upper().startswith("SCUS"):
            sys.exit(f"{name} looks like a file from the disc. It can't be released.")

    target = ROOT / "dist" / f"kuzo-{options.version}-windows-x64.zip"
    target.parent.mkdir(exist_ok=True)
    with zipfile.ZipFile(target, "w", zipfile.ZIP_DEFLATED, compresslevel=9) as archive:
        for name, path in sorted(files.items()):
            archive.write(path, name)
    print(f"{target} ({target.stat().st_size / 1e6:.1f} MB)")
    for name in sorted(files):
        print("  " + name)


if __name__ == "__main__":
    main()
