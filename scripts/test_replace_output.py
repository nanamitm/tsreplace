#!/usr/bin/env python3
"""加工したTSを使い、置換映像・PCR・音声の出力と、書き込みエラーの検出を確認する。"""

import argparse
import os
import random
import subprocess
import sys
from pathlib import Path

WRAP = 1 << 33
VIDEO, AUDIO, CAPTION, PMT, PCR = 0x100, 0x101, 0x130, 0x1000, 0x1ff


def run(args):
    result = subprocess.run([str(a) for a in args], stdout=subprocess.PIPE, stderr=subprocess.PIPE)
    if result.returncode:
        raise RuntimeError((result.stdout + result.stderr).decode(errors="replace"))
    return result


def split(data):
    assert len(data) % 188 == 0, "TSパケットの末尾が欠けています"
    return [data[i:i + 188] for i in range(0, len(data), 188)]


def pid(packet):
    return (packet[1] & 31) << 8 | packet[2]


def payload_offset(packet):
    return 4 + (packet[4] + 1 if packet[3] & 0x20 else 0)


def read_pcr(packet):
    if packet[3] & 0x20 and packet[4] and packet[5] & 0x10:
        return int.from_bytes(packet[6:10], "big") << 1 | packet[10] >> 7
    return None


def write_pcr(packet, value):
    value %= WRAP
    return packet[:6] + (value >> 1).to_bytes(4, "big") + bytes([(value & 1) << 7 | packet[10] & 127]) + packet[11:]


def read_timestamp(b):
    return (b[0] >> 1 & 7) << 30 | b[1] << 22 | (b[2] >> 1) << 15 | b[3] << 7 | b[4] >> 1


def make_timestamp(prefix, value):
    value %= WRAP
    return bytes([prefix << 4 | value >> 30 << 1 | 1, value >> 22 & 255, (value >> 15 & 127) << 1 | 1,
                  value >> 7 & 255, (value & 127) << 1 | 1])


def pes_timestamps(packet):
    if pid(packet) not in (VIDEO, AUDIO) or not packet[1] & 0x40:
        return None
    pos = payload_offset(packet)
    assert packet[pos:pos + 3] == b"\0\0\1" and packet[pos + 7] & 0x80, "PESにPTSがありません"
    pts = read_timestamp(packet[pos + 9:])
    return pts, read_timestamp(packet[pos + 14:]) if packet[pos + 7] & 0x40 else pts


def shift(source, offset):
    """すべてのPTS/DTS/PCRにoffsetを加える。"""
    result = []
    for packet in source:
        if read_pcr(packet) is not None:
            packet = write_pcr(packet, read_pcr(packet) + offset)
        times = pes_timestamps(packet)
        if times:
            pos = payload_offset(packet) + 9
            both = bool(packet[pos - 2] & 0x40)
            times = make_timestamp(3 if both else 2, times[0] + offset) + (make_timestamp(1, times[1] + offset) if both else b"")
            packet = packet[:pos] + times + packet[pos + len(times):]
        result.append(packet)
    return result


def pmt_packet(counter, version, pcr_pid, streams):
    body = bytes([0xe0 | pcr_pid >> 8, pcr_pid & 255, 0xf0, 0])
    for stream_type, stream_pid, info in streams:
        body += bytes([stream_type, 0xe0 | stream_pid >> 8, stream_pid & 255, 0xf0, len(info)]) + info
    section = bytes([2, 0xb0, len(body) + 9, 0, 101, 0xc1 | version << 1, 0, 0]) + body
    crc = 0xffffffff
    for value in section:
        crc ^= value << 24
        for _ in range(8):
            crc = (crc << 1 ^ (0x04c11db7 if crc & 0x80000000 else 0)) & 0xffffffff
    return (bytes([0x47, 0x40 | PMT >> 8, PMT & 255, 0x10 | counter & 15, 0]) + section + crc.to_bytes(4, "big")).ljust(188, b"\xff")


class Output:
    def __init__(self, data):
        self.times, self.pcr, self.es, self.packets, last = {}, {}, {}, split(data), {}
        for packet in self.packets:
            number = pid(packet)
            has_payload = bool(packet[3] & 0x10)
            if number in last and number != 0x1fff:
                assert packet[3] & 15 == (last[number] + has_payload) & 15, f"連続性カウンターが不連続です: {number:#x}"
            last[number] = packet[3] & 15
            if read_pcr(packet) is not None:
                self.pcr.setdefault(number, []).append(read_pcr(packet))
            if pes_timestamps(packet):
                self.times.setdefault(number, []).append(pes_timestamps(packet))
            if number == VIDEO and has_payload:
                if packet[1] & 0x40:
                    self.es.setdefault(number, []).append(bytearray())
                self.es[number][-1].extend(packet[payload_offset(packet):])

    def video(self):
        return self.times.get(VIDEO, [])

    def nal_types(self):
        return [[nal[0] & 31 for nal in bytes(pes[9 + pes[8]:]).split(b"\0\0\1")[1:] if nal] for pes in self.es[VIDEO]]


