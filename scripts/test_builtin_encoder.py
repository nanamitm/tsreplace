"""Test statically linked FFmpeg/OpenH264 via the EDCB Write ABI."""
import argparse
import shutil
import subprocess
from pathlib import Path
from test_internal_encoder_eof import run, video_pts, audio_packets


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--plugin-tests", required=True, type=Path)
    parser.add_argument("--plugin", required=True, type=Path)
    parser.add_argument("--host", required=True, type=Path)
    parser.add_argument("--ffmpeg", required=True, type=Path)
    parser.add_argument("--work-dir", required=True, type=Path)
    args = parser.parse_args()
    args.work_dir.mkdir(parents=True, exist_ok=True)
    dll = args.work_dir / "Write_TSReplac.dll"
    shutil.copy2(args.plugin, dll)
    shutil.copy2(args.host, args.work_dir / "TSReplacHost.exe")
    ffmpeg = args.ffmpeg.resolve()
    for mode in ("progressive", "interlaced"):
        source = args.work_dir / f"{mode}.ts"
        command = [ffmpeg, "-v", "error", "-y", "-f", "lavfi", "-i",
                   "testsrc2=size=720x480:rate=30000/1001", "-f", "lavfi", "-i",
                   "sine=frequency=440:sample_rate=48000", "-f", "lavfi", "-i",
                   "sine=frequency=880:sample_rate=48000", "-t", "8", "-map", "0:v",
                   "-map", "1:a", "-map", "2:a", "-c:v", "mpeg2video", "-b:v", "5M",
                   "-g", "15", "-c:a", "aac", "-b:a", "128k", "-mpegts_service_id", "101"]
        if mode == "interlaced":
            command += ["-flags", "+ildct+ilme", "-vf", "setfield=tff"]
        command += ["-f", "mpegts", source]
        run(command)
        original = source.read_bytes()
        pts = video_pts(ffmpeg, source)
        assert len(pts) == 240
        output = args.work_dir / f"{mode}-compressed.ts"
        output.unlink(missing_ok=True)
        parallel = Path(str(output) + ".parallel.ts")
        parallel.unlink(missing_ok=True)
        # There is no external encoder argument in the runtime invocation.
        run([args.plugin_tests.resolve(), "--builtin-parallel", dll.resolve(),
             args.host.resolve(), source.resolve(), output.resolve()], timeout=50)
        for candidate in (output, parallel):
            compressed = candidate.read_bytes()
            assert video_pts(ffmpeg, candidate) == pts, f"{candidate}: video PTS/frame loss"
            for pid in (0x101, 0x102):
                assert audio_packets(original, pid) == audio_packets(compressed, pid), f"audio {pid:#x} changed"
            result = subprocess.run([str(ffmpeg), "-hide_banner", "-v", "info", "-xerror", "-i", str(candidate),
                                     "-map", "0:v", "-map", "0:a", "-vf", "showinfo", "-f", "null", "-"], capture_output=True)
            assert result.returncode == 0, result.stderr.decode(errors="replace")[-2000:]
            log = result.stderr.decode(errors="replace")
            assert " i:P" in log and " i:T" not in log and " i:B" not in log, "output is not progressive"
            assert len(compressed) < len(original), "fixture did not shrink"
            print(f"PASS {mode}/{candidate.name}: 240 identical video PTS, progressive output, "
                  f"two byte-exact audio PIDs, decode OK, {len(original)} -> {len(compressed)} bytes", flush=True)


if __name__ == "__main__":
    main()
