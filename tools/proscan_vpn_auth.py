"""Run the RockBase IKE_AUTH experiment with a locally entered shared key."""

import argparse
import getpass
import hmac
from pathlib import Path
import time
import warnings

import serial


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--port", default="COM5")
    parser.add_argument("--result", type=Path)
    parser.add_argument("--write-key-header", action="store_true")
    args = parser.parse_args()
    transcript = []

    def report(message):
        print(message)
        if args.result:
            args.result.write_text("\n".join([*transcript, message]) + "\n", encoding="utf-8")

    try:
        with warnings.catch_warnings():
            warnings.simplefilter("error", getpass.GetPassWarning)
            secret = getpass.getpass("FortiGate pre-shared key: ").encode("utf-8")
        if not 1 <= len(secret) <= 256 or any(byte < 32 for byte in secret):
            raise ValueError("Use a shared key of 1 to 256 bytes with no control characters.")
        if args.write_key_header:
            pad = hmac.digest(secret, b"Key Pad for IKEv2", "sha256")
            del secret
            header = Path(__file__).resolve().parents[1] / "include" / "proscan_vpn_secret.local.h"
            values = ", ".join(f"0x{byte:02x}" for byte in pad)
            header.write_text(f"#pragma once\n\nconstexpr unsigned char localVpnPskPad[] = {{{values}}};\n",
                              encoding="ascii")
            report("Local VPN key prepared for the firmware build.")
            return 0
        with serial.Serial(args.port, 115200, timeout=0.25, write_timeout=2) as port:
            deadline = time.monotonic() + 20
            while time.monotonic() < deadline:
                port.write(b"status\n")
                read_until = time.monotonic() + 1
                while time.monotonic() < read_until:
                    if port.readline().startswith((b"Status link=2 ", b"Status link=3 ")):
                        break
                else:
                    continue
                break
            else:
                raise RuntimeError("The board did not join Wi-Fi. Turn on the Away hotspot and try again.")
            port.write(b"vpn-auth " + secret + b"\n")
            del secret
            deadline = time.monotonic() + 30
            assigned = ""
            route_ready = False
            while time.monotonic() < deadline:
                line = port.readline().decode("ascii", errors="replace").strip()
                if "assert failed" in line or "panic'ed" in line or line == "Rebooting...":
                    raise RuntimeError(line)
                if line.startswith(("IKE_", "Mode Config ", "FortiGate PSK", "No IKE_", "Could not send IKE_",
                                    "VPN TCP", "VPN ProScan", "VPN ESP", "Negotiated ESP", "Link state:")):
                    print(line)
                    if len(transcript) < 40:
                        transcript.append(line)
                if line.startswith("Mode Config assigned "):
                    assigned = line
                if line == "IKE_AUTH and Mode Config probe passed":
                    route_ready = True
                if route_ready and line == "Link state: 3":
                    report(f"Authenticated. {assigned}. ProScan connected through VPN.")
                    return 0
                if line.endswith("was not accepted") or line.startswith(("No IKE_", "Could not send IKE_")):
                    raise RuntimeError(line)
            if route_ready:
                raise RuntimeError(f"Authenticated. {assigned}. ProScan did not connect through VPN.")
            raise RuntimeError("No complete VPN result. Check that the probe firmware is installed.")
    except (OSError, RuntimeError, ValueError, getpass.GetPassWarning) as error:
        report(str(error))
        return 1


if __name__ == "__main__":
    raise SystemExit(main())
