"""Packs a Windows release: dist/kuzo-<version>-windows-x64.zip.

    python tools/package.py 0.1.0 [--exe <built program>]

The program needs game code recompiled from your own disc (see README, "Build
it"). Only the files listed here go in, plus the DLLs the program loads, and
the script stops when anything looks like a file from the disc.
"""
import argparse, json, pathlib, struct, sys, zipfile

ROOT = pathlib.Path(__file__).resolve().parents[1]
BUILD = ROOT / "out" / "build"
RELEASE = BUILD / "ps2xRuntime" / "Release"
FFMPEG = BUILD / "ThirdParty" / "ffmpeg-prefix" / "src" / "ffmpeg_external"
RUNTIME = ("MSVCP140.dll", "VCRUNTIME140.dll", "VCRUNTIME140_1.dll")
LICENSES = {
    "raylib.txt": BUILD / "_deps/raylib-src/LICENSE",
    "imgui.txt": BUILD / "_deps/imgui-src/LICENSE.txt",
    "rlImGui.txt": BUILD / "_deps/rlimgui-src/LICENSE",
    "volk.txt": next((p for p in (ROOT / "third_party/volk/LICENSE.md", BUILD / "_deps/volk-src/LICENSE.md") if p.exists()), ROOT / "volk"),
}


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


def dlls(exe):
    here = {p.name.lower(): p for folder in (FFMPEG / "bin", exe.parent) if folder.exists() for p in folder.glob("*.dll")}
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
    parser.add_argument("--exe", type=pathlib.Path, default=RELEASE / "ps2EntryRunner.exe")
    options = parser.parse_args()
    manifest = json.loads((ROOT / "recomplauncher.json").read_text(encoding="utf-8"))

    files = {"kuzo.exe": options.exe, "recomplauncher.json": ROOT / "recomplauncher.json",
             "README.md": ROOT / "docs" / "PLAYERS.md", "LICENSE.md": ROOT / "LICENSE", **dlls(options.exe)}
    files.update({f"licenses/{name}": path for name, path in LICENSES.items()})
    files.update({f"licenses/{p.name}": p for p in (ROOT / "docs" / "licenses").glob("*.txt")})
    missing = [f"{name} ({path})" for name, path in files.items() if not path.is_file()]
    if missing:
        sys.exit("Missing: " + ", ".join(missing))
    if not set(manifest["start"]["program"]) & set(files):
        sys.exit("recomplauncher.json starts a program that isn't in the package")
    for name in files:
        if pathlib.Path(name).suffix.lower() in (".iso", ".elf", ".irx", ".wad", ".pss", ".vag", ".img", ".40") or name.upper().startswith("SCUS"):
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
