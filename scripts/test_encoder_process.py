#!/usr/bin/env python3
"""模擬エンコーダーを使い、エンコーダーの起動・引数・途中終了と、入力の読み込みエラーの扱いを確認する。"""

import argparse
import json
import os
import subprocess
import sys
import threading
from pathlib import Path

from test_replace_output import AUDIO, Output, pid, run

TIMEOUT = 60
STALL_MESSAGE = "Encoder made no progress for 5 seconds"


def process_gone(target, timeout=3.0):
    """Linuxで、プロセスが終了済み(ゾンビを含む)になるまで待つ。SIGKILLの配送は非同期のため、すぐには消えない。"""
    import time
    status = Path(f"/proc/{target}/stat")
    deadline = time.monotonic() + timeout
    while True:
        try:
            if status.read_text().rsplit(")", 1)[1].split()[0] == "Z":
                return True
        except (FileNotFoundError, ProcessLookupError):
            return True
        if time.monotonic() >= deadline:
            return False
        time.sleep(0.05)

# 用意した映像を出力する模擬エンコーダー。引数は、動作・出力する映像・記録先・確認用の引数。
FAKE_ENCODER = r'''
import json, os, shutil, subprocess, sys, threading, time
mode, video, report, *rest = sys.argv[1:]
result = {"args": rest, "pid": os.getpid()}
if mode in ("blocked", "orphan"):
    child = subprocess.Popen([sys.executable, "-c", "import time; time.sleep(300)"],
                             stdin=sys.stdin, stdout=sys.stdout, stderr=sys.stderr)
    result["child"] = child.pid
if sys.platform == "linux":
    parent = os.getppid()
    states = []
    for name in filter(str.isdigit, os.listdir("/proc")):
        try:
            state, ppid = open(f"/proc/{name}/stat").read().rsplit(")", 1)[1].split()[:2]
        except OSError:
            continue
        if int(ppid) == parent:
            states.append(state)
    result["zombies"] = states.count("Z")
    result["pipes"] = sum(os.path.realpath(f"/proc/{parent}/fd/{fd}").split("/")[-1].startswith("pipe:") for fd in os.listdir(f"/proc/{parent}/fd"))
with open(report, "w") as f:
    json.dump(result, f)

def drain():
    while sys.stdin.buffer.read(1 << 20):
        pass
reader = threading.Thread(target=drain)
if mode in ("normal", "delayed", "flushing"):
    reader.start()
with open(video, "rb") as f:
    shutil.copyfileobj(f, sys.stdout.buffer)
sys.stdout.buffer.flush()
if mode in ("normal", "delayed", "flushing"):
    reader.join()
if mode == "delayed":
    time.sleep(0.2)
if mode == "flushing":
    # 入力終了後も、停止判定の5秒を超えて少しずつ出力を続ける(先読みの多いエンコーダーの残りフレームの出力)
    for _ in range(16):
        sys.stdout.buffer.write(b"\x47\x1f\xff\x10" + b"\xff" * 184)
        sys.stdout.buffer.flush()
        time.sleep(0.5)
if mode == "blocked":
    child.wait()
os._exit(3 if mode == "crash" else 0)
'''


