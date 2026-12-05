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


def psi_crc(data):
    crc = 0xffffffff
    for value in data:
        crc ^= value << 24
        for _ in range(8):
            crc = (crc << 1 ^ (0x04c11db7 if crc & 0x80000000 else 0)) & 0xffffffff
    return crc


def psi_section(table, program, version, body):
    length = len(body) + 9
    section = bytes([table, 0xb0 | length >> 8, length & 255]) + program.to_bytes(2, "big")
    section += bytes([0xc1 | version << 1, 0, 0]) + body
    return section + psi_crc(section).to_bytes(4, "big")


def psi_packets(number, counter, section):
    data = b"\x00" + section
    packets = []
    for offset in range(0, len(data), 184):
        start = 0x40 if offset == 0 else 0
        header = bytes([0x47, start | number >> 8, number & 255, 0x10 | counter & 15])
        packets.append((header + data[offset:offset + 184]).ljust(188, b"\xff"))
        counter += 1
    return packets


def psi_sections(packets, number):
    pending = bytearray()
    for packet in packets:
        if pid(packet) != number or not packet[3] & 0x10:
            continue
        offset = payload_offset(packet)
        if packet[1] & 0x40:
            assert not pending
            offset += 1 + packet[offset]
        elif not pending:
            continue
        pending.extend(packet[offset:])
        if len(pending) < 3:
            continue
        length = 3 + ((pending[1] & 15) << 8) + pending[2]
        if len(pending) >= length:
            section = bytes(pending[:length])
            assert psi_crc(section) == 0
            yield section
            pending.clear()
    assert not pending


def pat_section(version, programs):
    body = b"".join(program.to_bytes(2, "big") + (0xe000 | pmt_pid).to_bytes(2, "big")
                    for program, pmt_pid in programs)
    return psi_section(0, 1, version, body)


def pmt_section(version, pcr_pid, streams, program=101, program_info=b""):
    body = (0xe000 | pcr_pid).to_bytes(2, "big")
    body += (0xf000 | len(program_info)).to_bytes(2, "big") + program_info
    for stream_type, stream_pid, info in streams:
        body += bytes([stream_type]) + (0xe000 | stream_pid).to_bytes(2, "big")
        body += (0xf000 | len(info)).to_bytes(2, "big") + info
    return psi_section(2, program, version, body)


def es_entries(section):
    """PMTのESの記述を、PIDごとに出現順で返す。"""
    entries, pos = {}, 12 + ((section[10] & 15) << 8 | section[11])
    while pos + 5 <= len(section) - 4:
        length = 5 + ((section[pos + 3] & 15) << 8 | section[pos + 4])
        entries[(section[pos + 1] & 31) << 8 | section[pos + 2]] = section[pos:pos + length]
        pos += length
    return entries


