#!/usr/bin/env python3
"""M0 acceptance helper for the Android host.

Installs the debug APK, starts the on-device host entry, and mirrors the host
logs to a file so the acceptance record in docs/MOBILE_HOST_ACCEPTANCE.md can be
filled from evidence instead of memory.

Examples
--------
    python scripts/host_acceptance.py info
    python scripts/host_acceptance.py run --apk app/build/outputs/apk/debug/app-debug.apk \
        --id 123456789 --server desk.6glive.com --port 9099
    python scripts/host_acceptance.py logs --out host-acceptance.log
"""

import argparse
import os
import shutil
import subprocess
import sys
import time

PACKAGE = "com.sixglive.desk"
ACTIVITY = f"{PACKAGE}/cn.crossdesk.mobile.P0HostActivity"
LOG_TAGS = ("P0Host:I", "CrossDeskHostCapture:I", "CrossDeskHostEncoder:I",
            "CrossDeskHostInput:I", "AndroidRuntime:E")


def adb_path(explicit=None):
    if explicit:
        return explicit
    found = shutil.which("adb")
    if found:
        return found
    candidates = []
    sdk = os.environ.get("ANDROID_HOME") or os.environ.get("ANDROID_SDK_ROOT")
    if sdk:
        candidates.append(sdk)
    # local.properties next to this script's project (apps/android).
    project = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
    local = os.path.join(project, "local.properties")
    if os.path.exists(local):
        with open(local, encoding="utf-8") as handle:
            for line in handle:
                if line.startswith("sdk.dir="):
                    candidates.append(line.split("=", 1)[1].strip()
                                      .replace("\\\\", "\\"))
    candidates.append(os.path.join(os.environ.get("LOCALAPPDATA", ""), "Android", "Sdk"))
    for root in candidates:
        if not root:
            continue
        candidate = os.path.join(root, "platform-tools",
                                 "adb.exe" if os.name == "nt" else "adb")
        if os.path.exists(candidate):
            return candidate
    raise SystemExit("adb not found; pass --adb or set ANDROID_HOME")


def adb(adb_exe, *args, check=True, capture=True):
    command = [adb_exe, *args]
    try:
        result = subprocess.run(command, text=True, capture_output=capture)
    except FileNotFoundError:
        raise SystemExit(f"cannot execute {adb_exe}; pass --adb or set ANDROID_HOME")
    if check and result.returncode != 0:
        detail = (result.stderr or result.stdout or "").strip()
        raise SystemExit(f"command failed: {' '.join(command)}\n{detail}")
    return result


def device_serial(adb_exe):
    output = adb(adb_exe, "devices").stdout
    serials = [line.split("\t")[0].strip()
               for line in output.splitlines()[1:] if "\tdevice" in line]
    if not serials:
        raise SystemExit("no device attached; enable USB debugging and authorize this computer")
    if len(serials) > 1:
        print(f"multiple devices attached, using {serials[0]}: {serials}")
    return serials[0]


def print_info(adb_exe, serial):
    def prop(name):
        return adb(adb_exe, "-s", serial, "shell", "getprop", name).stdout.strip()

    size = adb(adb_exe, "-s", serial, "shell", "wm", "size").stdout.strip()
    density = adb(adb_exe, "-s", serial, "shell", "wm", "density").stdout.strip()
    abi = prop("ro.product.cpu.abi")
    print("device info")
    print(f"  model      : {prop('ro.product.model')} ({prop('ro.product.manufacturer')})")
    print(f"  android    : {prop('ro.build.version.release')} / api {prop('ro.build.version.sdk')}")
    print(f"  abi        : {abi}")
    print(f"  display    : {size.split()[-1] if size else '?'} {density}")
    if abi != "arm64-v8a":
        print("  warning    : APK ships arm64 only; this device reports a different ABI")


def install(adb_exe, serial, apk):
    if not os.path.exists(apk):
        raise SystemExit(f"APK not found: {apk}")
    print(f"installing {apk} ({os.path.getsize(apk) // 1024} KiB)")
    result = adb(adb_exe, "-s", serial, "install", "-r", apk, check=False)
    if result.returncode != 0 or "Success" not in result.stdout:
        raise SystemExit(f"install failed:\n{result.stdout}{result.stderr}")


def start(adb_exe, serial, device_id, server, port):
    command = ["-s", serial, "shell", "am", "start", "-n", ACTIVITY,
               "--es", "id", device_id, "--es", "server", server,
               "--ei", "port", str(port)]
    print(f"starting {ACTIVITY} id={device_id} server={server}:{port}")
    adb(adb_exe, *command)


def stream_logs(adb_exe, serial, out_path, seconds):
    tags = LOG_TAGS
    command = [adb_exe, "-s", serial, "logcat", "-v", "time", "-s", *tags]
    print(f"capturing logs to {out_path} (Ctrl+C to stop)")
    with open(out_path, "w", encoding="utf-8") as handle:
        process = subprocess.Popen(command, text=True, stdout=handle,
                                   stderr=subprocess.STDOUT)
        try:
            if seconds > 0:
                time.sleep(seconds)
            else:
                while process.poll() is None:
                    time.sleep(1)
        except KeyboardInterrupt:
            pass
        finally:
            process.terminate()
            try:
                process.wait(timeout=5)
            except subprocess.TimeoutExpired:
                process.kill()
    print(f"log saved: {out_path}")


def main():
    parser = argparse.ArgumentParser(description=__doc__,
                                     formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--adb", help="path to adb (defaults to ANDROID_HOME/platform-tools)")
    sub = parser.add_subparsers(dest="command", required=True)

    sub.add_parser("info", help="print device model, Android version and display")

    run = sub.add_parser("run", help="install, start the host entry and capture logs")
    run.add_argument("--apk", required=True)
    run.add_argument("--id", required=True, help="device ID this phone logs in with")
    run.add_argument("--server", default="desk.6glive.com")
    run.add_argument("--port", type=int, default=9099)
    run.add_argument("--out", default="host-acceptance.log")
    run.add_argument("--seconds", type=int, default=0,
                     help="stop after N seconds; 0 keeps following until Ctrl+C")

    logs = sub.add_parser("logs", help="only capture logs, for a phone already running")
    logs.add_argument("--out", default="host-acceptance.log")
    logs.add_argument("--seconds", type=int, default=0)

    args = parser.parse_args()
    adb_exe = adb_path(args.adb)
    serial = device_serial(adb_exe)

    if args.command == "info":
        print_info(adb_exe, serial)
        return
    if args.command == "run":
        print_info(adb_exe, serial)
        install(adb_exe, serial, args.apk)
        start(adb_exe, serial, args.id, args.server, args.port)
        stream_logs(adb_exe, serial, args.out, args.seconds)
        return
    if args.command == "logs":
        stream_logs(adb_exe, serial, args.out, args.seconds)


if __name__ == "__main__":
    sys.exit(main())
