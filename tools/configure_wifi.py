"""Provision Wi-Fi over the COM maintenance port; never print or save passwords."""
import argparse
from getpass import getpass
import re
import time

import serial


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("port", help="ESP32 COM connector, not its native USB connector")
    args = parser.parse_args()
    ssid = input("Wi-Fi SSID (exact case and spelling): ").encode("utf-8")
    password = getpass("Wi-Fi password (hidden): ").encode("utf-8")
    if not 1 <= len(ssid) <= 32 or not 8 <= len(password) <= 63 or b"\0" in ssid + password:
        parser.error("SSID must be 1–32 bytes and password 8–63 bytes, without NUL.")
    port = serial.Serial(port=None, baudrate=115200, timeout=0.1, write_timeout=2)
    port.dtr = False
    port.rts = False
    port.port = args.port
    with port:
        port.reset_input_buffer()
        port.write(("net-set " + ssid.hex() + " " + password.hex() + "\n").encode())
        port.flush()
        deadline = time.monotonic() + 40
        last_status = 0
        pending = bytearray()
        while time.monotonic() < deadline:
            pending.extend(port.read(4096))
            matches = re.findall(rb"(?:NET CONNECTED ip=|wifi=1 ip=)([0-9.]+)", pending)
            if matches and matches[-1] != b"0.0.0.0":
                print("Connected: http://" + matches[-1].decode() + "/")
                return
            # Keep only enough diagnostic text to match a complete status line.
            if len(pending) > 8192:
                del pending[:-4096]
            if time.monotonic() - last_status >= 2:
                port.write(b"net-status\n")
                last_status = time.monotonic()
    raise SystemExit("Not connected yet. Check SSID, password and a 2.4 GHz network; no raw logs shown.")


if __name__ == "__main__":
    try:
        main()
    except serial.SerialException:
        raise SystemExit("Cannot open or communicate with COM. Check the port and close other serial tools.")
