"""Exercise native fault handlers in disposable child processes."""

import argparse
import json
import os
import re
import sys
from pathlib import Path
import signal
import subprocess
import tempfile


def check_crashes(binary):
    with tempfile.TemporaryDirectory(prefix="kforge-crash-") as temp:
        for mode in ("terminate", "terminate-fallback", "abort", "segfault"):
            path = Path(temp) / (mode + ".log")
            env = os.environ.copy()
            event = mode
            if mode == "terminate-fallback":
                event = "terminate"
                env["KFORGE_TEST_MINIMAL_REPORT"] = "1"
            child = subprocess.run([binary, "--crash-mode=" + event, path],
                                   capture_output=True, timeout=15, env=env)
            lines = path.read_text(encoding="utf-8", errors="replace").splitlines()
            if not child.returncode or not lines or lines[0].encode() not in child.stderr:
                raise RuntimeError(f"{mode}: missing crash header or unexpected exit")
            header = lines[0]
            fields = {"terminate": ("event=terminate",), "abort": ("signal=SIGABRT",),
                      "segfault": ("ExceptionCode=0xc0000005", " Rip=0x") if os.name == "nt"
                      else (" si_addr=0x", " pc=0x")}[event]
            if not all(part in header for part in ("version=", " pid=", " tid=", *fields)):
                raise RuntimeError(f"{mode}: incomplete header: {header}")
            if mode == "terminate" and (sum("event=" in line for line in lines) != 1 or "boom" not in lines):
                raise RuntimeError("Incomplete or duplicate terminate report")
            if mode == "terminate-fallback" and len(lines) != 1:
                raise RuntimeError("Expected only the minimal terminate header")
            if os.name != "nt":
                if mode == "segfault":
                    # Darwin reports protection faults on anonymous mappings as
                    # SIGBUS, while Linux uses SIGSEGV. Both are handled by the
                    # crash handler.
                    accepted = ((signal.SIGSEGV, signal.SIGBUS) if sys.platform == "darwin"
                                else (signal.SIGSEGV,))
                else:
                    accepted = (signal.SIGABRT,)
                if child.returncode not in {-sig for sig in accepted}:
                    raise RuntimeError(f"{mode}: unexpected signal {child.returncode}")
                if mode == "segfault":
                    pc, base = [int(re.search(field + r"=(0x[0-9a-f]+)", header)[1], 16)
                                for field in ("pc", "image_base")]
                    if sys.platform == "darwin":
                        command = ["xcrun", "atos", "-o", binary, "-l", hex(base), hex(pc)]
                    else:
                        notes = subprocess.check_output(["readelf", "-n", binary], text=True,
                                                        env=dict(os.environ, LC_ALL="C"))
                        build_id = re.search(r"Build ID: ([0-9a-f]+)", notes)
                        if not build_id or "build_id=" + build_id[1] not in header:
                            raise RuntimeError("Crash record does not identify the tested ELF binary")
                        elf = subprocess.check_output(["readelf", "-h", binary], text=True,
                                                      env=dict(os.environ, LC_ALL="C"))
                        address = pc - base if re.search(r"Type:\s+DYN", elf) else pc
                        command = ["addr2line", "-fe", binary, hex(address)]
                    location = subprocess.check_output(command, text=True)
                    if "fault_helper" not in location:
                        raise RuntimeError("Offline PC resolution failed: " + location)
            print(f"{mode}: verified")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--binary", type=Path, required=True)
    parser.add_argument("--cli-fixture", type=Path)
    args = parser.parse_args()
    check_crashes(args.binary.resolve(strict=True))
    if args.cli_fixture:
        for command, status in (("--version", 0), ("unknown-command", 2), ("status", 5)):
            result = subprocess.run([args.cli_fixture.resolve(strict=True), command],
                                    capture_output=True, timeout=15)
            if result.returncode != status:
                raise RuntimeError(f"{command}: unexpected exit {result.returncode}")
            if status == 5:
                body = json.loads(result.stdout)
                if body["error"]["code"] != "internal_error" or b"execute" not in result.stderr:
                    raise RuntimeError("CLI internal error missing JSON error or throw-site trace")
            elif result.stderr or (status == 2 and json.loads(result.stdout)["ok"]):
                raise RuntimeError(f"{command}: unexpected CLI output")
        print("CLI success, expected error and internal exception verified")