class Tester:
    def __init__(self, args):
        self.exe, self.root, self.ffmpeg = args.tsreplace.resolve(), args.work_dir.resolve(), args.ffmpeg
        self.root.mkdir(parents=True, exist_ok=True)
        command = [self.ffmpeg, "-v", "error", "-nostdin", "-y"]
        self.input, self.output, self.report = (self.root / n for n in ("source.ts", "output.ts", "report.json"))
        # 途中でエンコーダーの入出力のパイプやキューが一杯になるよう、どちらもビットレートを高くする
        run(command + ["-f", "lavfi", "-i", "testsrc2=size=640x360:rate=30000/1001", "-f", "lavfi", "-i", "sine=sample_rate=48000",
                       "-t", "20", "-c:v", "mpeg2video", "-b:v", "20M", "-minrate", "20M", "-maxrate", "20M", "-bufsize", "8M",
                       "-g", "15", "-c:a", "aac", "-mpegts_service_id", "101", self.input])
        encode = command + ["-i", self.input, "-an", "-c:v", "libx264", "-preset", "ultrafast", "-b:v", "20M", "-minrate", "20M",
                            "-maxrate", "20M", "-bufsize", "20M", "-x264-params", "nal-hrd=cbr"]
        self.video, self.short = self.root / "video.ts", self.root / "short.ts"
        run(encode + [self.video])
        run(encode + ["-t", "1", self.short])
        self.encoder = self.root / "encoder.py"
        self.encoder.write_text(FAKE_ENCODER, encoding="utf-8")
        self.audio = self.audio_payloads(self.input)

    @staticmethod
    def audio_payloads(path):
        return [p[4:] for p in Output(path.read_bytes()).packets if pid(p) == AUDIO and p[3] & 0x10]

    def encode(self, mode, video, *options, args=(), option="--encoder", encoder=None, output=None, wait_timeout=TIMEOUT, **kwargs):
        self.output.unlink(missing_ok=True)
        self.report.unlink(missing_ok=True)
        command = [self.exe, "-i", self.input, "-o", output or self.output, *options, option,
                   *(encoder or [sys.executable, self.encoder]), mode, video, self.report, *args]
        with open(self.root / "log.txt", "wb") as log:
            process = subprocess.Popen([str(a) for a in command], stdin=subprocess.DEVNULL, stderr=log, **{"stdout": subprocess.DEVNULL, **kwargs})
        if output == "-":
            process.stdout.read(100000)
            process.stdout.close()
        return self.wait(process, wait_timeout)

    def wait(self, process, timeout=TIMEOUT):
        try:
            return process.wait(timeout)
        except subprocess.TimeoutExpired:
            if sys.platform == "win32":
                subprocess.run(["taskkill", "/F", "/T", "/PID", str(process.pid)], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
            process.kill()
            process.wait()
            raise AssertionError("終了しません") from None

    def test_normal(self):
        assert self.encode("normal", self.video) == 0
        assert self.audio_payloads(self.output) == self.audio
        assert len(Output(self.output.read_bytes()).video()) >= 590

    def test_early_end(self):
        """エンコーダーが入力を読まずに終了しても、音声は最後まで出力する。"""
        for mode in ("early", "crash"):
            for _ in range(3):
                code = self.encode(mode, self.short)
                assert (code == 0) == (mode == "early"), (mode, code)
                assert self.audio_payloads(self.output) == self.audio, (mode, "音声が欠けています")

    def test_stop_early(self):
        """エンコーダーの出力が残っていても、途中で終了できる。"""
        first = Output(self.input.read_bytes()).video()[0][0]
        cut = self.root / "tail.txt"
        cut.write_text(f"# tsreplace-cut-v2\ntimebase=90000\ncut {first + 3 * 90000} -1\n")
        for _ in range(3):
            assert self.encode("normal", self.video, "--cut-list", cut) == 0
            assert 80 < len(Output(self.output.read_bytes()).video()) < 100
            assert self.encode("normal", self.video, output="-", stdout=subprocess.PIPE), "書き込みエラーが無視されています"

    def test_missing_encoder(self):
        assert self.encode("normal", self.video, encoder=[self.root / "missing"]) not in (0, -13)

    def test_blocked_encoder_stop(self):
        """入力を読まないエンコーダーと、そのパイプを保持する子孫も期限内に回収する。"""
        for mode in ("blocked", "orphan"):
            self.check_blocked_encoder_stop(mode)

    def check_blocked_encoder_stop(self, mode):
        first = Output(self.input.read_bytes()).video()[0][0]
        cut = self.root / "blocked-tail.txt"
        cut.write_text(f"# tsreplace-cut-v2\ntimebase=90000\ncut {first + 3 * 90000} -1\n")
        if mode == "blocked":
            assert self.encode("delayed", self.video, "--cut-list", cut) == 0
        try:
            assert self.encode(mode, self.video, "--cut-list", cut, wait_timeout=15) != 0
            assert STALL_MESSAGE in (self.root / "log.txt").read_text(errors="replace")
            child = json.loads(self.report.read_text())["child"]
            if os.name == "nt":
                import ctypes
                from ctypes import wintypes
                kernel = ctypes.WinDLL("kernel32", use_last_error=True)
                kernel.OpenProcess.argtypes = [wintypes.DWORD, wintypes.BOOL, wintypes.DWORD]
                kernel.OpenProcess.restype = wintypes.HANDLE
                kernel.WaitForSingleObject.argtypes = [wintypes.HANDLE, wintypes.DWORD]
                kernel.CloseHandle.argtypes = [wintypes.HANDLE]
                handle = kernel.OpenProcess(0x100000, False, child)
                if handle:
                    try:
                        assert kernel.WaitForSingleObject(handle, 1000) == 0, "子孫プロセスが残っています"
                    finally:
                        kernel.CloseHandle(handle)
            else:
                assert process_gone(child), "子孫プロセスが残っています"
        finally:
            self.kill_encoder_group()

    def kill_encoder_group(self):
        if os.name != "nt" and self.report.exists():
            import signal
            try:
                os.killpg(json.loads(self.report.read_text())["pid"], signal.SIGKILL)
            except ProcessLookupError:
                pass

    def test_flushing_encoder_stop(self):
        """入力終了後も出力を続けているエンコーダーは、5秒を超えても強制終了しない。"""
        first = Output(self.input.read_bytes()).video()[0][0]
        cut = self.root / "flushing-tail.txt"
        cut.write_text(f"# tsreplace-cut-v2\ntimebase=90000\ncut {first + 3 * 90000} -1\n")
        assert self.encode("flushing", self.video, "--cut-list", cut, wait_timeout=30) == 0
        assert STALL_MESSAGE not in (self.root / "log.txt").read_text(errors="replace")

    def test_interrupt_forwarding(self):
        """別のプロセスグループで動作するエンコーダーにも、tsreplaceへの割り込みを転送する。"""
        if os.name == "nt":
            return
        import signal
        import time
        self.report.unlink(missing_ok=True)
        command = [self.exe, "-i", self.input, "-o", self.output, "--encoder",
                   sys.executable, self.encoder, "blocked", self.video, self.report]
        with open(self.root / "log.txt", "wb") as log:
            process = subprocess.Popen([str(a) for a in command], stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL, stderr=log)
        try:
            deadline = time.monotonic() + 10
            while not self.report.exists() or not self.report.read_text():
                assert time.monotonic() < deadline and process.poll() is None, "エンコーダーが起動しません"
                time.sleep(0.05)
            time.sleep(0.2)  # 書き込み途中のreportを読まないよう待つ
            report = json.loads(self.report.read_text())
            # 端末のCtrl+Cと異なり、tsreplaceだけに送る。エンコーダーへは転送でのみ届く。
            process.send_signal(signal.SIGINT)
            assert self.wait(process, 10) == -signal.SIGINT
            assert process_gone(report["pid"]) and process_gone(report["child"]), "エンコーダーが残っています"
        finally:
            if process.poll() is None:
                process.kill()
                process.wait()
            self.kill_encoder_group()

    def test_live_input_stop(self):
        """入力パイプが開いたままでも、置換映像のEOFで終了できる。"""
        self.output.unlink(missing_ok=True)
        with open(self.root / "live-input.log", "wb") as log:
            process = subprocess.Popen([str(a) for a in (self.exe, "-i", "-", "-r", self.short,
                                       "-o", self.output, "--end-at-replace-eof")],
                                       stdin=subprocess.PIPE, stdout=subprocess.DEVNULL, stderr=log, bufsize=0)
        def feed():
            try:
                data = memoryview(self.input.read_bytes()[:5 * 1024 * 1024])
                while data:
                    data = data[process.stdin.write(data):]
            except (BrokenPipeError, OSError):
                pass
            # EOFは送らない。受信終了後も接続が残っている入力を再現する。
        thread = threading.Thread(target=feed, daemon=True)
        thread.start()
        try:
            assert self.wait(process, 10) == 0
            assert 20 < len(Output(self.output.read_bytes()).video()) < 40
        finally:
            if process.poll() is None:
                process.kill()
                process.wait()
            thread.join(2)
            process.stdin.close()

    def test_arguments(self):
        args = ["", "a b", 'say "hi"', "C:\\dir\\", "C:\\my dir\\", '\\"', '\\\\"x\\\\', "a\\b", "%PATH%", "映像", "-v", "--version", "-h"]
        for option in ("--encoder", "-e"):
            assert self.encode("normal", self.video, args=args, option=option) == 0
            assert self.report.exists(), f"{option}でエンコーダーが起動していません"
            assert json.loads(self.report.read_text())["args"] == args, option

    def test_noisy_version(self):
        """種類の確認に大量のメッセージを出力するエンコーダーでも止まらず、確認用のプロセスとパイプを残さない。"""
        if sys.platform != "linux":
            return
        wrapper = self.root / "noisy.sh"
        wrapper.write_text(f'#!/bin/sh\nif [ "$1" = --version ]; then yes | head -c 200000 >&2; exit 0; fi\nexec "{sys.executable}" "{self.encoder}" "$@"\n')
        wrapper.chmod(0o755)
        assert self.encode("normal", self.video, encoder=[wrapper]) == 0
        report = json.loads(self.report.read_text())
        assert report["zombies"] == 0 and report["pipes"] == 3, report

    def test_read_error(self):
        """入力の途中で読み込みエラーが発生したら、そこまでを出力してエラーにする。"""
        if sys.platform != "linux":
            return
        import tty
        source = self.input.read_bytes()[:188 * 40000]
        master, slave = os.openpty()  # 書き込み側を閉じると、読み込み側はEIOになる
        tty.setraw(slave)

        def feed():
            with os.fdopen(slave, "wb") as f:
                f.write(source)
        thread = threading.Thread(target=feed)
        self.output.unlink(missing_ok=True)
        with open(self.root / "log.txt", "wb") as log:
            process = subprocess.Popen([str(a) for a in (self.exe, "-i", "-", "-r", self.video, "-o", self.output)],
                                       stdin=master, stdout=subprocess.DEVNULL, stderr=log)
        os.close(master)
        thread.start()
        code = self.wait(process)
        thread.join()
        assert code > 0, "読み込みエラーが無視されています"
        audio = self.audio_payloads(self.output)
        assert len(audio) > 100 and audio == self.audio[:len(audio)]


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
