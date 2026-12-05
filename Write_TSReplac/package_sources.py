"""Package corresponding FFmpeg/OpenH264/nv-codec-headers/AMF header/libvpl sources and the plugin rebuild sources."""
import argparse
import subprocess
import zipfile
from pathlib import Path


def newest_source(root):
    directories = [p for p in root.iterdir() if p.is_dir()]
    if not directories:
        raise RuntimeError(f"No source directory under {root}")
    return max(directories, key=lambda p: p.stat().st_mtime)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--vcpkg-root", required=True, type=Path)
    parser.add_argument("--ffmpeg-source", type=Path)
    parser.add_argument("--openh264-source", type=Path)
    parser.add_argument("--ffnvcodec-source", type=Path)
    parser.add_argument("--amf-source", type=Path)
    parser.add_argument("--libvpl-source", type=Path)
    parser.add_argument("--output", required=True, type=Path)
    args = parser.parse_args()
    repo = Path(__file__).resolve().parent.parent
    ffmpeg = args.ffmpeg_source or newest_source(args.vcpkg_root / "buildtrees/ffmpeg/src")
    openh264 = args.openh264_source or newest_source(args.vcpkg_root / "buildtrees/openh264/src")
    ffnvcodec = args.ffnvcodec_source or newest_source(args.vcpkg_root / "buildtrees/ffnvcodec/src")
    amf = args.amf_source or newest_source(args.vcpkg_root / "buildtrees/amd-amf/src")
    libvpl = args.libvpl_source or newest_source(args.vcpkg_root / "buildtrees/libvpl/src")
    args.output.parent.mkdir(parents=True, exist_ok=True)
    tracked = subprocess.check_output(["git", "ls-files", "--cached", "--others", "--exclude-standard", "-z"], cwd=repo).split(b"\0")
    revision = subprocess.check_output(["git", "rev-parse", "HEAD"], cwd=args.vcpkg_root).decode().strip()
    with zipfile.ZipFile(args.output, "w", zipfile.ZIP_DEFLATED, compresslevel=6) as archive:
        for value in tracked:
            if not value:
                continue
            relative = value.decode("utf-8")
            path = repo / relative
            if path.is_file():
                archive.write(path, "tsreplace/" + relative)
        for path, name in ((ffmpeg, "ffmpeg"), (openh264, "openh264"), (ffnvcodec, "ffnvcodec"), (amf, "amd-amf"), (libvpl, "libvpl")):
            if path.is_file():
                archive.write(path, "third-party/" + path.name)
            else:
                for source in path.rglob("*"):
                    if source.is_file() and ".git" not in source.parts:
                        archive.write(source, f"third-party/{name}/" + source.relative_to(path).as_posix())
        for name in ("ffmpeg", "openh264", "ffnvcodec", "amd-amf", "libvpl", "ffmpeg-bin2c"):
            port = args.vcpkg_root / "ports" / name
            for source in port.rglob("*"):
                if source.is_file():
                    archive.write(source, f"vcpkg-overlays/{name}/" + source.relative_to(port).as_posix())
        archive.writestr("REBUILD.txt", f"""Corresponding sources for Write_TSReplac with static FFmpeg/OpenH264.
The application/plugin sources are under tsreplace/. See Write_TSReplac/README.md.
The plugin source code is MIT; FFmpeg is LGPL-2.1-or-later; OpenH264 is BSD-2-Clause.
The nv-codec-headers used for NVENC, the AMF headers and the oneVPL dispatcher (libvpl) used for QSV
are MIT; the GPU drivers and the Intel QSV runtime are not included.
Vendored darkmodelib is MPL-2.0 with MIT portions; its source, local changes and
license notices are under tsreplace/Write_TSReplac/third_party/darkmodelib/.
FFmpeg was built without GPL/nonfree/x264. Source license texts are included.
The ffmpeg/ tree, when supplied, already contains the vcpkg source patches.
An OpenH264 tar.gz, when supplied, is the original v2.6.0 source; its meson patch is
under vcpkg-overlays/openh264/. The test data in that archive is not linked.

Build environment: Windows, MSVC C++17, Windows SDK, CMake, vcpkg.
vcpkg base revision used for this build: {revision}
The included overlay ports capture the actual FFmpeg/OpenH264 port files used.

Rebuild the static dependencies using these overlays, for example:
vcpkg install ffmpeg[core,avcodec,avformat,avfilter,swscale,openh264,nvcodec,amf,qsv]:x64-windows-static --overlay-ports=<this directory>/vcpkg-overlays --x-install-root=<tsreplace checkout>/work/vcpkg-installed
Then run from tsreplace/:
  ./Write_TSReplac/build.ps1 -Architecture x64
To rebuild only the standalone static CLI: ./build-cli.ps1 -Architecture x64
An alternative FFmpeg installation can be supplied using -FFmpegRoot.
Full plugin source is supplied so you can modify FFmpeg and rebuild/relink TSReplacHost.exe.
The Host statically links both the tsreplace core and FFmpeg; no tsreplace.exe or FFmpeg DLLs are required.
""")
    print(args.output, args.output.stat().st_size, "bytes")


if __name__ == "__main__":
    main()
