"""Real recording tests: self-contained Host, DLL unload, overlapping finalization and failure."""
import argparse
import random
import re
import ctypes as C
import os
import shlex
import shutil
import subprocess
import sys
import time
from pathlib import Path
from test_internal_encoder_eof import run, video_pts, audio_packets

WINDOWS = os.name == "nt"
PLUGIN, HOST, INI = ("Write_TSReplac.dll", "TSReplacHost.exe", "Write_TSReplac.ini") if WINDOWS else ("Write_TSReplac.so", "TSReplacHost", "Write_TSReplac.so.ini")
command_line = subprocess.list2cmdline if WINDOWS else shlex.join
# The CPU encoder of the Windows build, and the one in the FFmpeg of Debian and Ubuntu.
CPU_ENCODERS = ("Encoder: libopenh264", "Encoder: libx264")


def on_cpu(log):
    return any(encoder in log for encoder in CPU_ENCODERS)


class Api:
    def __init__(self, path):
        self.dll = (C.WinDLL if WINDOWS else C.CDLL)(str(path))
        signatures = {
            "CreateCtrl": [C.POINTER(C.c_uint32)], "DeleteCtrl": [C.c_uint32],
            "StartSave": [C.c_uint32, C.c_wchar_p, C.c_int, C.c_uint64],
            "StopSave": [C.c_uint32],
            "AddTSBuff": [C.c_uint32, C.c_void_p, C.c_uint32, C.POINTER(C.c_uint32)],
            "GetSaveFilePath": [C.c_uint32, C.c_wchar_p, C.POINTER(C.c_uint32)],
        }
        for name, args in signatures.items():
            fn = getattr(self.dll, name)
            fn.argtypes, fn.restype = args, C.c_int
            setattr(self, name, fn)

    def create(self):
        value = C.c_uint32()
        assert self.CreateCtrl(C.byref(value))
        return value.value

    def feed(self, control, data):
        for start in range(0, len(data), 188 * 256):
            block = data[start:start + 188 * 256]
            size = C.c_uint32()
            assert self.AddTSBuff(control, block, len(block), C.byref(size)) and size.value == len(block)

    def saved(self, control):
        size = C.c_uint32()
        assert self.GetSaveFilePath(control, None, C.byref(size))
        path = C.create_unicode_buffer(size.value)
        assert self.GetSaveFilePath(control, path, C.byref(size))
        return Path(path.value)


def configure(runtime, **values):
    defaults = dict(HostPath=HOST, EncoderPath="", EncoderOptions="",
                    TsreplaceOptions="--service 101", BuiltinEncoder="cpu", BuiltinBitrateKbps=1000,
                    BuiltinThreads=2, QueueMiB=64, StopTimeoutSec=30, WriteStateFile=1)
    defaults.update(values)
    ini = runtime / INI
    ini.write_text("[SET]\n" + "".join(f"{key}={value}\n" for key, value in defaults.items() if value is not None), encoding="utf-16" if WINDOWS else "utf-8")
    if WINDOWS: C.windll.kernel32.WritePrivateProfileStringW(None, None, None, str(ini))
    else: os.environ["WRITE_TSREPLAC_INI"] = str(ini)  # Otherwise the INI is expected in the EDCB settings directory.


def state(path):
    return Path(str(path) + ".state.txt").read_text().splitlines()[0]


def wait(host, path, expected=0):
    result = subprocess.run([str(host), "--wait", str(path), "--timeout", "40"], timeout=45)
    assert expected is None or result.returncode == expected, (path, result.returncode, state(path))


def record_child(runtime, source, output, may_fail=False):
    # Process exit immediately after StopSave must not terminate the finishing Host.
    api = Api(runtime / PLUGIN)
    control = api.create()
    assert api.StartSave(control, str(output), 0, 0)
    try:
        api.feed(control, source.read_bytes())
    except AssertionError:
        # An encoder that is missing can end the recording before all of the input is sent.
        if not may_fail: raise
        api.DeleteCtrl(control)
        return
    tick = time.perf_counter()
    # A failure can also arrive after the last block. StopSave reports it then.
    assert api.StopSave(control) or may_fail
    elapsed = time.perf_counter() - tick
    assert elapsed < 0.5, elapsed
    assert api.DeleteCtrl(control)
    import _ctypes
    (_ctypes.FreeLibrary if WINDOWS else _ctypes.dlclose)(api.dll._handle)
    print(f"StopSave + DLL unload: stop_ms={elapsed * 1000:.1f}", flush=True)


