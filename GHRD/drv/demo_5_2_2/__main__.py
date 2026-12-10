"""Run the original section 5.2.2 checks on Linux, or send this archive over UART."""
import argparse
import base64
import hashlib
import os
from pathlib import Path
import re
import secrets
import subprocess
import sys
import tempfile
import zipfile

FILES = ("physical.py", "vectors2.py", "nist.py", "vectors.json")
TESTS = {
    "xts": ("FPGA / IEEE 1619 / four fragments", ["physical.py", "xts"]),
    "aead": ("FPGA / sector 5 / Questa tag", ["vectors2.py", "aead"]),
    "nist": ("HPS / NIST CAVS / gcm-aes-ce", ["nist.py"]),
}
KIT_PATH = "/root/demo_5_2_2.pyz"


def run_checks(folder, selection):
    for name in TESTS if selection == "all" else [selection]:
        label, argv = TESTS[name]
        print(f"\n[{name}] {label}", flush=True)
        # Original checks use assert. Ignore PYTHONOPTIMIZE in each child process.
        subprocess.run([sys.executable, "-E", "-u", *argv], cwd=folder,
                       check=True, timeout=30)
    print("\nPASS - all selected checks completed.", flush=True)


def run_on_linux(program, selection):
    if os.geteuid() != 0 and selection in ("all", "xts"):
        raise RuntimeError("Run as root to check the physical pages in /proc/self/pagemap.")
    if program.is_dir():
        run_checks(program, selection)
        return
    with tempfile.TemporaryDirectory(prefix="de25-vectors-") as folder:
        with zipfile.ZipFile(program) as archive:
            for name in FILES:
                (Path(folder) / name).write_bytes(archive.read(name))
        run_checks(folder, selection)


def run_over_uart(program, port_name, selection):
    import serial
    from uart_transport import command, read_until

    data = program.read_bytes()
    digest = hashlib.sha256(data).hexdigest()
    port = serial.Serial(port=None, baudrate=115200, timeout=0.1, write_timeout=5)
    port.dtr = port.rts = False
    port.port = port_name
    port.open()
    with port:
        port.reset_input_buffer()
        port.write(b"\r")
        read_until(port, re.compile(rb"(?:^|\n)[^\r\n]{0,100}# ?$"), 5)
        command(port, 'test "$(id -u)" = 0 && test "$(uname -m)" = aarch64 && command -v python3')
        verify = f"echo '{digest}  {KIT_PATH}' | sha256sum -c -"
        # Existing files are reused only if byte-identical. A new file is linked
        # into place after verification, without replacing any existing copy.
        if "PRESENT" in command(port, f"if test -e {KIT_PATH}; then echo PRESENT; else echo ABSENT; fi").splitlines():
            command(port, verify)
        else:
            stage = "/root/.demo522-" + secrets.token_hex(8)
            command(port, "mkdir -m 700 " + stage)
            encoded = base64.b64encode(data).decode("ascii")
            print("Transferring demo to the DE25-Nano...", flush=True)
            try:
                for start in range(0, len(encoded), 660):
                    chunk = encoded[start:start + 660]
                    command(port, f"printf %s '{chunk}' >> {stage}/data")
                command(port, f"base64 -d {stage}/data > {stage}/demo")
                command(port, f"echo '{digest}  {stage}/demo' | sha256sum -c -")
                command(port, f"ln {stage}/demo {KIT_PATH}")
            finally:
                command(port, f"rm -f {stage}/data {stage}/demo && rmdir {stage}")
        print(f"Installed on kit: {KIT_PATH}", flush=True)
        print(command(port, f"python3 {KIT_PATH} {selection}", 105))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("test", choices=["all", *TESTS], default="all", nargs="?")
    parser.add_argument("--port", help="Windows UART port, e.g. COM26")
    args = parser.parse_args()
    program = Path(sys.argv[0]).resolve()
    if os.name == "nt":
        if not program.is_file() or not zipfile.is_zipfile(program):
            parser.error("On Windows use the packaged demo_5_2_2.pyz.")
        run_over_uart(program, args.port or "COM26", args.test)
    elif sys.platform == "linux" and not args.port:
        run_on_linux(program, args.test)
    else:
        parser.error("Use --port on Windows, or run directly on HPS Linux.")


if __name__ == "__main__":
    try:
        main()
    except (OSError, RuntimeError, subprocess.SubprocessError, ImportError) as exc:
        sys.exit(f"FAIL: {exc}")
