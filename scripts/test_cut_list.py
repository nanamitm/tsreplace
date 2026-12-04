#!/usr/bin/env python3
"""カットリストによるカットとトリムについて、結合部の音声のずれと、壊れた時刻や特殊な多重化の扱いを確認する。"""

import argparse
import subprocess
import sys
from pathlib import Path

from test_replace_output import (AUDIO, CAPTION, PCR, PMT, VIDEO, WRAP, Tester as ReplaceTester, make_timestamp, payload_offset, pid,
                                 pmt_packet, read_pcr, read_timestamp, run, shift, split, write_pcr)

TIMEOUT = 120
FRAME = 1920  # 48kHzのAAC 1フレーム


def difference(a, b):
    return (a - b + WRAP // 2) % WRAP - WRAP // 2


def pes_data_list(packets, number):
    """PIDのPESを、TSパケットにまたがるヘッダーも含めて組み立てる。"""
    result = []
    for packet in packets:
        if pid(packet) != number or not packet[3] & 0x10:
            continue
        if packet[1] & 0x40:
            result.append(bytearray())
        if result:
            result[-1].extend(packet[payload_offset(packet):])
    return result


def pes_list(packets, number):
    """PIDのPESを、(PTS, ペイロード)のリストにする。PTSがなければNone。"""
    result = []
    for pes in pes_data_list(packets, number):
        assert pes[:3] == b"\0\0\1", "PESヘッダがありません"
        pts = read_timestamp(pes[9:]) if pes[7] & 0x80 else None
        result.append((pts, pes[9 + pes[8]:]))
    return result


def audio_frames(packets):
    """音声のフレームを、(PTS, データ)のリストにする。"""
    data, marks = bytearray(), []
    for pts, payload in pes_list(packets, AUDIO):
        if pts is not None:
            marks.append((len(data), pts))
        data += payload
    result, position, pts = [], 0, None
    while position < len(data):
        assert data[position] == 0xff and data[position + 1] & 0xf6 == 0xf0, "音声のフレームがつながっていません"
        size = (data[position + 3] & 3) << 11 | data[position + 4] << 3 | data[position + 5] >> 5
        assert position + size <= len(data), "音声のフレームが途中で切れています"
        while marks and marks[0][0] <= position:
            pts = marks.pop(0)[1]
        result.append((pts % WRAP, bytes(data[position:position + size])))
        pts, position = pts + FRAME, position + size
    return result


def make_pes(number, stream_id, pts, body, counter, first_payload=184, dts=None):
    """PESを作り、(TSパケットのリスト, 次の連続性カウンター)を返す。"""
    timing = b"\x80\0\0"
    if dts is not None:
        timing = b"\x80\xc0\x0a" + make_timestamp(3, pts) + make_timestamp(1, dts)
    elif pts is not None:
        timing = b"\x80\x80\x05" + make_timestamp(2, pts)
    data = b"\0\0\1" + bytes([stream_id]) + (len(timing) + len(body)).to_bytes(2, "big") + timing + body
    return make_packets(number, data, counter, first_payload)


def make_packets(number, data, counter, first_payload=184):
    """PESのデータをTSパケットに分け、(TSパケットのリスト, 次の連続性カウンター)を返す。"""
    packets, position = [], 0
    while position < len(data):
        part = data[position:position + (184 if position else first_payload)]
        stuffing = b"" if len(part) == 184 else bytes([183 - len(part)]) + (b"\0" + b"\xff" * (182 - len(part)) if len(part) < 183 else b"")
        packets.append(bytes([0x47, (0 if position else 0x40) | number >> 8, number & 255, (0x30 if stuffing else 0x10) | counter & 15])
                       + stuffing + part)
        counter += 1
        position += len(part)
    return packets, counter


class Tester:
    def __init__(self, args):
        self.exe, self.root = args.tsreplace.resolve(), args.work_dir.resolve()
        self.ffmpeg = [args.ffmpeg, "-v", "error", "-nostdin", "-y"]
        self.root.mkdir(parents=True, exist_ok=True)
        self.input, self.output = self.root / "input.ts", self.root / "output.ts"
        source = self.root / "source.ts"
        # 音声のフレームを互いに区別できるよう、ノイズにする
        run(self.ffmpeg + ["-f", "lavfi", "-i", "testsrc2=size=320x180:rate=30000/1001", "-f", "lavfi", "-i", "aevalsrc=random(0)*0.3:s=48000",
                           "-t", "12", "-c:v", "mpeg2video", "-b:v", "2M", "-g", "15", "-bf", "2", "-c:a", "aac", "-b:a", "128k",
                           "-mpegts_service_id", "101", source])
        self.source = split(source.read_bytes())
        self.video = sorted(pts for pts, _ in pes_list(self.source, VIDEO))
        self.frames = audio_frames(self.source)

    def with_captions(self):
        """PCRより0.5秒先の字幕を、0.2秒ごとに加える。"""
        result, count, tables, last = [], 0, 0, None
        for packet in self.source:
            if pid(packet) == PMT:
                packet = pmt_packet(tables, 0, VIDEO, [(2, VIDEO, b""), (0x0f, AUDIO, b""), (6, CAPTION, b"\x52\x01\x30")])
                tables += 1
            result.append(packet)
            pcr = read_pcr(packet)
            if pcr is not None and (last is None or pcr - last >= 18000):
                result += make_pes(CAPTION, 0xbd, pcr + 45000, b"caption %04d" % count, count)[0]
                last, count = pcr, count + 1
        return result

    def with_text_pes(self, insertion_clock, caption_pts, marker, *, first_payload=184, dts=None, audio=True):
        """指定したPCRまで待ち、字幕と文字スーパーのPESを挿入する。"""
        packets = [packet for number in (CAPTION, CAPTION + 1)
                   for packet in make_pes(number, 0xbd, caption_pts, marker, 0, first_payload, dts)[0]]
        return self.with_inserted(insertion_clock, packets, audio=audio)

    def with_inserted(self, insertion_clock, packets, *, audio=True):
        """PMTに字幕と文字スーパーを加え、指定したPCRに達したところでパケットを挿入する。"""
        superimpose = CAPTION + 1
        result, tables, inserted = [], 0, False
        streams = [(2, VIDEO, b"")]
        if audio:
            streams.append((15, AUDIO, b""))
        streams.extend([(6, CAPTION, b"\x52\x01\x30"), (6, superimpose, b"\x52\x01\x38")])
        for packet in self.source:
            if not audio and pid(packet) == AUDIO:
                continue
            if pid(packet) == PMT:
                packet = pmt_packet(tables, 0, VIDEO, streams)
                tables += 1
            result.append(packet)
            pcr = read_pcr(packet)
            if not inserted and pcr is not None and pcr >= insertion_clock:
                result += packets
                inserted = True
        assert inserted
        return result

    def with_audio_size(self, size):
        """フレームの区切りと関係なく、音声をsizeバイトごとのPESにする。フレームが始まらないPESにはPTSを付けない。"""
        data = b"".join(frame for _, frame in self.frames)
        starts, position = [], 0
        for pts, frame in self.frames:
            starts.append((position, pts))
            position += len(frame)
        pes, counter = [], 0
        for position in range(0, len(data), size):
            pts = next((pts for start, pts in starts if position <= start < position + size), None)
            packets, counter = make_pes(AUDIO, 0xc0, pts, data[position:position + size], counter)
            pes.append((pts, packets))
        result = []
        for packet in self.source:
            if pid(packet) == AUDIO:
                continue
            pcr = read_pcr(packet)
            while pcr is not None and pes and (pes[0][0] is None or pes[0][0] - pcr < 30000):  # PCRの約0.3秒先まで送る
                result += pes.pop(0)[1]
            result.append(packet)
        return result + [packet for _, packets in pes for packet in packets]

    def execute(self, source, cuts=(), head=None, tail=None, offset=0):
        """カットするフレーム番号の範囲などを指定して実行する。"""
        self.kept = [i for i in range(len(self.video)) if not any(a <= i < b for a, b in cuts)
                     and (head or 0) <= i < (len(self.video) if tail is None else tail)]
        replacement = self.root / ("replacement_" + "_".join(str(v) for v in (*sum(cuts, ()), "head", head, "tail", tail)) + ".mp4")
        if not replacement.exists():
            frames = "+".join(f"between(n,{a},{b - 1})" for a, b in cuts) or "0"
            run(self.ffmpeg + ["-i", self.root / "source.ts", "-an", "-vf",
                               f"select='not({frames})*gte(n,{head or 0})*lt(n,{tail or 100000})',setpts=N*1001/30000/TB",
                               "-r", "30000/1001", "-c:v", "libx264", "-preset", "veryfast", replacement])

        def time(index):
            return (self.video[index] + offset) % WRAP
        lines = [f"cut -1 {time(head)}"] if head is not None else []
        lines += [f"cut {time(a)} {time(b)}" for a, b in cuts] + ([f"cut {time(tail)} -1"] if tail is not None else [])
        self.input.write_bytes(b"".join(source))
        return self.start(replacement, lines)

    def start(self, replacement, lines):
        cut = self.root / "cut.txt"
        cut.write_text("\n".join(["# tsreplace-cut-v2", "timebase=90000", *lines]) + "\n")
        self.output.unlink(missing_ok=True)
        return subprocess.run([str(a) for a in (self.exe, "-i", self.input, "-r", replacement, "-o", self.output, "--cut-list", cut)],
                              stdout=subprocess.PIPE, stderr=subprocess.STDOUT, timeout=TIMEOUT)

    def check(self, name, source, cuts=(), head=None, tail=None, offset=0):
        result = self.execute(source, cuts, head, tail, offset)
        assert result.returncode == 0, (name, result.returncode, result.stdout[-400:].decode(errors="replace"))
        output = split(self.output.read_bytes())
        ranges = [(self.video[a], self.video[b]) for a, b in cuts]

        def is_kept(pts):
            return (not any(a <= pts < b for a, b in ranges) and (head is None or pts > self.video[head] - FRAME)
                    and (tail is None or pts < self.video[tail]))

        def map_time(pts):
            return (pts - sum(max(0, min(pts, b) - a) for a, b in ranges if pts > a) + offset) % WRAP
        video = [pts for pts, _ in pes_list(output, VIDEO)]
        assert len(video) == len(self.kept), (name, "映像の枚数", len(video), len(self.kept))
        assert map_time(self.video[self.kept[0]]) in video, (name, "映像の開始時刻")
        # 残すべき音声のフレームだけが、すべて正しい時刻で出力されている
        expected = [(map_time(pts), frame) for pts, frame in self.frames if is_kept(pts)]
        actual = audio_frames(output)
        assert [frame for _, frame in actual] == [frame for _, frame in expected], (name, "音声のフレーム", len(actual), len(expected))
        assert all(abs(difference(a[0], b[0])) <= 1 for a, b in zip(actual, expected)), (name, "音声の時刻")
        joints = [difference(b[0], a[0]) - FRAME for a, b in zip(actual, actual[1:])]
        assert all(abs(error) < FRAME for error in joints), (name, "結合部のずれ", max(joints, key=abs) / 90)
        source_clock = [difference(read_pcr(p), offset) for p in source if read_pcr(p) is not None]
        allowed = {map_time(pcr) for pcr in source_clock if not any(a <= pcr < b for a, b in ranges)}
        clock = [read_pcr(p) for p in output if read_pcr(p) is not None]
        assert clock and set(clock) <= allowed, (name, "PCR")
        return output, len(clock)

    def test_joint(self):
        sources = [("aligned", self.source)] + [(size, self.with_audio_size(size)) for size in (300, 400, 1500)]
        for cuts, head, tail in ((((100, 200),), None, None), (((101, 205),), None, None), (((60, 100), (150, 200), (260, 290)), None, None),
                                 (((0, 50),), None, None), ((), 41, None), ((), None, 300), (((100, 200),), 40, 301)):
            for name, source in sources:
                self.check((name, cuts, head, tail), source, cuts, head, tail)

    def test_all_adts_audio_tracks(self):
        second, third = 0x102, 0x103
        source, tables = [], 0
        for packet in self.source:
            if pid(packet) == PMT:
                packet = pmt_packet(tables, 0, VIDEO, [(2, VIDEO, b""), (15, AUDIO, b"\x52\x01\x10"),
                                                       (15, second, b"\x52\x01\x11"), (15, third, b"\x52\x01\x12")])
                tables += 1
            source.append(packet)
            if pid(packet) == AUDIO:
                source.extend(packet[:2] + bytes([number & 255]) + packet[3:] for number in (second, third))

        output, _ = self.check("three ADTS tracks", source, ((100, 200),), 40, 301)
        primary = pes_list(output, AUDIO)
        assert primary and pes_list(output, second) == primary and pes_list(output, third) == primary

    def test_wrap(self):
        for index in (30, 150, 250, 299):
            for delta in (0, 3003):
                offset = WRAP - self.video[index] + delta
                self.check(("wrap", index, delta), shift(self.source, offset), ((100, 200),), 20, 300, offset)

    def test_pcr_on_audio(self):
        """PCRが音声のPIDにある場合や、途中で移る場合も、音声をPTSでカットする。"""
        layouts = {pair: ReplaceTester.pcr_layout(self, *pair) for pair in ((AUDIO, AUDIO), (VIDEO, AUDIO), (AUDIO, PCR))}
        packets, tables, pcr = [], 0, None
        for packet in self.source:  # 音声のペイロードと同じパケットにPCRを入れる
            if pid(packet) == PMT:
                packet = pmt_packet(tables, 0, AUDIO, [(2, VIDEO, b""), (0x0f, AUDIO, b"")])
                tables += 1
            if read_pcr(packet) is not None:
                pcr = read_pcr(packet)
                packet = packet[:5] + bytes([packet[5] & ~0x10]) + b"\xff" * 6 + packet[12:]
            if pid(packet) == AUDIO and pcr is not None and packet[3] & 0x20 and packet[4] >= 7:
                packet = write_pcr(packet[:5] + bytes([packet[5] | 0x10]) + bytes(6) + packet[12:], pcr)
                pcr = None
            packets.append(packet)
        layouts["same packet"] = packets
        for name, source in layouts.items():
            for head, tail in ((None, None), (40, 300)):
                self.check((name, head), source, ((100, 200),), head, tail)

    def test_damaged_timestamp(self):
        """1つだけ大きく進んだPTSがあっても、トリムの位置に達したと判断しない。"""
        source = self.with_captions()
        for head, tail in ((None, 300), (200, None)):
            _, clocks = self.check("captions", source, (), head, tail)
            for number, position in ((VIDEO, 100), (AUDIO, 20), (CAPTION, 15)):
                damaged, count = [], 0
                for packet in source:
                    if pid(packet) == number and packet[1] & 0x40:
                        count += 1
                        if count == position:
                            offset = payload_offset(packet) + 9
                            prefix, pts = packet[offset] >> 4, read_timestamp(packet[offset:])
                            packet = packet[:offset] + make_timestamp(prefix, pts + 90000 * 3600) + packet[offset + 5:]
                    damaged.append(packet)
                name = (hex(number), head, tail)
                output, actual = self.check(name, damaged, (), head, tail)
                assert actual == clocks, (name, "PCRの数", actual, clocks)
                assert len(pes_list(output, CAPTION)) >= (50 if tail else 25), (name, "字幕が欠けています")

    def test_split_text_pes_timestamps(self):
        first, last = 100, 200
        pts, dts = self.video[230], self.video[229]
        cut_duration = self.video[last] - self.video[first]
        for prefix in (11, 16):
            source = self.with_text_pes(self.video[228], pts, b"split header", first_payload=prefix, dts=dts)
            output, _ = self.check(("split text PES", prefix), source, ((first, last),))
            for number in (CAPTION, CAPTION + 1):
                output_pes, = pes_data_list(output, number)
                assert output_pes[19:] == b"split header"
                assert read_timestamp(output_pes[9:]) == pts - cut_duration
                assert read_timestamp(output_pes[14:]) == dts - cut_duration

    def test_text_pes_header_edges(self):
        first, last = 100, 200
        superimpose = CAPTION + 1
        cut_duration = self.video[last] - self.video[first]
        # オプションのヘッダーを持たない短いPES (stream_id 0xBF) は、時刻を待たずにそのまま出力する
        body = b"\x81\xff\xf0short"
        short = b"\0\0\1\xbf" + len(body).to_bytes(2, "big") + body
        packets = make_packets(superimpose, short, 0)[0]
        # ヘッダーの途中でCCが飛んだPESは捨て、次のPESから元に戻る
        gap, counter = make_pes(CAPTION, 0xbd, self.video[230], b"lost" * 60, 0, first_payload=11, dts=self.video[229])
        after, _ = make_pes(CAPTION, 0xbd, self.video[232], b"after gap", counter)
        packets += [gap[0]] + gap[2:] + after
        source = self.with_inserted(self.video[228], packets)
        result = self.execute(source, ((first, last),))
        assert result.returncode == 0, result.stdout[-400:].decode(errors="replace")
        output = split(self.output.read_bytes())
        assert pes_data_list(output, superimpose) == [short], "短いPESが欠けています"
        assert pes_list(output, CAPTION) == [(self.video[232] - cut_duration, b"after gap")], pes_list(output, CAPTION)
        assert b"Dropped a PES" in result.stdout, "捨てたPESの警告がありません"

    def test_mpeg_audio_head(self):
        """MPEG-1/2音声は、出力の開始後に始まるPESを、時刻が先頭トリムより前でも残す。"""
        head = 80
        source, tables = [], 0
        for packet in self.source:
            if pid(packet) == PMT:
                packet = pmt_packet(tables, 0, VIDEO, [(2, VIDEO, b""), (4, AUDIO, b"")])
                tables += 1
            source.append(packet)
        result = self.execute(source, head=head)
        assert result.returncode == 0, result.stdout[-400:].decode(errors="replace")
        audio = [pts for pts, _ in pes_list(split(self.output.read_bytes()), AUDIO)]
        assert audio and audio[0] < self.video[head], ("先頭の音声が欠けています", audio[:1], self.video[head])
        assert difference(self.video[head], audio[0]) < 90000, "開始前の音声が残っています"

    def test_text_before_head(self):
        head = 80
        for prefix in (184, 11):
            source = self.with_text_pes(self.video[head] + 45000, self.video[head] - 3000, b"before trim", first_payload=prefix)
            output, _ = self.check(("text with PTS before head", prefix), source, (), head=head)
            assert not pes_list(output, CAPTION) and not pes_list(output, CAPTION + 1)

    def test_text_delayed_past_audio_drain(self):
        tail = 200
        boundary = self.video[tail]
        for audio in (True, False):
            source = self.with_text_pes(boundary + 90000, boundary - 900, b"late text", audio=audio)
            result = self.execute(source, tail=tail)
            assert result.returncode == 0, result.stdout[-400:].decode(errors="replace")
            output = split(self.output.read_bytes())
            assert len(pes_list(output, VIDEO)) == tail
            for number in (CAPTION, CAPTION + 1):
                assert pes_list(output, number) == [(boundary - 900, b"late text")]

    def test_tail_with_restarted_clock(self):
        """末尾トリムの後ろで別の録画が続いても(PCRとPTSが巻き戻っても)、後ろの字幕を出力しない。"""
        captions = self.with_captions()
        tail = 200
        output, _ = self.check("restarted clock", captions + captions, (), None, tail)
        expected = [pes for pes in pes_list(captions, CAPTION) if pes[0] < self.video[tail]]
        assert pes_list(output, CAPTION) == expected, ("末尾の字幕", len(pes_list(output, CAPTION)), len(expected))

    def test_tail_stops_without_eof(self):
        """字幕があっても、末尾トリムの後は入力の終端を待たずに終える。"""
        tail = 30
        # 事前解析が入力の終端を待たずに済むよう、時刻をずらしてつなげた長い入力にする
        captions = self.with_captions()
        clocks = [read_pcr(packet) for packet in captions if read_pcr(packet) is not None]
        span = clocks[-1] - clocks[0] + 3003
        source = [packet for index in range(4) for packet in shift(captions, index * span)]
        assert self.execute(source, tail=tail).returncode == 0
        expected = self.output.read_bytes()
        replacement = self.root / f"replacement_head_None_tail_{tail}.mp4"
        command = [str(a) for a in (self.exe, "-i", "-", "-r", replacement, "-o", self.output, "--cut-list", self.root / "cut.txt")]
        self.output.unlink()
        process = subprocess.Popen(command, stdin=subprocess.PIPE, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        try:
            try:
                process.stdin.write(b"".join(source))
                process.stdin.flush()
            except BrokenPipeError:
                pass  # 末尾トリムの後で読み込みを終えた
            assert process.wait(60) == 0, "終了コード"
        except subprocess.TimeoutExpired:
            process.kill()
            raise AssertionError("入力が閉じられるまで終了しません") from None
        finally:
            process.stdin.close()
            process.wait()
        assert self.output.read_bytes() == expected, "ファイル入力と出力が異なります"

    def test_captions_before_tail(self):
        source = self.with_captions()
        for tail in (200, 250, 300):
            output, _ = self.check(tail, source, (), None, tail)
            expected = [pes for pes in pes_list(source, CAPTION) if pes[0] < self.video[tail]]
            assert pes_list(output, CAPTION) == expected, (tail, "末尾の字幕")

    def test_empty_output(self):
        self.input.write_bytes(b"".join(self.source))
        first, last = self.video[0], self.video[-1]
        for lines in ([f"cut -1 {first + 600000}", f"cut {first + 300000} -1"], [f"cut {first} -1"], [f"cut -1 {last + 900000}"]):
            result = self.start(self.root / "source.ts", lines)
            assert 0 < result.returncode < 256 and b"trim" in result.stdout, (lines, result.returncode)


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
