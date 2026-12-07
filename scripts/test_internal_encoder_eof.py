"""Regression: natural EOF must drain internally encoded B-frame video.

python scripts/test_internal_encoder_eof.py --tsreplace <exe> --ffmpeg <exe>
All fixtures and outputs live under --work-dir (default: work/encoder-eof-test).
"""
import argparse
import hashlib
import shutil
import subprocess
from pathlib import Path


def run(command, **kwargs):
    result = subprocess.run([str(value) for value in command], capture_output=True, **kwargs)
    if result.returncode:
        raise RuntimeError(result.stderr.decode("utf-8", errors="replace")[-6000:])
    return result.stdout


def video_pts(ffmpeg, path):
    output = run([ffmpeg, "-v", "error", "-analyzeduration", "30M", "-probesize", "50M", "-copyts", "-i", path, "-map", "0:v:0",
                  "-c", "copy", "-f", "framehash", "-"]).decode()
    return sorted(int(line.split(",")[2]) for line in output.splitlines()
                  if line and not line.startswith("#"))


def audio_packets(data, pid):
    assert len(data) % 188 == 0
    assert all(data[pos] == 0x47 and not data[pos + 1] & 0x80
               for pos in range(0, len(data), 188))
    return b"".join(data[pos:pos + 188] for pos in range(0, len(data), 188)
                    if ((data[pos + 1] & 31) << 8 | data[pos + 2]) == pid)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--tsreplace", required=True, type=Path)
    parser.add_argument("--ffmpeg", required=True, type=Path)
    parser.add_argument("--work-dir", type=Path, default=Path("work/encoder-eof-test"))
    parser.add_argument("--plugin-tests", type=Path)
    parser.add_argument("--plugin", type=Path)
    parser.add_argument("--host", type=Path)
    args = parser.parse_args()
    if len({bool(args.plugin_tests), bool(args.plugin), bool(args.host)}) != 1:
        parser.error("--plugin-tests, --plugin and --host must be provided together")
    ffmpeg, tsreplace = args.ffmpeg.resolve(), args.tsreplace.resolve()
    args.work_dir.mkdir(parents=True, exist_ok=True)
    fixture = args.work_dir / "input.ts"
    run([ffmpeg, "-v", "error", "-y", "-f", "lavfi", "-i",
         "testsrc2=size=640x360:rate=30000/1001", "-f", "lavfi", "-i",
         "sine=frequency=440:sample_rate=48000", "-f", "lavfi", "-i",
         "sine=frequency=880:sample_rate=48000", "-t", "8", "-map", "0:v",
         "-map", "1:a", "-map", "2:a", "-c:v", "mpeg2video", "-b:v", "5M",
         "-g", "15", "-c:a", "aac", "-b:a", "128k", "-mpegts_service_id", "101",
         "-f", "mpegts", fixture])
    original = fixture.read_bytes()
    original_pts = video_pts(ffmpeg, fixture)
    assert len(original_pts) == 240
    modes = ["file", "stdin"] + (["plugin"] if args.plugin else [])
    for mode in modes:
        output = args.work_dir / f"output-{mode}.ts"
        command = [tsreplace, "-i", "-" if mode == "stdin" else fixture, "-o", output,
                   "--service", "101", "-e", ffmpeg, "-y", "-f", "mpegts", "-i", "-",
                   "-copyts", "-start_at_zero", "-map", "0:v:0", "-an", "-c:v", "libx264",
                   "-preset", "veryfast", "-crf", "28", "-g", "30", "-f", "mpegts", "-"]
        if mode == "plugin":
            runtime = args.work_dir / "plugin"
            runtime.mkdir(exist_ok=True)
            dll = runtime / "Write_TSReplac.dll"
            shutil.copy2(args.plugin, dll)
            # Remove a prior output only at the explicitly named fixture path.
            output.unlink(missing_ok=True)
            run([args.plugin_tests.resolve(), "--real", dll.resolve(), args.host.resolve(),
                 ffmpeg, fixture.resolve(), output.resolve()], timeout=45)
        else:
            run(command, input=original if mode == "stdin" else None, timeout=45)
        actual_pts = video_pts(ffmpeg, output)
        assert actual_pts == original_pts, f"{mode}: input frames={len(original_pts)}, output frames={len(actual_pts)}; PTS differ"
        compressed = output.read_bytes()
        for pid in (0x101, 0x102):
            expected = audio_packets(original, pid)
            assert expected and expected == audio_packets(compressed, pid), f"audio PID {pid:#x} changed"
        run([ffmpeg, "-v", "error", "-xerror", "-i", output, "-map", "0:v", "-map", "0:a", "-f", "null", "-"])
        print(f"PASS {mode}: 240 frames, identical PTS, two byte-exact audio PIDs, decode OK; "
              f"{len(original)} -> {len(compressed)} bytes; SHA256={hashlib.sha256(compressed).hexdigest()}")


if __name__ == "__main__":
    main()