def pmt_packet(counter, version, pcr_pid, streams):
    return psi_packets(PMT, counter, pmt_section(version, pcr_pid, streams))[0]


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

    def test_shared_pmt_pid(self):
        source, counter = [], 0
        other = pmt_section(7, 0x201, [(2, 0x201, b"")], program=102)
        for packet in self.source:
            if pid(packet) == 0:
                source += psi_packets(0, packet[3] & 15, pat_section(0, [(101, PMT), (102, PMT)]))
            elif pid(packet) == PMT:
                selected = pmt_section(0, VIDEO, [(2, VIDEO, b""), (15, AUDIO, b"")])
                # PMTs for both programs can be packed into one TS packet.
                source += psi_packets(PMT, counter, selected + other)
                counter += 1
            else:
                source.append(packet)
        for flags in ((), ("--preserve-other-services",)):
            output = self.replace(source, *flags)
            sections = list(psi_sections(output.packets, PMT))
            selected = [s for s in sections if s[3:5] == b"\x00\x65"]
            preserved = [s for s in sections if s[3:5] == b"\x00\x66"]
            assert selected and all(s[12] == 0x1b for s in selected)
            assert preserved == ([other] * len(selected) if flags else [])

    def test_single_service_psi(self):
        """1サービスの録画では、PATを入力のまま出力し、PMTは置き換える映像とPCRのPID以外を変えない。"""
        output = self.replace(self.source)
        assert [p for p in output.packets if pid(p) == 0] == [p for p in self.source if pid(p) == 0]
        before, after = list(psi_sections(self.source, PMT)), list(psi_sections(output.packets, PMT))
        assert len(set(before)) == 1 and len(set(after)) == 1 and len(after) == len(before)
        before, after = before[0], after[0]
        assert after[3:8] == before[3:8]  # program_number、version、section_number
        info = 12 + ((before[10] & 15) << 8 | before[11])
        assert after[10:info] == before[10:info]
        old, new = es_entries(before), es_entries(after)
        assert list(new) == list(old) and new[AUDIO] == old[AUDIO] and new[VIDEO][0] == 0x1b

    def test_shared_pmt_preroll(self):
        """PMTのPIDを共有し、対象でないprogramのPMTが先に届いても、プリロールには対象のPMTを使う。"""
        source, counter = [], 0
        other = pmt_section(7, 0x201, [(2, 0x201, b"")], program=102)
        selected = pmt_section(0, VIDEO, [(2, VIDEO, b""), (15, AUDIO, b"")])
        for packet in self.source:
            if pid(packet) == 0:
                source += psi_packets(0, packet[3] & 15, pat_section(0, [(101, PMT), (102, PMT)]))
            elif pid(packet) == PMT:
                source += psi_packets(PMT, counter, other + selected)
                counter += 1
            else:
                source.append(packet)
        output = self.replace(source, "--preserve-other-services", "--startup-preroll", "200")
        programs = [int.from_bytes(s[3:5], "big") for s in psi_sections(output.packets, PMT)]
        assert programs[:10] == [101] * 10, programs[:12]
        assert 102 in programs

    def test_fragmented_pmt_update(self):
        source, counter, updated = [], 0, False
        for index, packet in enumerate(self.source):
            if pid(packet) != PMT:
                source.append(packet)
                continue
            late = index >= len(self.source) // 2
            if late and updated:
                continue
            info = bytes([0x80, 200]) + bytes([int(late)]) * 200
            section = pmt_section(int(late), VIDEO, [(2, VIDEO, b""), (15, AUDIO, b"")], program_info=info)
            packets = psi_packets(PMT, counter, section)
            assert len(packets) == 2
            source += packets
            counter += len(packets)
            updated = late
        sections = list(psi_sections(self.replace(source).packets, PMT))
        assert sections and {s[5] >> 1 & 31 for s in sections} == {0, 1}
        assert sections[-1][14:214] == bytes([1]) * 200

    def test_service_added_after_start(self):
        source, late, announced = [], False, False
        for index, packet in enumerate(self.source):
            if pid(packet) == 0:
                late = index >= len(self.source) // 2
                programs = [(101, PMT), (102, PMT + 1)] if late else [(101, PMT)]
                packet = psi_packets(0, packet[3] & 15, pat_section(int(late), programs))[0]
            elif late and pid(packet) == PMT:
                other = pmt_section(0, 0x201, [(2, 0x201, b"")], program=102)
                source += psi_packets(PMT + 1, packet[3] & 15, other)
                announced = True
            elif announced and pid(packet) == VIDEO:
                source.append(bytes([packet[0], (packet[1] & 0xe0) | 2, 1]) + packet[3:])
            source.append(packet)
        for flags in ((), ("--preserve-other-services",)):
            output = self.replace(source, *flags)
            pats = list(psi_sections(output.packets, 0))
            assert pats and max(len(s) for s in pats) == (20 if flags else 16)
            # 入力のPAT (version 0) の後、作り直したPATはversionを1つだけ上げる
            versions = [s[5] >> 1 & 31 for s in pats]
            assert versions == sorted(versions) and set(versions) == {0, 1}, versions
            assert any(pid(p) == PMT + 1 for p in output.packets) == bool(flags)
            assert any(pid(p) == 0x201 for p in output.packets) == bool(flags)

    def test_pmt_version_on_pcr_pid_collision(self):
        source, collision = [], False
        for index, packet in enumerate(self.source):
            if pid(packet) == 0:
                packet = psi_packets(0, packet[3] & 15, pat_section(0, [(101, PMT), (102, PMT + 1)]))[0]
            elif pid(packet) == PMT:
                packet = pmt_packet(packet[3] & 15, 31, VIDEO, [(2, VIDEO, b""), (15, AUDIO, b"")])
                if not collision and index >= len(self.source) // 2:
                    other = pmt_section(0, 0x201, [(2, 0x201, b""), (15, PCR, b"")], program=102)
                    source += psi_packets(PMT + 1, 0, other)
                    collision = True
                if collision:
                    continue  # No fresh target PMT announces the PCR PID reassignment.
            source.append(packet)
        output = self.replace(source, "--preserve-other-services")
        sections = list(psi_sections(output.packets, PMT))
        versions_and_pids = {(s[5] >> 1 & 31, (s[8] & 31) << 8 | s[9]) for s in sections}
        assert versions_and_pids == {(31, PCR), (0, PCR - 1)}
        assert output.pcr[PCR] and output.pcr[PCR - 1]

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
