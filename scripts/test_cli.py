#!/usr/bin/env python3
"""コマンドラインの引数の確認と、出力やログの書き込み先の扱いを確認する。"""

import argparse
import os
import subprocess
import sys
from pathlib import Path

from test_replace_output import run

TIMEOUT = 120
SERVICES = 11


class Tester:
    def __init__(self, args):
        self.exe, self.root = args.tsreplace.resolve(), args.work_dir.resolve()
        self.root.mkdir(parents=True, exist_ok=True)
        ffmpeg = [args.ffmpeg, "-v", "error", "-nostdin", "-y"]
        self.input, self.multi = self.root / "source.ts", self.root / "services.ts"
        self.replacement, self.output = self.root / "replacement.mp4", self.root / "output.ts"
        run(ffmpeg + ["-f", "lavfi", "-i", "testsrc2=size=320x240:rate=30000/1001", "-f", "lavfi", "-i", "sine=sample_rate=48000",
                      "-t", "3", "-c:v", "mpeg2video", "-g", "15", "-c:a", "aac", "-mpegts_service_id", "101", self.input])
        run(ffmpeg + ["-i", self.input, "-an", "-c:v", "libx264", "-preset", "veryfast", self.replacement])
        programs = [a for i in range(SERVICES) for a in ("-program", f"program_num={101 + i}:st={i * 2}:st={i * 2 + 1}")]
        run(ffmpeg + ["-i", self.input, *["-map", "0"] * SERVICES, "-c", "copy", *programs, self.multi])
        self.cut = self.root / "cut.txt"
        self.cut.write_text("# tsreplace-cut-v2\ntimebase=90000\ncut 200000 290000\n")
        self.inputs = [self.input, self.replacement, self.cut]
        self.contents = [p.read_bytes() for p in self.inputs]

    def execute(self, *options, source=None, output=None, replace=None):
        command = [self.exe, "-i", source or self.input, "-o", output or self.output,
                   *(["-r", self.replacement] if replace is None else []), *options, *(replace or [])]
        result = subprocess.run([str(a) for a in command], stdin=subprocess.DEVNULL,
                                stdout=subprocess.PIPE, stderr=subprocess.PIPE, timeout=TIMEOUT)
        assert 0 <= result.returncode < 256, (options, "異常終了しました", result.returncode)
        assert [p.read_bytes() for p in self.inputs] == self.contents, (options, "読み込むファイルが変更されました")
        return result.returncode, result.stderr.decode(errors="replace").replace("\r\n", "\n")

    def check_rejected(self, *options, message, **kwargs):
        self.output.unlink(missing_ok=True)
        code, text = self.execute(*options, **kwargs)
        assert code != 0 and not self.output.exists(), (options, "エラーになりません")
        assert message in text and text.endswith("\n"), (options, text)

    def test_numbers(self):
        for value in ("1.5s", "1e5", "90000x", "-1", "", "4294967296", "9223372036854775808"):
            self.check_rejected("--replace-delay", value, message="--replace-delay")
        for value in ("200x", "1.5", "", "2147483648"):
            self.check_rejected("--end-at-replace-eof", value, message="--end-at-replace-eof")
        for options in (["--replace-delay", "9000"], ["--end-at-replace-eof"], ["--end-at-replace-eof", "200"], ["--end-at-replace-eof", "--add-aud"]):
            assert self.execute(*options)[0] == 0, options

    def test_service(self):
        for value in ("-1", "-12", "-2147483648", "102abc", "65536", "65638", "0x", "0x10000", "0x66th", "0th", "-1st", "2x", "", "99999999999"):
            self.check_rejected("--service", value, message="--service", source=self.multi)
        for value, service in (("102", 102), ("0x66", 102), ("0X66", 102), ("0", 101), ("1st", 101), ("2nd", 102), ("3RD", 103),
                               ("9th", 109), ("10th", 110), ("11th", 111)):
            code, text = self.execute("-s", value, source=self.multi)
            assert code == 0 and f"Target service ID {service}," in text and "not found" not in text, (value, text)
        for value in ("12th", "999", "10"):
            code, text = self.execute("-s", value, source=self.multi)
            assert code == 0 and "not found, service ID 101 will be used" in text, (value, text)

    def test_missing_value(self):
        for name in ("cut-list", "log", "log-level", "replace-format", "start-point", "replace-delay", "service",
                     "startup-preroll", "encoder", "input", "output", "replace"):
            self.check_rejected("--" + name, message=f"Missing value for --{name}")
        self.check_rejected("-e", message="Missing value for --encoder")

    def test_log_level(self):
        for value in ("bogus", "core=bogus", "bogus=debug", "error,bogus"):
            self.check_rejected("--log-level", value, message="--log-level")
        assert self.execute("--log-level", "error") == (0, "")
        assert self.execute("--log-level", "debug", "--log-level", "error") == (0, "")
        code, text = self.execute("--log-level", "debug")
        assert code == 0 and "Open input file" in text

    def test_messages(self):
        for option in ("--bogus", "bogus", "-Z", "-"):
            self.check_rejected(option, message="Unknown option")
        self.check_rejected("--start-point", "bogus", message="--start-point")
        code, text = self.execute("--debug-cmd-parser")
        assert code == 0 and "arg[  1]: -i" in text, text
        assert "\x1b" not in text, "端末以外への出力に制御文字が含まれています"

    def test_existing_output(self):
        """処理を始められない場合は、既存の出力ファイルを変更しない。"""
        old = b"old data" * 200000  # 新しい出力より大きくする
        missing = self.root / "missing"
        broken = self.root / "broken.mp4"
        broken.write_bytes(b"broken" * 1000)
        for name, replace in (("-rのファイルがない", ["-r", missing]), ("-rのファイルが壊れている", ["-r", broken]),
                              ("-rの形式が不明", ["-r", self.replacement, "--replace-format", "bogus"]),
                              ("エンコーダがない", ["-e", missing]), ("エンコーダが失敗", ["-e", sys.executable, "-c", "exit(3)"])):
            self.output.write_bytes(old)
            os.utime(self.output, (10 ** 9, 10 ** 9))
            code, text = self.execute("--copy-filets", replace=replace)
            assert code != 0, name
            assert self.output.read_bytes() == old and self.output.stat().st_mtime == 10 ** 9, (name, "既存の出力が変更されました")
        self.output.unlink()
        assert self.execute()[0] == 0
        expected = self.output.read_bytes()
        self.output.write_bytes(old)
        assert self.execute()[0] == 0
        assert self.output.read_bytes() == expected, "既存の出力の内容が残っています"

    def test_same_file(self):
        self.output.unlink(missing_ok=True)
        for log, name in ((self.input, "input"), (self.replacement, "replace"), (self.cut, "cut list"), (self.output, "output"),
                          (self.root / ".." / self.root.name / self.output.name, "output")):
            code, text = self.execute("--cut-list", self.cut, "--log", log)
            assert code != 0 and f"log and {name} file cannot be the same" in text, (name, text)
        code, text = self.execute("--cut-list", self.cut, output=self.cut)
        assert code != 0 and "output and cut list file cannot be the same" in text, text
        assert not self.output.exists()
        assert self.execute("--log", os.devnull, output=os.devnull)[0] == 0

    def test_log_file(self):
        for name in ("log.html", "log.htm", "log.txt"):
            log = self.root / name
            log.unlink(missing_ok=True)
            for count in (1, 2):
                assert self.execute("--log", log)[0] == 0, name
                text = log.read_text(encoding="utf-8")
                assert text.count("Target service ID 101") == count, (name, text)
                if name != "log.txt":
                    assert text.startswith("<!DOCTYPE html>") and text.count("<body>") == 1, (name, text[:200])
                    assert text.count("</html>") == 1 and text.endswith("</html>\n"), (name, text[-200:])

    def test_same_file_case_windows(self):
        if os.name != "nt":
            return
        for output, log in ((self.root / "case-output.ts", self.root / "CASE-OUTPUT.TS"),
                            (self.root / "case-dir" / "output.ts", self.root / "CASE-DIR" / "OUTPUT.TS")):
            assert not output.exists() and not log.exists(), "テスト先は未作成である必要があります"
            code, text = self.execute("--log", log, output=output)
            assert code != 0 and "log and output file cannot be the same" in text, text
            assert not output.exists() and not log.exists(), "重複した書き込み先が作成されました"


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
        except (AssertionError, RuntimeError, subprocess.TimeoutExpired) as error:
            failed += 1
            print(f"FAIL {name}: {str(error)[-600:]}", flush=True)
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
