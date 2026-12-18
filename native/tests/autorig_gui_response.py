"""Measure a running Windows AutoRig without modifying its model.

Start this probe as soon as ExecuteAutoRig returns a run ID. Use the PID of
the GUI served by the same njc port. The probe checks both window messages
and actual workflow completion, including worker cleanup and readback.
"""

import argparse
import ctypes
from ctypes import wintypes
import json
from pathlib import Path
import subprocess
import threading
import time


def window_for(user32, pid):
    handles = []
    callback = ctypes.WINFUNCTYPE(wintypes.BOOL, wintypes.HWND, wintypes.LPARAM)
    user32.GetWindowThreadProcessId.argtypes = [wintypes.HWND, ctypes.POINTER(wintypes.DWORD)]
    user32.GetWindowTextW.argtypes = [wintypes.HWND, wintypes.LPWSTR, ctypes.c_int]

    @callback
    def visit(hwnd, _):
        owner = wintypes.DWORD()
        user32.GetWindowThreadProcessId(hwnd, ctypes.byref(owner))
        if owner.value == pid:
            text = ctypes.create_unicode_buffer(512)
            user32.GetWindowTextW(hwnd, text, len(text))
            if text.value.lower().startswith("nijigenerate -"):
                handles.append(hwnd)
        return True

    user32.EnumWindows(visit, 0)
    if len(handles) != 1:
        raise RuntimeError(f"Expected one nijigenerate editor window, found {len(handles)}")
    return handles[0]


def status(args):
    command = [str(args.njc), "--port", str(args.port), "tools", "call", "ToolCommand_GetAutoRigStatus",
               "--json", json.dumps({"runId": args.run_id})]
    reply = json.loads(subprocess.check_output(command, timeout=30))
    message = json.loads(reply["result"]["content"][0]["text"])
    if message.get("succeeded") is False:
        raise RuntimeError(message.get("message"))
    data = message.get("result", message)
    return json.loads(data) if isinstance(data, str) else data


def run(args):
    user32 = ctypes.WinDLL("user32")
    window = window_for(user32, args.pid)
    send = user32.SendMessageTimeoutW
    send.argtypes = [wintypes.HWND, wintypes.UINT, wintypes.WPARAM, wintypes.LPARAM, wintypes.UINT,
                     wintypes.UINT, ctypes.POINTER(ctypes.c_size_t)]
    send.restype = ctypes.c_ssize_t
    done = threading.Event()
    samples = []

    def measure():
        while not done.is_set():
            result = ctypes.c_size_t()
            start = time.perf_counter()
            ok = send(window, 0, 0, 0, 1, 10000, ctypes.byref(result))
            samples.append(((time.perf_counter() - start) * 1000, bool(ok)))
            done.wait(0.055)

    probe = threading.Thread(target=measure)
    probe.start()
    active = False
    deadline = time.monotonic() + args.timeout
    try:
        while time.monotonic() < deadline:
            data = status(args)
            editor = data["editor"]
            if editor["worker_active"]:
                active = True
            elif not editor["commands_blocked"] and data["state"] != "Running":
                break
            time.sleep(1.3)
        else:
            raise TimeoutError("AutoRig did not finish")
    finally:
        done.set()
        probe.join()
    delays = sorted(sample[0] for sample in samples)
    if not delays or not active:
        raise RuntimeError("No active AutoRig observed")
    report = {"state": data["state"], "samples": len(delays), "max_ms": round(delays[-1], 2),
              "p99_ms": round(delays[int(0.99 * len(delays))], 2),
              "timeouts": sum(not ok for _, ok in samples),
              "slow": sum(ms >= args.limit_ms for ms in delays)}
    print(json.dumps(report))
    verification = data.get("verification", {})
    if (data["state"] != "Succeeded" or not verification.get("passed")
            or not verification.get("readback_verified") or verification.get("numerical_findings_count") != 0):
        raise RuntimeError(data.get("message") or "AutoRig failed verification")
    if report["timeouts"] or report["slow"]:
        raise RuntimeError("GUI response limit exceeded")


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("--njc", type=Path, required=True)
    parser.add_argument("--pid", type=int, required=True)
    parser.add_argument("--run-id", required=True)
    parser.add_argument("--port", type=int, default=8088)
    parser.add_argument("--limit-ms", type=float, default=500)
    parser.add_argument("--timeout", type=float, default=1800)
    run(parser.parse_args())
