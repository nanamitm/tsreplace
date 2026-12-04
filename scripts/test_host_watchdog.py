"""Linux Hostのwatchdogが、分離したエンコーダと子孫だけを回収することを確認する。"""
import argparse
import json
import os
from pathlib import Path
import shutil
import signal
import subprocess
import time

from test_recording_host import Api, configure, wait


def alive(pid):
    try:
        return Path(f"/proc/{pid}/stat").read_text().rsplit(")", 1)[1].split()[0] not in ("Z", "X")
    except FileNotFoundError:
        return False


def eventually(condition):
    end = time.monotonic() + 10
    while time.monotonic() < end:
        if condition():
            return True
        time.sleep(0.05)
    return False


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--plugin", required=True, type=Path)
    parser.add_argument("--host", required=True, type=Path)
    parser.add_argument("--ffmpeg", default="ffmpeg")
    parser.add_argument("--work-dir", required=True, type=Path)
    args = parser.parse_args()
    root = args.work_dir.resolve()
    root.mkdir(parents=True, exist_ok=True)
    for source, name in ((args.plugin, "Write_TSReplac.so"), (args.host, "TSReplacHost")):
        shutil.copy2(source, root / name)
    source = root / "source.ts"
    subprocess.run([args.ffmpeg, "-v", "error", "-nostdin", "-y", "-f", "lavfi", "-i",
                    "testsrc2=size=640x360:rate=30000/1001", "-t", "3", "-c:v", "mpeg2video",
                    "-b:v", "20M", "-minrate", "20M", "-maxrate", "20M", "-bufsize", "8M",
                    "-g", "15", "-mpegts_service_id", "101", str(source)], check=True)
    api = Api(root / "Write_TSReplac.so")
    for mode in ("version", "encoding"):
        report = root / f"{mode}.json"
        report.unlink(missing_ok=True)
        helper = root / f"{mode}.py"
        helper.write_text("#!/usr/bin/python3\nimport json,os,subprocess,sys,time\nfrom pathlib import Path\n"
                          f"if '--version' in sys.argv and {mode!r} == 'encoding':\n print('mock encoder'); sys.exit(0)\n"
                          "child=subprocess.Popen([sys.executable,'-c','import time; time.sleep(300)'])\n"
                          f"Path({str(report)!r}).write_text(json.dumps([os.getpid(),child.pid]))\n"
                          "time.sleep(300)\n")
        helper.chmod(0o755)
        configure(root, EncoderPath=str(helper), PassthroughNonMpeg2=0, StopTimeoutSec=1)
        controls = [api.create(), api.create()]
        target, other = root / f"{mode}.ts", root / f"{mode}-other.ts"
        hosts, children = [], []
        try:
            for control, output in zip(controls, (target, other)):
                assert api.StartSave(control, str(output), 1, 0)
                hosts.append(int(Path(str(output) + ".state.txt").read_text().splitlines()[1]))
            api.feed(controls[0], source.read_bytes())
            assert eventually(report.exists), "模擬エンコーダーが起動しません"
            children = json.loads(report.read_text())
            assert os.getpgid(children[0]) != os.getpgid(hosts[0]), "独立したエンコーダグループが必要です"
            assert api.StopSave(controls[0])
            assert eventually(lambda: not alive(hosts[0])), "Hostが終了しません"
            assert eventually(lambda: all(not alive(pid) for pid in children)), "エンコーダまたは子孫が残っています"
            assert alive(hosts[1]), "別の録画のHostまで終了しました"
            wait(root / "TSReplacHost", target, 1)
            assert api.StopSave(controls[1])
            wait(root / "TSReplacHost", other, 1)
            print(f"PASS {mode}: Host, encoder and descendant stopped; other recording unaffected", flush=True)
        finally:
            for control in controls:
                api.DeleteCtrl(control)
            for pid in children + hosts:
                if alive(pid):
                    try:
                        os.kill(pid, signal.SIGKILL)
                    except ProcessLookupError:
                        pass


if __name__ == "__main__":
    main()
