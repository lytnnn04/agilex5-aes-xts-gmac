"""Upload and execute the bounded RAM-only test on an idle root UART shell."""
import argparse
import base64
import hashlib
import re
import secrets
import sys
import time
from pathlib import Path

import serial


def read_until(port, pattern, seconds):
    buf = bytearray()
    deadline = time.monotonic() + seconds
    while time.monotonic() < deadline:
        buf.extend(port.read(port.in_waiting or 1))
        match = pattern.search(buf)
        if match:
            return bytes(buf[:match.start()]), match
    raise RuntimeError("UART timeout. Last output: " + buf[-900:].decode(errors="replace"))


def command(port, line, seconds=8):
    token = "XTS_" + secrets.token_hex(6)
    # The marker has its own line, distinct from serial echo of the command.
    end = re.compile(rb"\r?\n" + token.encode() + rb"=(\d+)\r?\n")
    port.write((line + "; printf '\\n" + token + "=%s\\n' \"$?\"\r").encode("ascii"))
    output, match = read_until(port, end, seconds)
    # Discard tty echo (possibly wrapped); only the output after the submitted line matters.
    output = output.decode(errors="replace").splitlines()
    marker_echo = next((i for i in range(len(output)-1, -1, -1) if token in output[i]), None)
    output = "\n".join(output[marker_echo+1:] if marker_echo is not None else output)
    if int(match.group(1)):
        raise RuntimeError("Kit command failed: " + output[-1800:])
    return output.strip()


def run(port_name):
    root = Path(__file__).resolve().parent
    port = serial.Serial(port=None, baudrate=115200, timeout=0.1, write_timeout=5)
    port.dtr = port.rts = False
    port.port = port_name
    port.open()
    with port:
        # Observe an empty, idle shell line before sending any commands.
        port.reset_input_buffer()
        port.write(b"\r")
        read_until(port, re.compile(rb"(?:^|\n)[^\r\n]{0,100}# ?$"), 4)
        identity = command(port, "id -u && uname -m")
        if not re.search(r"(?m)^0\s*$", identity) or "aarch64" not in identity:
            raise RuntimeError("Expected root on AArch64; observed " + repr(identity))
        command(port, "grep -q 'xts-aes-fpga' /proc/crypto && command -v base64 && command -v sha256sum")
        folder = command(port, "mktemp -d /tmp/xts-stream.XXXXXX")
        if not re.fullmatch(r"/tmp/xts-stream\.[A-Za-z0-9]+", folder):
            raise RuntimeError("Unexpected kit directory: " + repr(folder))
        print("Uploading to", folder, flush=True)
        for name in ("stream-arm64", "run.sh"):
            data = (root / name).read_bytes()
            encoded = base64.b64encode(data).decode("ascii")
            path = folder + "/" + name
            for i in range(0, len(encoded), 768):
                command(port, "printf %s '" + encoded[i:i+768] + "' >> " + path + ".b64")
            digest = hashlib.sha256(data).hexdigest()
            command(port, f"base64 -d {path}.b64 > {path} && echo '{digest}  {path}' | sha256sum -c -")
        command(port, "chmod 700 " + folder + "/stream-arm64")
        print("Executing 1 MiB test...", flush=True)
        print(command(port, "sh " + folder + "/run.sh", 90))


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("port", nargs="?", default="COM26")
    try:
        run(parser.parse_args().port)
    except (serial.SerialException, OSError, RuntimeError) as err:
        sys.exit(str(err))
