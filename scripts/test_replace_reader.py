#!/usr/bin/env python3
"""置換映像と入力の映像の読み込みについて、コンテナの違いや、欠けたり壊れたりしたデータの扱いを確認する。"""

import argparse
import random
import re
import subprocess
import sys
from pathlib import Path

from test_replace_output import AUDIO, VIDEO, Output, payload_offset, pid, run, split

TIMEOUT = 120


class Tester:
    def __init__(self, args):
        self.exe, self.root = args.tsreplace.resolve(), args.work_dir.resolve()
        self.ffmpeg = [args.ffmpeg, "-v", "error", "-nostdin", "-y"]
        self.root.mkdir(parents=True, exist_ok=True)
        self.output = self.root / "output.ts"
        self.input = self.root / "source.ts"
        # 映像の解析に使われるデータ量を超えられるよう、ビットレートを高くする
        run(self.ffmpeg + ["-f", "lavfi", "-i", "testsrc2=size=640x360:rate=30000/1001", "-f", "lavfi", "-i", "sine=sample_rate=48000",
                           "-t", "16", "-c:v", "mpeg2video", "-b:v", "20M", "-minrate", "20M", "-maxrate", "20M", "-bufsize", "8M",
                           "-g", "15", "-c:a", "aac", "-mpegts_service_id", "101", self.input])
        self.source = split(self.input.read_bytes())
        source = Output(self.input.read_bytes())
        self.frames, self.start = len(source.video()), source.video()[0][0]
        self.audio = self.audio_payloads(source)

    @staticmethod
    def audio_payloads(output):
        return [p[4:] for p in output.packets if pid(p) == AUDIO and p[3] & 0x10]

    def encode(self, name, codec="libx264", *options):
        path = self.root / name
        defaults = {"libx264": ["-preset", "veryfast", "-bf", "3"],
                    "libx265": ["-preset", "ultrafast", "-x265-params", "log-level=error:bframes=4:b-pyramid=1:repeat-headers=1"],
                    "mpeg2video": ["-bf", "2", "-b:v", "3M"]}[codec]
        run(self.ffmpeg + ["-i", self.input, "-an", "-c:v", codec, *defaults, "-g", "60", *options, path])
        return path

    def execute(self, replacement, source=None):
        self.output.unlink(missing_ok=True)
        return subprocess.run([str(a) for a in (self.exe, "-i", source or self.input, "-r", replacement, "-o", self.output)],
                              stdout=subprocess.PIPE, stderr=subprocess.STDOUT, timeout=TIMEOUT)

    def replace(self, replacement, source=None):
        result = self.execute(replacement, source)
        assert result.returncode == 0, (result.returncode, result.stdout[-400:].decode(errors="replace"))
        return Output(self.output.read_bytes())

    def picture_hashes(self, path):
        lines = run(self.ffmpeg + ["-i", path, "-map", "0:v:0", "-fps_mode", "passthrough", "-f", "framemd5", "-"]).stdout.decode().splitlines()
        return [line.split(",")[-1].strip() for line in lines if line and not line.startswith("#")]

    def check_video(self, output, name):
        video = output.video()
        dts = [d for _, d in video]
        assert len({p for p, _ in video}) == self.frames, (name, len(video))
        assert min(p for p, _ in video) == self.start, name
        assert all(a < b for a, b in zip(dts, dts[1:])), (name, "DTSが逆行しています", dts[:6])
        assert all(d <= p for p, d in video), (name, "DTSがPTSより後です")

    def test_containers(self):
        for codec in ("libx264", "libx265", "mpeg2video"):
            for extension in ("mp4", "mkv", "ts", "nut"):
                name = f"{codec}.{extension}"
                self.check_video(self.replace(self.encode(name, codec)), name)

    def test_unusable_start(self):
        """入力の先頭の映像が欠けていたり、復号できなかったりしても、残りの映像と音声を出力する。"""
        replacement, noise = self.encode("replacement.mp4"), random.Random(1).randbytes(1 << 16)

        def damage(packet, mode, position):
            offset = payload_offset(packet)
            data = noise[position:]
            if mode == "scrambled":
                return packet[:3] + bytes([packet[3] | 0xc0]) + packet[4:offset] + data[:188 - offset]
            if packet[1] & 0x40:
                offset += 9 + packet[offset + 8]
            return packet[:offset] + data[:188 - offset]
        for mode in ("missing", "scrambled", "undecodable"):
            result, source = [], self.root / "damaged.ts"
            for index, packet in enumerate(self.source):
                if pid(packet) == VIDEO and index < len(self.source) * 3 // 4:
                    if mode == "missing":
                        continue
                    packet = damage(packet, mode, index * 7 % 60000)
                result.append(packet)
            source.write_bytes(b"".join(result))
            output = self.replace(replacement, source)
            assert len(output.video()) >= 90, (mode, len(output.video()))
            assert self.audio_payloads(output) == self.audio, (mode, "音声が欠けています")

    def test_edit_list(self):
        """GOPの途中から切り出したmp4でも、最初に表示するフレームを開始点に合わせる。"""
        for codec in ("libx264", "libx265"):
            path = self.encode(f"{codec}.mp4", codec)
            for start in ("0.5", "1.3", "2.5"):
                cut = self.root / "cut.mp4"
                run(self.ffmpeg + ["-ss", start, "-i", path, "-c", "copy", cut])
                shown = self.picture_hashes(cut)
                video = self.replace(cut).video()
                times = sorted(p for p, _ in video)
                assert len(times) > len(shown), "非表示のフレームを含む素材になっていません"
                assert sum(p >= self.start - 100 for p in times) == len(shown), (codec, start, len(shown))
                assert abs(times[-len(shown)] - self.start) < 100, (codec, start, times[-len(shown)] - self.start)
                assert self.picture_hashes(self.output)[-len(shown):] == shown, (codec, start, "映像の内容が一致しません")

    @staticmethod
    def shrink_box(data, name, keep, tail=b""):
        """ボックスの内容を先頭のkeepバイトとtailだけにし、残りをfreeボックスにする。"""
        pos = data.index(name) - 4
        size = int.from_bytes(data[pos:pos + 4], "big")
        box = name + data[pos + 8:pos + 8 + keep] + tail
        box = (len(box) + 4).to_bytes(4, "big") + box
        rest = size - len(box)
        return data[:pos] + box + rest.to_bytes(4, "big") + b"free" + bytes(rest - 8) + data[pos + size:]

    def test_in_band_headers(self):
        """パラメータセットが映像データの中にだけあるmp4も読み込める。"""
        path = self.encode("hevc.mp4", "libx265", "-tag:v", "hev1")
        path.write_bytes(self.shrink_box(path.read_bytes(), b"hvcC", 22, b"\0"))
        self.check_video(self.replace(path), "hevc")
        path = self.encode("avc.mp4", "libx264", "-x264-params", "repeat-headers=1")
        path.write_bytes(self.shrink_box(path.read_bytes(), b"avcC", 5, b"\xe0\0"))
        self.check_video(self.replace(path), "h264")

    def test_broken_hevc(self):
        """NALの長さが壊れている場合は、異常終了せずにエラーにする。"""
        path = self.encode("broken.mp4", "libx265")
        data = path.read_bytes()
        position = data.index(b"mdat") + 4
        for _ in range(3):  # 最初のキーフレームのNALをいくつか読み飛ばす
            position += 4 + int.from_bytes(data[position:position + 4], "big")
        for size in (0x100000, 0x7fffffff, 0xffffffff):
            path.write_bytes(data[:position] + size.to_bytes(4, "big") + data[position + 4:])
            result = self.execute(path)
            assert 0 < result.returncode < 256, (hex(size), result.returncode)
            assert b"invalid NAL unit size" in result.stdout, hex(size)
        header = data.index(b"hvcC") + 4
        for offset, value in ((22, b"\xff"), (24, b"\xff\xff"), (26, b"\xff\xff")):
            path.write_bytes(data[:header + offset] + value + data[header + offset + len(value):])
            assert 0 <= self.execute(path).returncode < 256, offset

    def test_no_keyframe(self):
        source = self.encode("long-gop.ts", "libx264", "-g", "240", "-bf", "0")
        replacement = self.root / "without-keyframe.ts"
        run(self.ffmpeg + ["-i", source, "-ss", "1", "-t", "1", "-map", "0:v", "-c", "copy", "-copyinkf", replacement])
        previous = b"existing recording"
        self.output.write_bytes(previous)
        result = subprocess.run(
            [str(a) for a in (self.exe, "-i", self.input, "-r", replacement, "-o", self.output)],
            stdout=subprocess.PIPE, stderr=subprocess.STDOUT, timeout=TIMEOUT)
        assert 0 < result.returncode < 256 and b"without a keyframe" in result.stdout, result.stdout[-1000:]
        assert self.output.read_bytes() == previous

    def test_first_packet_selected_service(self):
        source = self.root / "two-services.ts"
        run(self.ffmpeg + ["-f", "lavfi", "-i", "testsrc2=size=160x90:rate=25",
                           "-itsoffset", "5", "-f", "lavfi", "-i", "color=blue:size=160x90:rate=25",
                           "-map", "0:v", "-map", "1:v", "-c:v", "mpeg2video", "-g", "12", "-t", "9",
                           "-program", "program_num=102:st=0", "-program", "program_num=101:st=1", source])
        replacement = self.encode("service-replacement.mp4", "libx264", "-t", "2", "-bf", "0")
        result = subprocess.run(
            [str(a) for a in (self.exe, "-i", source, "-r", replacement, "-o", self.output,
                              "--service", 101, "--start-point", "firstpacket")],
            stdout=subprocess.PIPE, stderr=subprocess.STDOUT, timeout=TIMEOUT)
        assert result.returncode == 0, result.stdout[-1000:]
        frame = re.search(rb"First frame\s+PTS:\s+(\d+)", result.stdout)
        assert frame, result.stdout[-1000:]
        timestamps = Output(self.output.read_bytes()).times.get(0x101, [])
        assert timestamps and min(p for p, _ in timestamps) == int(frame[1]), result.stdout[-1000:]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--tsreplace", required=True, type=Path)
    parser.add_argument("--work-dir", required=True, type=Path)
    parser.add_argument("--ffmpeg", default="ffmpeg", help="libx264とlibx265を含むffmpeg")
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