class Tester:
    def __init__(self, args):
        self.exe, self.root = args.tsreplace.resolve(), args.work_dir.resolve()
        self.ffmpeg = [args.ffmpeg, "-v", "error", "-nostdin", "-y"]
        self.root.mkdir(parents=True, exist_ok=True)
        self.input = self.root / "source.ts"
        run(self.ffmpeg + ["-f", "lavfi", "-i", "testsrc2=size=320x180:rate=30000/1001", "-f", "lavfi", "-i", "sine=sample_rate=48000",
                           "-t", "8", "-c:v", "mpeg2video", "-b:v", "2M", "-g", "15", "-bf", "0", "-c:a", "aac",
                           "-mpegts_service_id", "101", self.input])
        self.source = split(self.input.read_bytes())
        self.replacement = self.encode("replacement.mp4")
        self.frames = len(Output(self.input.read_bytes()).video())

    def encode(self, name, *options):
        path = self.root / name
        run(self.ffmpeg + ["-i", self.input, "-an", "-c:v", "libx264", "-preset", "veryfast", "-b:v", "1M", *options, path])
        return path

    def replace(self, source, *options, replacement=None):
        source = b"".join(source)
        target, output = self.root / "input.ts", self.root / "output.ts"
        target.write_bytes(source)
        run([self.exe, "-i", target, "-r", replacement or self.replacement, "-o", output, *options])
        return Output(output.read_bytes())

    def pcr_layout(self, first, second):
        """PCRのPIDをfirstからsecondへ途中で変更する。"""
        result, tables = [], 0
        audio_counter = next(p[3] & 15 for p in self.source if pid(p) == AUDIO) - 1 & 15
        for index, packet in enumerate(self.source):
            target = first if index < len(self.source) // 2 else second
            if pid(packet) == PMT:
                packet = pmt_packet(tables, int(first != target), target, [(2, VIDEO, b""), (0x0f, AUDIO, b"")])
                tables += 1
            elif pid(packet) == AUDIO:
                audio_counter = packet[3] & 15
            value = read_pcr(packet)
            if value is not None and target != VIDEO:
                counter = audio_counter if target == AUDIO else 0
                result.append(write_pcr(bytes([0x47, target >> 8, target & 255, 0x20 | counter, 183, 0x10]) + bytes(6) + b"\xff" * 176, value))
                # 元の映像パケットのPCRは、スタッフィングに置き換える
                packet = packet[:5] + bytes([packet[5] & ~0x10]) + b"\xff" * 6 + packet[12:]
            result.append(packet)
        return result

    def test_pcr_pid_change(self):
        expected = [read_pcr(p) for p in self.source if read_pcr(p) is not None]
        audio = [p[4:] for p in self.source if pid(p) == AUDIO]
        for first in (VIDEO, AUDIO, PCR):
            for second in (VIDEO, AUDIO, PCR):
                output = self.replace(self.pcr_layout(first, second))
                assert sorted(v for values in output.pcr.values() for v in values) == expected, (hex(first), hex(second))
                assert [p[4:] for p in output.packets if pid(p) == AUDIO and p[3] & 0x10] == audio, (hex(first), hex(second))
                assert len(output.video()) == self.frames

    def test_header_length(self):
        """パラメータセットの長さを変え、1パケットに収まらない場合や、ちょうど埋まる場合を確認する。"""
        rand, sizes = random.Random(1), set()
        for _ in range(60):
            matrix = ["16," + ",".join(str(rand.randint(16, 16 + level)) for _ in range(count - 1))
                      for count, level in ((16, rand.choice((3, 6, 10, 16))), (64, rand.choice((12, 20, 30))))]
            path = self.encode("matrix.mp4", "-t", "2", "-x264-params", f"open-gop=1:keyint=30:bframes=3:cqm4={matrix[0]}:cqm8={matrix[1]}")
            data = path.read_bytes()
            pos = data.index(b"avcC")
            size = int.from_bytes(data[pos - 4:pos], "big")
            if size in sizes:
                continue
            sizes.add(size)
            output = self.replace(self.source, replacement=path)
            types = output.nal_types()
            assert all(set(t) & {1, 5} for t in types), f"映像データのないPESがあります (avcC {size})"
            assert len(types) == len(set(output.video())) >= 55, f"フレーム数が一致しません (avcC {size})"
            assert all(t[:3] == [9, 7, 8] for t in types if 7 in t and 1 in t)
        assert len(sizes) > 15

    def test_aud_order(self):
        path = self.encode("aud.mp4", "-x264-params", "open-gop=1:keyint=30:bframes=3:aud=1")
        types = self.replace(self.source, replacement=path).nal_types()
        headers = [t for t in types if 7 in t and 1 in t]  # IDR以外では、tsreplaceがパラメータセットを追加する
        assert len(types) == self.frames and len(headers) > 3
        assert all(t[0] == 9 and t.count(9) == t.count(7) == 1 for t in headers), headers

    def audio_first(self):
        """最初の音声PESを映像より前に移す。"""
        first_video = next(i for i, p in enumerate(self.source) if pid(p) == VIDEO)
        second_pes = [i for i, p in enumerate(self.source) if pid(p) == AUDIO and p[1] & 0x40][1]
        moved = [i for i in range(second_pes) if pid(self.source[i]) == AUDIO]
        return (self.source[:first_video] + [self.source[i] for i in moved]
                + [p for i, p in enumerate(self.source) if i >= first_video and i not in moved])

    def test_timestamp_wrap(self):
        source = self.audio_first()
        first = Output(b"".join(source)).video()[0][0]
        for options in ((), ("--start-point", "firstpacket"), ("--replace-delay", "90000"),
                        ("--start-point", "firstpacket", "--replace-delay", "90000")):
            base = self.replace(source, *options)
            assert len(base.video()) >= self.frames - 35 and base.times[AUDIO], options
            for position in (-1000, 0, 1, 45000, 89999, 90000, 91000):  # 開始点から見た、PTSが0に戻る位置
                offset = -(first + position) % WRAP
                output = self.replace(shift(source, offset), *options)
                for number in (VIDEO, AUDIO):
                    assert [((p - offset) % WRAP, (d - offset) % WRAP) for p, d in output.times.get(number, [])] == base.times[number], (options, position)

    def test_caption_timestamp(self):
        """映像・音声以外のPTSを、先頭パケットの時刻として使わない。"""
        offset = 20 * 90000
        source = shift(self.source, offset)
        first = Output(b"".join(source)).video()[0][0]
        for difference in (-2 * 90000, 10 * 90000):
            caption = (bytes([0x47, 0x40 | CAPTION >> 8, CAPTION & 255, 0x10]) + b"\0\0\1\xbd\0\xb2\x84\x80\5"
                       + make_timestamp(2, first + difference)).ljust(188, b"\xff")
            result, tables = [], 0
            for packet in source:
                if pid(packet) == PMT:
                    packet = pmt_packet(tables, 0, VIDEO, [(2, VIDEO, b""), (0x0f, AUDIO, b""), (6, CAPTION, b"\x52\1\x30\xfd\3\0\x08\x3d")])
                    tables += 1
                    result += [packet, caption] if tables == 1 else [packet]
                else:
                    result.append(packet)
            output = self.replace(result, "--start-point", "firstpacket")
            assert output.video()[0][0] == first and len(output.video()) == self.frames, difference

    def test_missing_timestamps(self):
        for name, options in (("raw.h264", ()), ("no_pts.avi", ("-bf", "2"))):
            path = self.encode(name, *options)
            result = subprocess.run([str(a) for a in (self.exe, "-i", self.input, "-r", path, "-o", self.root / "output.ts")],
                                    stdout=subprocess.PIPE, stderr=subprocess.PIPE)
            assert result.returncode and b"no timestamps" in result.stdout + result.stderr, name

    def test_tail(self):
        for cut in (0, 50, 150, 300, 700, 1100):
            source = self.source[:len(self.source) - cut]
            frames = len(Output(b"".join(source)).video())
            assert len(self.replace(source).video()) >= frames, cut

    def test_write_errors(self):
        command = [str(a) for a in (self.exe, "-i", self.input, "-r", self.replacement)]
        process = subprocess.Popen(command + ["-o", "-"], stdout=subprocess.PIPE, stderr=subprocess.DEVNULL, restore_signals=False)
        process.stdout.read(100000)
        process.stdout.close()
        assert process.wait(60), "パイプの書き込みエラーが無視されています"
        if sys.platform != "linux":
            return
        with open("/dev/full", "wb") as full:
            assert subprocess.run(command + ["-o", "-"], stdout=full, stderr=subprocess.DEVNULL).returncode
        import resource
        import signal
        output = self.root / "limited.ts"
        run(command + ["-o", output])
        size = os.path.getsize(output)

        def limit():
            signal.signal(signal.SIGXFSZ, signal.SIG_IGN)
            resource.setrlimit(resource.RLIMIT_FSIZE, (size - 1000, size - 1000))
        output.unlink()
        result = subprocess.run(command + ["-o", output], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
                                preexec_fn=limit, restore_signals=False)
        assert result.returncode, "ファイルの末尾の書き込みエラーが無視されています"


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--tsreplace", required=True, type=Path)
    parser.add_argument("--work-dir", required=True, type=Path)
    parser.add_argument("--ffmpeg", default="ffmpeg", help="libx264を含むffmpeg")
    tester, failed = Tester(parser.parse_args()), 0
    for name in [n for n in dir(Tester) if n.startswith("test_")]:
        try:
            getattr(tester, name)()
            print(f"PASS {name}", flush=True)
        except (AssertionError, RuntimeError) as error:
            failed += 1
            print(f"FAIL {name}: {str(error)[-600:]}", flush=True)
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
