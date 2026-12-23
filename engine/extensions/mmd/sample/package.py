"""Build the local Windows stage from selected files, without walking the asset tree."""
from pathlib import Path, PurePosixPath
import argparse
import hashlib
import os
import shutil
import struct
import zipfile


def pmx_textures(model):
    """Read through PMX 2.x vertex records to the texture table."""
    with model.open("rb") as stream:
        def u32():
            return struct.unpack("<I", stream.read(4))[0]

        if stream.read(4) != b"PMX ":
            raise ValueError(model)
        stream.read(4)
        flags = stream.read(stream.read(1)[0])
        encoding = "utf-8" if flags[0] else "utf-16-le"

        def string():
            size = u32()
            if size > 4_194_304:
                raise ValueError("invalid PMX string length")
            return stream.read(size).decode(encoding)

        for _ in range(4):
            string()
        bone = flags[5]
        weights = (bone, bone*2+4, bone*4+16, bone*2+40, bone*4+16)
        for _ in range(u32()):
            stream.seek(32+16*flags[1], 1)
            deform = stream.read(1)[0]
            stream.seek(weights[deform]+4, 1)
        stream.seek(u32()*flags[2], 1)
        for _ in range(u32()):
            name = string().replace("\\", "/")
            if not name:
                continue
            path = Path(name)
            if path.anchor or ".." in path.parts or ":" in name:
                raise ValueError(f"non-local PMX texture: {name}")
            source = model.parent/path
            if not source.is_file():
                # Unused sphere maps are optional. The actual live player checks all drawn textures.
                print("Missing optional texture:", path)
                continue
            source.resolve().relative_to(model.parent.resolve())
            if source.suffix.lower() not in {".png", ".bmp", ".jpg", ".jpeg", ".tga", ".dds", ".sph", ".spa"}:
                raise ValueError(f"unexpected texture type: {name}")
            yield source


def main():
    parser = argparse.ArgumentParser()
    build = Path("out/build/editor")
    preset = Path("out/build/mingw-debug")
    if not (build/"shinkou_mmd_live.exe").is_file() and (preset/"shinkou_mmd_live.exe").is_file():
        build = preset
    parser.add_argument("--build", type=Path, default=build)
    parser.add_argument("--assets", type=Path, default=Path("D:/Assets"))
    parser.add_argument("--solo", type=Path, default=Path.home()/"Desktop/review")
    parser.add_argument("--sdk", type=Path, default=Path("out/ngx-sdk"))
    parser.add_argument("--crt", type=Path)
    parser.add_argument("--output", type=Path, required=True)
    args = parser.parse_args()
    assets, build, dest = args.assets, args.build, args.output
    files = {}

    def add(source, name):
        if not source.is_file():
            raise FileNotFoundError(source)
        path = PurePosixPath(name)
        if path.is_absolute() or ".." in path.parts or ":" in str(path):
            raise ValueError(name)
        key = str(path).casefold()
        if key in files and not source.samefile(files[key][0]):
            raise ValueError("conflicting archive entry: "+key)
        files[key] = source, str(path)

    for name in ("shinkou_mmd_live.exe", "ShinkouDlss.dll"):
        add(build/name, name)
    runtime = args.sdk/"lib/Windows_x86_64/rel/nvngx_dlss.dll"
    if hashlib.sha256(runtime.read_bytes()).digest() != hashlib.sha256((build/runtime.name).read_bytes()).digest():
        raise ValueError("The tested NVIDIA DLL must match the SDK release build.")
    add(runtime, runtime.name)
    add(args.sdk/"LICENSE.txt", "Credits/NVIDIA-RTX.txt")
    crt = args.crt
    if not crt:
        paths = list(Path(os.environ["ProgramFiles"]).glob(
            "Microsoft Visual Studio/*/*/VC/Redist/MSVC/*/x64/Microsoft.VC*.CRT"))
        crt = max((p for p in paths if (p/"vcruntime140_1.dll").exists()),
                  key=lambda p: tuple(map(int, p.parents[1].name.split("."))))
    for name in ("vcruntime140.dll", "vcruntime140_1.dll", "msvcp140.dll"):
        add(crt/name, name)
    for dep in ("imgui", "miniz", "miniaudio", "spdlog", "lz4", "entt", "ufbx", "pugixml", "json"):
        for entry in (build/"pinned-src"/dep).glob("LICENSE*"):
            if entry.is_file():
                add(entry, f"Credits/{dep}-{entry.name}")
            elif entry.is_dir():
                for license_file in entry.iterdir():
                    if license_file.is_file():
                        add(license_file, f"Credits/{dep}/{entry.name}/{license_file.name}")
    for path in ("动作文件/HUTAO/胡桃.pmx", "流萤/星穹铁道—流萤·春日手信/星穹铁道—流萤·春日手信.pmx",
                 "遐蝶/星穹铁道—遐蝶3.pmx", "动作文件/MIKU/model.pmx"):
        model = assets/path
        add(model, "Assets/"+path)
        for texture in pmx_textures(model):
            add(texture, "Assets/"+texture.relative_to(assets).as_posix())
        for note in ("readme.txt", "readme【一定要看】.txt", "使用规则.txt"):
            if (model.parent/note).is_file():
                add(model.parent/note, "Credits/"+model.stem+"-"+note)
    dance = "动作文件/Everybody (T7L's Edit)/"
    for name in ("camera.vmd", "left.vmd", "middle.vmd", "right.vmd", "everybody.wav"):
        add(assets/dance/name, "Assets/"+dance+name)
    add(assets/dance/"readme.txt", "Credits/Everybody-Temporal7Lizardo.txt")
    for name in ("camera.vmd", "motion.vmd"):
        add(args.solo/name, "review/"+name)
    if (args.solo/"motion.wav").is_file():
        add(args.solo/"motion.wav", "review/motion.wav")
    total = sum(src.stat().st_size for src, _ in files.values())
    if total > 2**31 or len(files) > 4096:
        raise ValueError("Archive exceeds portable launcher limits")
    dest.parent.mkdir(parents=True, exist_ok=True)
    if dest.exists():
        raise FileExistsError(dest)
    with dest.open("xb") as out, (build/"shinkou_stage_bundle.exe").open("rb") as launcher:
        shutil.copyfileobj(launcher, out)
    try:
        with zipfile.ZipFile(dest, "a", compression=zipfile.ZIP_DEFLATED, compresslevel=3) as archive:
            for source, name in sorted(files.values(), key=lambda item: item[1]):
                mode = zipfile.ZIP_STORED if source.suffix.lower() in (".png", ".jpg", ".jpeg") else zipfile.ZIP_DEFLATED
                archive.write(source, name, compress_type=mode)
            archive.writestr("Credits/Stage.txt", (
                "Shinkou Stage | Local test build\n"
                "Everybody VMD edit by Temporal7Lizardo (Temporal-Lizardo).\n"
                "This software contains source code provided by NVIDIA Corporation.\n"
                "See included credits and model terms before use. Not for redistribution.\n"))
        with zipfile.ZipFile(dest) as archive:
            bad = archive.testzip()
            if bad:
                raise ValueError("CRC failure: "+bad)
    except BaseException:
        dest.unlink(missing_ok=True)
        raise
    print(f"Bundle: {dest} ({dest.stat().st_size/2**20:.1f} MiB), {len(files)+1} files, {total/2**20:.1f} MiB temporary")


if __name__ == "__main__":
    main()