def frame_psnr(ffmpeg, first, first_index, second, second_index):
    pick = "trim=start_frame={0}:end_frame={1},setpts=PTS-STARTPTS"
    graph = f"[0:v]{pick.format(first_index, first_index + 1)}[a];[1:v]{pick.format(second_index, second_index + 1)}[b];[a][b]psnr"
    result = subprocess.run([str(ffmpeg), "-hide_banner", "-i", str(first), "-i", str(second), "-filter_complex", graph, "-f", "null", "-"],
                            capture_output=True, check=True).stderr.decode(errors="replace")
    value = re.findall(r"average:(\S+)", result)[-1]
    return float("inf") if value == "inf" else float(value)


def aligned(ffmpeg, source, output, shift=60):
    """Timestamps alone miss a picture shifted in time: the first output frame must show the first input frame."""
    same, later = frame_psnr(ffmpeg, output, 0, source, 0), frame_psnr(ffmpeg, output, 0, source, shift)
    assert same > later, f"video shifted: {output} frame 0 is closer to input frame {shift} ({later:.1f} dB) than to frame 0 ({same:.1f} dB)"


def validate(ffmpeg, source, output):
    original, encoded = source.read_bytes(), output.read_bytes()
    assert video_pts(ffmpeg, source) == video_pts(ffmpeg, output), f"lost video timestamps: {output}"
    aligned(ffmpeg, source, output)
    for pid in (0x101, 0x102):
        assert audio_packets(original, pid) == audio_packets(encoded, pid), f"changed audio {pid:#x}"
    run([ffmpeg, "-v", "error", "-xerror", "-i", output, "-map", "0:v", "-map", "0:a", "-f", "null", "-"], timeout=30)
    assert len(encoded) < len(original)
    print(f"PASS {output.name}: all video PTS, byte-exact two audio PIDs, full decode; {len(original)} -> {len(encoded)}", flush=True)


def damage(data, probability, seed=2):
    """Corrupt payload bytes, as uncorrectable reception errors do, keeping TS headers."""
    rng, result = random.Random(seed), bytearray(data)
    for start in range(0, len(data), 188):
        if rng.random() < probability:
            for _ in range(20): result[start + rng.randrange(8, 188)] = rng.randrange(256)
    return bytes(result)


def psi_packet(pid, table, number, version, body):
    """One TS packet with a complete PSI section, whose continuity counter does not matter to the demuxer."""
    length = len(body) + 9
    section = bytes([table, 0xb0 | length >> 8, length & 255, number >> 8, number & 255, 0xc1 | version << 1, 0, 0]) + body
    crc = 0xffffffff
    for byte in section:
        crc ^= byte << 24
        for _ in range(8): crc = (crc << 1 ^ (0x04c11db7 if crc >> 31 else 0)) & 0xffffffff
    return (bytes([0x47, 0x40 | pid >> 8, pid & 255, 0x10, 0]) + section + crc.to_bytes(4, "big")).ljust(188, b"\xff")


def unusual_tables(data):
    """The same TS with tables that are valid but rare, from the middle of the recording on."""
    def pat(version, *programs):
        return psi_packet(0, 0, 1, version, b"".join(bytes([number >> 8, number & 255, 0xe0 | pid >> 8, pid & 255]) for number, pid in programs))

    packets = [data[pos:pos + 188] for pos in range(0, len(data), 188)]
    middle, empty, moved, malformed = len(packets) // 2, [], [], []
    for index, packet in enumerate(packets):
        pid, late = (packet[1] & 31) << 8 | packet[2], index >= middle
        # Other services are only removed, and the PAT only rewritten, when there is more than one.
        empty.append((pat(1) if late else pat(0, (101, 0x1000), (102, 0x1100))) if pid == 0 else packet)
        moved.append(pat(1, (101, 0x1200)) if late and pid == 0 else
                     packet[:1] + bytes([packet[1] & 0xe0 | 0x12]) + packet[2:] if late and pid == 0x1000 else packet)
        # The CRC is right, but the descriptors of the second stream would end far behind the section.
        malformed.append(packet)
        if index == middle: malformed.append(psi_packet(0x1000, 2, 101, 1, bytes.fromhex("e100f000" "02e100f000" "0fe101f3ff")))
    return b"".join(empty), b"".join(moved), b"".join(malformed)


