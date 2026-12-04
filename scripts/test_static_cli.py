"""Check PE imports and run the standalone CLI in an EXE-only, restricted-PATH directory."""
import argparse
import os
import shutil
import struct
import subprocess
import sys
from pathlib import Path


def imports(path):
    data = path.read_bytes()
    u16 = lambda offset: struct.unpack_from("<H", data, offset)[0]
    u32 = lambda offset: struct.unpack_from("<I", data, offset)[0]
    pe = u32(0x3C)
    assert data[:2] == b"MZ" and data[pe:pe + 4] == b"PE\0\0", "not a Windows executable"
    optional = pe + 24
    magic = u16(optional)
    assert magic in (0x10B, 0x20B)
    directories = optional + (96 if magic == 0x10B else 112)
    image_base = u32(optional + 28) if magic == 0x10B else struct.unpack_from("<Q", data, optional + 24)[0]
    sections = pe + 24 + u16(pe + 20)

    def offset(rva):
        for i in range(u16(pe + 6)):
            section = sections + i * 40
            size, address, raw_size, raw = struct.unpack_from("<IIII", data, section + 8)
            if address <= rva < address + max(size, raw_size):
                return raw + rva - address
        if rva < u32(optional + 60): return rva
        raise AssertionError(f"invalid import RVA {rva:#x}")

    def name(rva):
        start = offset(rva)
        return data[start:data.index(b"\0", start)].decode("ascii").lower()

    result = set()
    for index, size in ((1, 20), (13, 32)):
        rva = u32(directories + index * 8)
        if not rva: continue
        entry = offset(rva)
        while any(data[entry:entry + size]):
            if index == 1:
                result.add(name(u32(entry + 12)))
            else:
                address = u32(entry + 4)
                result.add(name(address if u32(entry) & 1 else address - image_base))
            entry += size
    return result


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--tsreplace", type=Path, required=True)
    parser.add_argument("--ffmpeg", type=Path, help="Optional fixture generator for EOF and replacement regression tests")
    parser.add_argument("--work-dir", type=Path, default=Path("work/static-cli-test"))
    args = parser.parse_args()
    dependencies = imports(args.tsreplace)
    forbidden = ("avcodec", "avformat", "avfilter", "avutil", "avdevice", "swresample", "swscale", "openh264", "vcruntime", "msvcp", "ucrtbased")
    assert not any(name.startswith(forbidden) for name in dependencies), dependencies
    runtime = args.work_dir.resolve() / f"EXE only 空白 日本語 {os.getpid()}"
    runtime.mkdir(parents=True, exist_ok=False)
    executable = runtime / "tsreplace.exe"
    shutil.copy2(args.tsreplace, executable)
    env = os.environ.copy()
    windows = Path(env.get("SystemRoot", r"C:\Windows"))
    env["PATH"] = str(windows / "System32") + os.pathsep + str(windows)
    for option in ("--version", "--help", "--check-avcodec-dll", "--check-avversion", "--check-formats"):
        result = subprocess.run([str(executable), option], cwd=runtime, env=env, capture_output=True, timeout=20)
        assert result.returncode == 0, (option, result.stderr.decode(errors="replace"))
        if option == "--check-avcodec-dll": assert result.stdout.strip() == b"yes"
        if option == "--check-avversion": assert b"ffmpeg" in result.stdout.lower()
        if option == "--check-formats": assert b"mpegts" in result.stdout.lower()
    assert not list(runtime.glob("*.dll"))
    print("PASS static imports:", ", ".join(sorted(dependencies)), flush=True)
    print("PASS EXE-only directory with restricted PATH: version/help/FFmpeg availability/versions/formats", flush=True)
    if args.ffmpeg:
        from test_internal_encoder_eof import run, video_pts, audio_packets
        ffmpeg = args.ffmpeg.resolve()
        fixture_dir = args.work_dir.resolve() / "eof"
        result = subprocess.run([sys.executable, str(Path(__file__).with_name("test_internal_encoder_eof.py")),
                                 "--tsreplace", str(executable), "--ffmpeg", str(ffmpeg), "--work-dir", str(fixture_dir)],
                                env=env, capture_output=True, timeout=100)
        assert result.returncode == 0, result.stderr.decode(errors="replace")
        print(result.stdout.decode(errors="replace"), end="", flush=True)
        source = fixture_dir / "input.ts"
        replacement = fixture_dir / "replacement.ts"
        run([ffmpeg, "-v", "error", "-y", "-copyts", "-i", source, "-map", "0:v:0", "-an",
             "-c:v", "libx264", "-preset", "veryfast", "-crf", "28", "-g", "30", "-f", "mpegts", replacement])
        output = fixture_dir / "preencoded-output.ts"
        run([executable, "-i", source, "-r", replacement, "--drain-replace", "-o", output], env=env, timeout=40)
        assert video_pts(ffmpeg, output) == video_pts(ffmpeg, source)
        for pid in (0x101, 0x102):
            assert audio_packets(source.read_bytes(), pid) == audio_packets(output.read_bytes(), pid)
        run([ffmpeg, "-v", "error", "-xerror", "-i", output, "-f", "null", "-"], timeout=30)
        print("PASS preencoded replacement: 240 video PTS, two byte-exact audio PIDs, full decode", flush=True)


if __name__ == "__main__":
    main()
