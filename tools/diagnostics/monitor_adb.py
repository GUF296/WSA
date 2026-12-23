"""Monitor the local Piano Android guest and open its Settings app after boot."""
from argparse import ArgumentParser
from datetime import datetime
from pathlib import Path
import subprocess
import time


def monitor(adb, server, port, output, duration, stop_file):
    target = f"127.0.0.1:{port}"
    deadline = time.monotonic() + duration

    def invoke(*args, timeout=8):
        try:
            process = subprocess.run([adb, "-P", str(server), *args], stdout=subprocess.PIPE,
                                     stderr=subprocess.STDOUT, encoding="utf-8", errors="replace",
                                     timeout=timeout)
            return process.returncode, process.stdout.strip()
        except subprocess.TimeoutExpired:
            return 1, "ADB command timed out"

    def guest(*args, timeout=8):
        return invoke("-s", target, *args, timeout=timeout)

    def record(label, value):
        print(datetime.now().isoformat(timespec="seconds"), label, value, file=output, flush=True)

    code, result = invoke("start-server")
    if code:
        record("ADB server", result)
        return False
    state = None
    disk_checked = False
    try:
        while time.monotonic() < deadline and not (stop_file and stop_file.exists()):
            _, current = guest("get-state")
            if current != state:
                record("ADB state", current)
                state = current
            if state != "device":
                if "offline" in current:
                    invoke("disconnect", target)
                invoke("connect", target)
                time.sleep(3)
                continue
            if not disk_checked:
                code, disk = guest("shell", "df", "-h", "/data", "/system")
                if not code:
                    record("Guest disk", disk)
                    disk_checked = True
            _, boot = guest("shell", "getprop", "sys.boot_completed")
            record("sys.boot_completed", boot or "(empty)")
            if boot == "1":
                _, package = guest("shell", "cmd", "package", "path", "com.android.settings")
                record("Settings APK", package)
                code, result = guest("shell", "am", "start", "-W", "-a", "android.settings.SETTINGS",
                                     timeout=30)
                record("Settings launch", result)
                return code == 0 and "Status: ok" in result and "com.android.settings" in result
            time.sleep(3)
        record("Boot verification", "Stopped before Android finished starting")
        return False
    finally:
        if state == "device":
            _, result = guest("shell", "logcat", "-b", "crash", "-d", "-t", "30")
            record("Guest crash log", result)


if __name__ == "__main__":
    parser = ArgumentParser(description=__doc__)
    parser.add_argument("--adb", default="adb")
    parser.add_argument("--server", type=int, default=15037)
    parser.add_argument("--port", type=int, default=15555)
    parser.add_argument("--duration", type=int, default=300)
    parser.add_argument("--stop-file", type=Path)
    parser.add_argument("--out", type=Path, required=True)
    args = parser.parse_args()
    with args.out.open("x", encoding="utf-8") as output:
        success = monitor(args.adb, args.server, args.port, output, args.duration, args.stop_file)
    raise SystemExit(0 if success else 1)