def pcr_with_audio(data):
    """The PCR moves from the video PID 0x100 to the audio PID 0x101 in the middle of the recording."""
    output, counter, middle = bytearray(), None, len(data) // 188 // 2
    for index in range(len(data) // 188):
        packet = data[index * 188:index * 188 + 188]
        pid = (packet[1] & 31) << 8 | packet[2]
        if pid == 0x101: counter = packet[3] & 15
        if index >= middle and pid == 0x1000:
            length = (packet[6] & 15) << 8 | packet[7]
            section = bytearray(packet[5:5 + 3 + length - 4])
            section[5] = section[5] & 0xc1 | (section[5] >> 1 & 31) + 1 << 1
            section[8:10] = bytes([0xe1, 0x01])
            packet = (packet[:5] + section + crc32_mpeg(section)).ljust(188, b"\xff")
        elif index >= middle and pid == 0x100 and packet[3] & 0x20 and packet[4] and packet[5] & 0x10:
            output += bytes([0x47, 0x01, 0x01, 0x20 | counter, 183, 0x10]) + packet[6:12] + b"\xff" * 176
            packet = packet[:5] + bytes([packet[5] & ~0x10]) + b"\xff" * 6 + packet[12:]
        output += packet
    return bytes(output)


def damaged_inputs(ffmpeg, host, runtime, sources):
    """Broken input must not end the recording: later audio and video are still saved."""
    configure(runtime)
    api = Api(runtime / PLUGIN)
    resized = runtime / "resized.ts"
    # Same service and PIDs, continuing after the first eight seconds in another size and aspect.
    run([ffmpeg, "-v", "error", "-y", "-f", "lavfi", "-i", "testsrc2=size=640x480:rate=30000/1001",
         "-f", "lavfi", "-i", "sine=frequency=440:sample_rate=48000", "-f", "lavfi", "-i",
         "sine=frequency=880:sample_rate=48000", "-t", "8", "-map", "0:v", "-map", "1:a", "-map", "2:a",
         "-c:v", "mpeg2video", "-b:v", "5M", "-g", "15", "-c:a", "aac", "-b:a", "128k",
         "-mpegts_service_id", "101", "-output_ts_offset", "8.008", "-f", "mpegts", resized])
    original = sources[1].read_bytes()
    sync = bytearray(original)
    sync[188 * 5] = 0
    empty, moved, malformed = unusual_tables(original)
    # The video of the first eight seconds is not received, so its picture format is unknown at first.
    late_video = b"".join(original[pos:pos + 188] for pos in range(0, len(original), 188)
                          if (original[pos + 1] & 31) << 8 | original[pos + 2] != 0x100) + resized.read_bytes()
    # Name, input, expected completion, minimum number of output video frames.
    cases = (("corrupt", damage(original, 0.005), 0, 225),
             ("first-sync-byte", bytes(sync), 0, 235),
             ("empty-pat", empty, 0, 240),
             ("pmt-pid-change", moved, 0, 240),
             ("malformed-pmt", malformed, 0, 240),
             ("pcr-pid-change", pcr_with_audio(original), 0, 240),
             ("heavily-corrupt", damage(original, 0.05), None, 120),
             ("timestamps-restart", original + original, 1, 235),
             ("resolution-change", original + resized.read_bytes(), 0, 475),
             ("late-video", late_video, 0, 235))
    for name, data, expected, frames in cases:
        target = runtime / f"damaged-{name}.ts"
        target.unlink(missing_ok=True)
        control = api.create()
        assert api.StartSave(control, str(target), 0, 0)
        api.feed(control, data)
        assert api.StopSave(control) and api.DeleteCtrl(control)
        code = subprocess.run([str(host), "--wait", str(target), "--timeout", "40"], timeout=45).returncode
        assert code == expected or (expected is None and code in (0, 1)), (name, code)
        assert Path(str(target) + ".failed.txt").exists() == (code == 1)
        log = Path(str(target) + ".tsreplace.log").read_text(encoding="utf-8", errors="replace")
        assert "status=FAILED" not in log, log
        output = target.read_bytes()
        if name == "first-sync-byte": data = original  # Only the video packets before the damage may be missing.
        for pid in (0x101, 0x102):
            assert audio_packets(data, pid) == audio_packets(output, pid), f"{name}: lost audio {pid:#x}"
        pts = video_pts(ffmpeg, target)
        assert len(pts) >= frames and len(set(pts)) == len(pts), (name, len(pts))
        print(f"PASS damaged input {name}: wait={code}, {len(pts)} video frames, all audio kept", flush=True)


def pmt_streams(data):
    """Map elementary PIDs to the stream types announced by the first PMT (PID 0x1000)."""
    table = next(data[pos + 5:pos + 188] for pos in range(0, len(data), 188)
                 if (data[pos + 1] & 31) << 8 | data[pos + 2] == 0x1000 and data[pos + 1] & 0x40)
    end = 3 + ((table[1] & 15) << 8 | table[2]) - 4
    pos, streams = 12 + ((table[10] & 3) << 8 | table[11]), {}
    while pos + 4 < end:
        streams[(table[pos + 1] & 31) << 8 | table[pos + 2]] = table[pos]
        pos += 5 + ((table[pos + 3] & 3) << 8 | table[pos + 4])
    return streams


def crc32_mpeg(data):
    crc = 0xffffffff
    for byte in data:
        crc ^= byte << 24
        for _ in range(8): crc = (crc << 1 ^ (0x04c11db7 if crc & 0x80000000 else 0)) & 0xffffffff
    return crc.to_bytes(4, "big")


def add_data_broadcast(data, pid=0x140):
    """Announce a type-D stream in every PMT (PID 0x1000) and put a packet of it after each 50 packets."""
    output, counter = bytearray(), 0
    for pos in range(0, len(data), 188):
        packet = data[pos:pos + 188]
        if (packet[1] & 31) << 8 | packet[2] == 0x1000:
            assert packet[1] & 0x40 and packet[3] & 0x30 == 0x10 and packet[4] == 0
            length = (packet[6] & 15) << 8 | packet[7]
            section = bytearray(packet[5:5 + 3 + length - 4]) + bytes([0x0d, 0xe0 | pid >> 8, pid & 255, 0xf0, 0])
            section[1:3] = (0xb000 | length + 5).to_bytes(2, "big")
            packet = (packet[:5] + section + crc32_mpeg(section)).ljust(188, b"\xff")
        output += packet
        if pos // 188 % 50 == 49:
            output += bytes([0x47, pid >> 8, pid & 255, 0x10 | counter & 15]) + bytes([counter & 255]) * 184
            counter += 1
    return bytes(output)


def data_broadcast(ffmpeg, host, runtime, sources):
    """SaveDataBroadcast=0 removes type-D packets and their PMT entry, with and without re-encoding."""
    for name, source in (("mpeg2", sources[0]), ("h264", runtime / "h264.ts")):
        data = add_data_broadcast(source.read_bytes())
        assert pmt_streams(data)[0x140] == 0x0d
        for case, kept, settings in (("default", True, {}), ("off", False, dict(SaveDataBroadcast=0)),
                                     ("option-removes", False, dict(SaveDataBroadcast=1, TsreplaceOptions="--service 101 --remove-typed")),
                                     ("option-keeps", True, dict(SaveDataBroadcast=0, TsreplaceOptions="--service 101 --no-remove-typed"))):
            configure(runtime, **settings)
            target = runtime / f"data-{name}-{case}.ts"
            target.unlink(missing_ok=True)
            api = Api(runtime / PLUGIN)
            control = api.create()
            assert api.StartSave(control, str(target), 0, 0)
            api.feed(control, data)
            assert api.StopSave(control)
            assert api.DeleteCtrl(control)
            wait(host, target)
            output = target.read_bytes()
            log = Path(str(target) + ".tsreplace.log").read_text(encoding="utf-8", errors="replace")
            assert ("Data broadcasting: not stored" in log) != kept, log
            assert pmt_streams(output) == {0x100: 0x1b, 0x101: 0x0f, 0x102: 0x0f, **({0x140: 0x0d} if kept else {})}
            assert audio_packets(output, 0x140) == (audio_packets(data, 0x140) if kept else audio_packets(b"", 0x140)), case
            for pid in (0x101, 0x102): assert audio_packets(output, pid) == audio_packets(data, pid), (case, hex(pid))
            assert video_pts(ffmpeg, target) == video_pts(ffmpeg, source), case
            if name == "h264" and kept: assert output == data
        print(f"PASS data broadcasting {name}: kept by default, removed on request, video and audio unchanged", flush=True)


def other_codecs(ffmpeg, host, runtime, mpeg2):
    """H.264/HEVC input is stored unchanged by default, and re-encoded correctly on request."""
    api = Api(runtime / PLUGIN)

    def record(name, data, **settings):
        configure(runtime, **settings)
        target = runtime / f"codec-{name}.ts"
        target.unlink(missing_ok=True)
        control = api.create()
        assert api.StartSave(control, str(target), 0, 0)
        api.feed(control, data)
        assert api.StopSave(control)
        assert api.DeleteCtrl(control)
        wait(host, target)
        log = Path(str(target) + ".tsreplace.log").read_text(encoding="utf-8", errors="replace")
        return target, log

    inputs = {}
    for name, encoder in (("h264", ["-c:v", "libx264", "-preset", "veryfast", "-flags", "+ilme+ildct", "-x264-params", "tff=1"]),
                          ("hevc", ["-c:v", "libx265", "-preset", "ultrafast", "-x265-params", "log-level=error"])):
        source = runtime / f"{name}.ts"
        run([ffmpeg, "-v", "error", "-y", "-i", mpeg2, "-map", "0:v", "-map", "0:a", "-c:a", "copy", *encoder,
             "-b:v", "5M", "-g", "30", "-mpegts_service_id", "101", "-f", "mpegts", source])
        inputs[name] = source
    for name, source in inputs.items():
        data = source.read_bytes()
        target, log = record(f"{name}-passthrough", data)
        assert "Video: passthrough" in log and target.read_bytes() == data, log
        # The external encoder must not even be started.
        target, log = record(f"{name}-passthrough-external", data, EncoderPath=sys.executable, EncoderOptions="-c exit(1)",
                             TsreplaceOptions="--service 101 --replace-delay 1000")
        assert "are ignored without re-encoding" in log and target.read_bytes() == data, log
        target, log = record(f"{name}-remove-typed", data, TsreplaceOptions="--service 101 --remove-typed")
        output = target.read_bytes()
        assert pmt_streams(output) == pmt_streams(data)
        for pid in (0x100, 0x101, 0x102): assert audio_packets(output, pid) == audio_packets(data, pid), (name, hex(pid))
        print(f"PASS {name} passthrough: byte-identical recording, options and PMT kept", flush=True)
    null = bytes([0x47, 0x1f, 0xff, 0x10]) + b"\xff" * 184
    data = inputs["h264"].read_bytes()
    target, log = record("late-pmt", null * 5000 + data)
    assert "H.264 video" in log and target.read_bytes() == null * 5000 + data, log
    # Without a PMT in half of the queue the recording is kept as it is instead of being lost.
    data = null * (9 * 1024 * 1024 // 188) + data
    target, log = record("missing-pmt", data, QueueMiB=16)
    assert "no PMT found" in log and target.read_bytes() == data, log
    # MPEG-2 is still encoded although its PMT arrives late.
    target, log = record("late-mpeg2", null * 5000 + mpeg2.read_bytes())
    assert "MPEG-2 video" in log and "passthrough" not in log, log
    assert pmt_streams(target.read_bytes())[0x100] == 0x1b
    validate(ffmpeg, mpeg2, target)
    hevc = command_line(["-y", "-f", "mpegts", "-i", "-", "-copyts", "-start_at_zero", "-map", "0:v:0", "-an", "-c:v", "libx265",
                                    "-preset", "ultrafast", "-x265-params", "log-level=error", "-b:v", "1M", "-g", "30", "-f", "mpegts", "-"])
    for name, codec, settings in (("h264", 0x1b, {}), ("hevc", 0x1b, {}),
                                  ("h264", 0x24, dict(EncoderPath=ffmpeg, EncoderOptions=hevc))):
        target, log = record(f"{name}-to-{codec:#x}", inputs[name].read_bytes(), PassthroughNonMpeg2=0, **settings)
        assert "passthrough" not in log
        assert pmt_streams(target.read_bytes()) == {0x100: codec, 0x101: 0x0f, 0x102: 0x0f}
        validate(ffmpeg, inputs[name], target)


def gpu_encoders(ffmpeg, host, runtime, sources):
    """BuiltinEncoder=auto falls back to the CPU; the GPU encoders themselves are tested when the PC has them."""
    def record(name, source, expected=0, **settings):
        configure(runtime, **settings)
        target = runtime / f"backend-{name}.ts"
        target.unlink(missing_ok=True)
        run([sys.executable, Path(__file__).resolve(), "--record-child", runtime, source, target, *["--may-fail"] * (expected != 0)], timeout=30)
        wait(host, target, expected)
        assert Path(str(target) + ".failed.txt").exists() == (expected != 0)
        return target, Path(str(target) + ".tsreplace.log").read_text(encoding="utf-8", errors="replace")

    fallback = "no GPU encoder is available, using the CPU instead"
    backends = {"nvenc": "Encoder: h264_nvenc", "amf": "Encoder: h264_amf"}
    if WINDOWS: backends["qsv"] = "Encoder: h264_qsv"
    else: backends["vaapi"] = "Encoder: h264_vaapi"
    target, log = record("cpu", sources[0], BuiltinEncoder="cpu")
    assert on_cpu(log) and not any(name.upper() in log for name in backends), log
    # Asking for one GPU encoder either uses exactly that one or fails the recording.
    available = []
    for name, encoder in backends.items():
        target = runtime / f"backend-{name}.ts"
        configure(runtime, BuiltinEncoder=name)
        target.unlink(missing_ok=True)
        run([sys.executable, Path(__file__).resolve(), "--record-child", runtime, sources[0], target, "--may-fail"], timeout=30)
        wait(host, target, None)
        log = Path(str(target) + ".tsreplace.log").read_text(encoding="utf-8", errors="replace")
        failed = Path(str(target) + ".failed.txt").exists()
        assert not on_cpu(log) and failed == (f"ERROR: open {name.upper()}" in log) != (encoder in log), log
        if not failed: available.append(name)
    # The NVIDIA driver hides every GPU from processes with this variable. Without a driver it changes nothing.
    os.environ["CUDA_VISIBLE_DEVICES"] = "-1"
    try:
        for source in sources:
            target, log = record(f"fallback-{source.stem}", source, BuiltinEncoder="auto")
            for name in backends:
                if name != "nvenc" and name in available:
                    assert backends[name] in log and fallback not in log, log
                    break
                assert f"{name.upper()} is not available" in log, log
            else: assert fallback in log and on_cpu(log), log
            validate(ffmpeg, source, target)
        target, log = record("nvenc-required", sources[0], 1, BuiltinEncoder="nvenc")
        assert "ERROR: open NVENC" in log and not on_cpu(log), log
        print("PASS without NVENC: auto uses the next encoder without losing video, nvenc fails the recording", flush=True)
        if not WINDOWS:
            missing = runtime / "renderD999"
            target, log = record("vaapi-missing", sources[0], 1, BuiltinEncoder="vaapi", VaapiDevice=missing)
            assert f"VAAPI device {missing}: " in log and "ERROR: open VAAPI" in log, log
            target, log = record("vaapi-fallback", sources[0], BuiltinEncoder="auto", VaapiDevice=missing)
            assert f"VAAPI device {missing}: " in log and ("amf" in available or on_cpu(log)), log
            print("PASS VaapiDevice: only the configured device is used", flush=True)
    finally:
        del os.environ["CUDA_VISIBLE_DEVICES"]
    for name, value in (("auto", "auto"), ("default", None)):
        target, log = record(name, sources[0], BuiltinEncoder=value)
        assert backends[available[0]] in log if available else on_cpu(log), log
        validate(ffmpeg, sources[0], target)
    # NVENC and AMF cannot encode pictures this small, which must also reach the fallback.
    # QSV and VAAPI may encode them.
    small = runtime / "small.ts"
    run([ffmpeg, "-v", "error", "-y", "-i", sources[0], "-map", "0:v", "-map", "0:a", "-c:a", "copy", "-vf", "scale=96:32",
         "-c:v", "mpeg2video", "-b:v", "5M", "-mpegts_service_id", "101", "-f", "mpegts", small])
    target, log = record("small", small, BuiltinEncoder="auto")
    assert fallback in log and on_cpu(log) or any(name in available and backends[name] in log for name in ("qsv", "vaapi")), log
    assert video_pts(ffmpeg, small) == video_pts(ffmpeg, target)
    aligned(ffmpeg, small, target)
    # Every encoder must describe the colors as the input does, including when it does not describe them.
    for color in ("bt709", "smpte170m", "unknown"):
        source = runtime / f"color-{color}.ts"
        tags = f"setparams=color_primaries={color}:color_trc={color}:colorspace={color}"
        run([ffmpeg, "-v", "error", "-y", "-i", sources[0], "-map", "0:v", "-map", "0:a", "-c:a", "copy", "-vf", tags,
             "-c:v", "mpeg2video", "-b:v", "5M", "-mpegts_service_id", "101", "-f", "mpegts", source])
        for name in ("cpu", *available):
            target, log = record(f"{name}-{source.stem}", source, BuiltinEncoder=name)
            for path in (source, target):
                result = subprocess.run([str(ffmpeg), "-hide_banner", "-i", str(path), "-map", "0:v", "-vf", "showinfo", "-f", "null", "-"],
                                        capture_output=True, check=True).stderr.decode(errors="replace")
                found = set(re.findall(r"color_space:(\S+) color_primaries:(\S+) color_trc:(\S+)", result))
                assert found == {(color,) * 3}, (path.name, found)
            validate(ffmpeg, source, target)
    print(f"PASS color description kept: {', '.join(('cpu', *available))}", flush=True)
    resized = runtime / "resized-gpu.ts"
    resized.write_bytes(sources[0].read_bytes() + (runtime / "resized.ts").read_bytes())
    for name, encoder in backends.items():
        if name not in available:
            print(f"SKIP {name.upper()} encoding: not available on this PC", flush=True)
            continue
        for source in (sources[1], runtime / "broadcast.ts", resized):
            target, log = record(f"{name}-{source.stem}", source, BuiltinEncoder=name, BuiltinBitrateKbps=4000, BuiltinGop=30)
            assert encoder in log, log
            if source == resized: assert "Input video changed" in log, log
            else: validate(ffmpeg, source, target)
            result = subprocess.run([str(ffmpeg), "-hide_banner", "-i", str(target), "-map", "0:v", "-vf", "showinfo", "-f", "null", "-"],
                                    capture_output=True, check=True).stderr.decode(errors="replace")
            frames = [line for line in result.splitlines() if " pts_time:" in line]
            assert len(frames) >= 240 and all(" i:P" in line for line in frames), "output is not progressive"
            assert all(" type:I" in line for line in frames[::30]), "GOP length not applied"
            assert len({line.split(" sar:")[1].split()[0] for line in frames}) == 1, "aspect ratio changed"
        print(f"PASS {name.upper()}: progressive output, all video PTS, GOP and size changes", flush=True)


def real_time(ffmpeg, host, runtime):
    """The built-in encoder must keep up with a 1440x1080 interlaced broadcast."""
    source, target, seconds = runtime / "broadcast.ts", runtime / "broadcast-encoded.ts", 15
    run([ffmpeg, "-v", "error", "-y", "-f", "lavfi", "-i", "testsrc2=size=1440x1080:rate=30000/1001,noise=alls=12:allf=t",
         "-f", "lavfi", "-i", "sine=frequency=440:sample_rate=48000", "-f", "lavfi", "-i",
         "sine=frequency=880:sample_rate=48000", "-t", str(seconds), "-map", "0:v", "-map", "1:a", "-map", "2:a",
         "-c:v", "mpeg2video", "-b:v", "14M", "-maxrate", "20M", "-bufsize", "8M", "-g", "15", "-bf", "2",
         "-flags", "+ildct+ilme", "-vf", "setfield=tff", "-c:a", "aac", "-mpegts_service_id", "101", "-f", "mpegts", source])
    configure(runtime, BuiltinThreads=0, BuiltinBitrateKbps=4000)
    target.unlink(missing_ok=True)
    api = Api(runtime / PLUGIN)
    control = api.create()
    assert api.StartSave(control, str(target), 0, 0)
    tick = time.perf_counter()
    api.feed(control, source.read_bytes())
    assert api.StopSave(control)
    assert api.DeleteCtrl(control)
    wait(host, target)
    elapsed = time.perf_counter() - tick
    validate(ffmpeg, source, target)
    video = subprocess.run([str(ffmpeg), "-v", "error", "-i", str(target), "-map", "0:v", "-c", "copy", "-f", "h264", "-"],
                           capture_output=True, check=True).stdout
    slices = sum(unit[0] & 31 in (1, 5) for unit in video.split(bytes([0, 0, 1]))[1:] if unit)
    frames = len(video_pts(ffmpeg, target))
    if CPU_ENCODERS[0] in Path(str(target) + ".tsreplace.log").read_text(encoding="utf-8", errors="replace"):
        assert slices == frames * min(os.cpu_count(), 4), (slices, frames)
    assert elapsed < seconds, f"slower than real time: {elapsed:.1f}s for {seconds}s"
    print(f"PASS 1440x1080 interlaced: {frames} frames, {slices // frames} slices, {seconds / elapsed:.1f}x real time", flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--plugin", type=Path, required=True)
    parser.add_argument("--host", type=Path, required=True)
    parser.add_argument("--ffmpeg", type=Path, required=True)
    parser.add_argument("--work-dir", type=Path, default=Path("work/recording-host-test"))
    args = parser.parse_args()
    runtime = args.work_dir.resolve() / "空白 日本語"
    runtime.mkdir(parents=True, exist_ok=True)
    shutil.copy2(args.plugin, runtime / PLUGIN)
    shutil.copy2(args.host, runtime / HOST)
    host = runtime / HOST
    configure(runtime)
    sources = []
    for mode in ("progressive", "interlaced"):
        source = runtime / f"{mode}.ts"
        command = [args.ffmpeg, "-v", "error", "-y", "-f", "lavfi", "-i",
                   "testsrc2=size=720x480:rate=30000/1001", "-f", "lavfi", "-i",
                   "sine=frequency=440:sample_rate=48000", "-f", "lavfi", "-i",
                   "sine=frequency=880:sample_rate=48000", "-t", "8", "-map", "0:v",
                   "-map", "1:a", "-map", "2:a", "-c:v", "mpeg2video", "-b:v", "5M",
                   "-g", "15", "-c:a", "aac", "-b:a", "128k", "-mpegts_service_id", "101"]
        if mode == "interlaced": command += ["-flags", "+ildct+ilme", "-vf", "setfield=tff"]
        run(command + ["-f", "mpegts", source])
        assert len(video_pts(args.ffmpeg, source)) == 240
        sources.append(source)
    api = Api(runtime / PLUGIN)
    control, second = api.create(), api.create()
    output, output2 = runtime / "録画.ts", runtime / "次の録画.ts"
    for path in (output, output2, runtime / "録画-(1).ts"): path.unlink(missing_ok=True)
    assert api.StartSave(control, str(output), 0, 999999999)
    assert api.StartSave(second, str(output), 0, 0)
    duplicate = api.saved(second)
    assert duplicate != output
    api.feed(control, sources[0].read_bytes())
    api.feed(second, sources[1].read_bytes())
    tick = time.perf_counter()
    assert api.StopSave(control)
    stop_ms = (time.perf_counter() - tick) * 1000
    assert stop_ms < 500, stop_ms
    # Restart the same control while its previous Host is still finalizing.
    assert api.StartSave(control, str(output2), 0, 0)
    api.feed(control, sources[0].read_bytes())
    assert api.StopSave(control)
    # DeleteCtrl of an active recording also transfers finishing ownership.
    assert api.DeleteCtrl(second)
    assert api.DeleteCtrl(control)
    for source, path in ((sources[0], output), (sources[1], duplicate), (sources[0], output2)):
        wait(host, path)
        validate(args.ffmpeg, source, path)
    print(f"PASS parallel/restart/DeleteCtrl: first stop_ms={stop_ms:.1f}", flush=True)
    damaged_inputs(args.ffmpeg, host, runtime, sources)
    other_codecs(args.ffmpeg, host, runtime, sources[1])
    data_broadcast(args.ffmpeg, host, runtime, sources)
    real_time(args.ffmpeg, host, runtime)
    gpu_encoders(args.ffmpeg, host, runtime, sources)
    # State files are optional; normal encoding and file finalization must be identical.
    for value, suffix in ((None, "default-off"), (0, "explicit-off")):
        configure(runtime, WriteStateFile=value)
        target = runtime / f"{suffix}.ts"
        target.unlink(missing_ok=True)
        control = api.create()
        assert api.StartSave(control, str(target), 0, 0)
        assert not Path(str(target) + ".state.txt").exists()
        api.feed(control, sources[0].read_bytes())
        assert api.StopSave(control)
        assert api.DeleteCtrl(control)
        rejected = subprocess.run([str(host), "--wait", str(target)], capture_output=True, timeout=2)
        assert rejected.returncode == 5 and b"WriteStateFile=1" in rejected.stderr
        deadline = time.monotonic() + 40
        log = Path(str(target) + ".tsreplace.log")
        while time.monotonic() < deadline:
            if log.exists() and "StopTiming end:" in log.read_text(errors="replace"): break
            time.sleep(0.02)
        else: raise AssertionError("Host did not finish without state output")
        assert not Path(str(target) + ".state.txt").exists()
        assert not Path(str(target) + ".failed.txt").exists()
        validate(args.ffmpeg, sources[0], target)
        print(f"PASS {suffix}: state file absent, --wait rejected immediately, encoding complete", flush=True)
    # A real external encoder with delayed EOF tests asynchronous completion deterministically.
    replacement = runtime / "replacement.ts"
    run([args.ffmpeg, "-v", "error", "-y", "-copyts", "-i", sources[0], "-map", "0:v:0", "-an",
         "-c:v", "libx264", "-preset", "veryfast", "-crf", "28", "-g", "30", "-f", "mpegts", replacement])
    options = command_line([str(Path(__file__).resolve()), "--mock-encoder", str(replacement), "2"])
    configure(runtime, EncoderPath=sys.executable, EncoderOptions=options)
    detached = runtime / "detached.ts"
    detached.unlink(missing_ok=True)
    run([sys.executable, Path(__file__).resolve(), "--record-child", runtime, sources[0], detached], timeout=20)
    assert state(detached) == "FINALIZING", state(detached)
    wait(host, detached)
    validate(args.ffmpeg, sources[0], detached)
    print("PASS external encoder: Host survives client process exit and DLL unload", flush=True)
    # Timeout must fail in the Host without blocking StopSave or leaking its encoder child.
    options = command_line([str(Path(__file__).resolve()), "--mock-encoder", str(replacement), "30"])
    configure(runtime, EncoderPath=sys.executable, EncoderOptions=options, StopTimeoutSec=1)
    failed = runtime / "timeout.ts"
    failed.unlink(missing_ok=True)
    run([sys.executable, Path(__file__).resolve(), "--record-child", runtime, sources[0], failed], timeout=20)
    wait(host, failed, 1)
    assert Path(str(failed) + ".failed.txt").exists()
    print("PASS hung encoder: Host timeout, failure state and marker", flush=True)


if __name__ == "__main__":
    if len(sys.argv) >= 2 and sys.argv[1] == "--mock-encoder":
        data = Path(sys.argv[2]).read_bytes()
        sys.stdin.buffer.read()
        time.sleep(float(sys.argv[3]))
        sys.stdout.buffer.write(data)
        sys.stdout.buffer.flush()
    elif len(sys.argv) in (5, 6) and sys.argv[1] == "--record-child":
        record_child(*(Path(value) for value in sys.argv[2:5]), may_fail=len(sys.argv) == 6)
    else:
        main()
