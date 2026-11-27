"""Configure a ProScan Remote board over its local USB serial port."""

import argparse
import getpass
import re
import time

import serial


def send(port, command, expected):
    port.write((command + "\n").encode("utf-8"))
    deadline = time.monotonic() + 15
    while time.monotonic() < deadline:
        line = port.readline().decode("utf-8", errors="replace").strip()
        if line == expected:
            return
        if line:
            print(line)
    raise RuntimeError("The board did not confirm the command. Complete calibration and try again.")


def validate_text(value, label, maximum, minimum=0):
    if not minimum <= len(value.encode("utf-8")) <= maximum or any(ord(ch) < 32 for ch in value):
        raise ValueError(f"{label} must contain {minimum} to {maximum} UTF-8 bytes without control characters.")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--port", default="COM5")
    parser.add_argument("--profile", choices=("home", "away"), default="home")
    parser.add_argument("--server")
    args = parser.parse_args()

    try:
        address, separator, service = (args.server or input("ProScan server (hostname:port): ")).partition(":")
        if not separator or not service.isascii() or not service.isdecimal() or not 1 <= int(service) <= 65535:
            raise ValueError("Use hostname:port or IPv4:port.")
        if len(address) > 253 or any(not re.fullmatch(r"[a-zA-Z0-9](?:[a-zA-Z0-9-]{0,61}[a-zA-Z0-9])?", label)
                                     for label in address.split(".")):
            raise ValueError("Invalid hostname or IPv4 address.")
        endpoint = f"{address}:{int(service)}"
        print("Complete touchscreen calibration if the board is asking for it.")
        ssid = input("Wi-Fi network name (SSID): ")
        validate_text(ssid, "SSID", 32, 1)
        password = getpass.getpass("Wi-Fi password (blank for an open network): ")
        validate_text(password, "Password", 64)

        with serial.Serial(args.port, 115200, timeout=1, write_timeout=2) as port:
            port.reset_input_buffer()
            send(port, f"profile {args.profile}", f"Editing {args.profile} profile")
            staged = "Staged. Use save to apply."
            send(port, f"ssid {ssid}", staged)
            send(port, f"password {password}", staged)
            send(port, f"server {endpoint}", staged)
            send(port, "save", "Settings saved")
            print("Settings saved. Waiting for Monitor Mode...")
            deadline = time.monotonic() + 30
            while time.monotonic() < deadline:
                if port.readline().strip() == b"Link state: 3":
                    print("ProScan connected in Monitor Mode.")
                    return 0
            print("The board will keep retrying. Its screen shows the current connection state.")
        return 0
    except (OSError, RuntimeError, ValueError, serial.SerialException) as error:
        print(error)
        return 1


if __name__ == "__main__":
    raise SystemExit(main())
