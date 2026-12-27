"""Generate local ESP32 and checkout server configuration."""

import argparse
import getpass
import ipaddress
import json
import os
from pathlib import Path
import secrets
import tempfile
from urllib.parse import urlsplit


PROJECT = Path(__file__).resolve().parents[1]


def c_string(value):
    return '"' + "".join(f"\\x{byte:02x}" for byte in value.encode()) + '"'


def write_private(path, contents):
    with tempfile.NamedTemporaryFile(
        mode="w", encoding="utf-8", dir=path.parent, delete=False
    ) as temporary:
        staged = Path(temporary.name)
        try:
            temporary.write(contents)
            temporary.close()
            os.replace(staged, path)
        finally:
            staged.unlink(missing_ok=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--host", required=True, type=ipaddress.IPv4Address, help="Mac's Wi-Fi IPv4 address")
    parser.add_argument("--port", default=8000, type=int)
    parser.add_argument("--device-origin", help="HTTPS origin for the ESP32 service in PayPal Sandbox mode")
    parser.add_argument("--usb-mock", action="store_true", help="use the wired USB relay for a local mock test")
    parser.add_argument("--ssid", help="Wi-Fi name (prompts if omitted)")
    args = parser.parse_args()

    if not 1 <= args.port <= 9999:
        parser.error("choose a port from 1 to 9999 to fit the OLED QR code")
    if args.usb_mock and args.device_origin:
        parser.error("--usb-mock is only for the local simulated checkout")
    if args.host.is_unspecified or args.host.is_loopback or args.host.is_multicast:
        parser.error("use a Wi-Fi address reachable by the phone and ESP32")
    browser_origin = f"http://{args.host}:{args.port}"
    device_origin = args.device_origin or browser_origin
    endpoint = urlsplit(device_origin)
    if args.device_origin and (
        endpoint.scheme != "https"
        or not endpoint.hostname
        or endpoint.username is not None
        or endpoint.path not in ("", "/")
        or endpoint.query
        or endpoint.fragment
    ):
        parser.error("--device-origin must be an HTTPS origin without credentials or a path")
    device_origin = device_origin.rstrip("/")

    ssid = args.ssid or input("Wi-Fi name: ")
    password = getpass.getpass("Wi-Fi password (hidden, blank for open Wi-Fi): ")
    ssid_bytes = len(ssid.encode())
    password_bytes = len(password.encode())
    if not 1 <= ssid_bytes <= 32 or "\0" in ssid:
        parser.error("the Wi-Fi name must be 1 to 32 bytes")
    if password and (
        "\0" in password
        or not (8 <= password_bytes <= 63 or (
            password_bytes == 64 and all(character in "0123456789abcdefABCDEF" for character in password)
        ))
    ):
        parser.error("use a WPA password of 8 to 63 bytes, or a 64-digit hexadecimal key")

    settings = PROJECT / "checkout.local.json"
    key = bytes.fromhex(json.loads(settings.read_text())["key"]) if settings.exists() else secrets.token_bytes(32)
    if len(key) != 32:
        parser.error("the key in checkout.local.json must be 32 bytes")
    key_literal = ", ".join(f"0x{byte:02x}" for byte in key)
    write_private(settings, json.dumps({"key": key.hex()}, indent=2) + "\n")
    write_private(
        PROJECT / "src" / "checkout.local.h",
        "\n".join((
            "#pragma once",
            f"#define CHECKOUT_WIFI_SSID {c_string(ssid)}",
            f"#define CHECKOUT_WIFI_PASSWORD {c_string(password)}",
            f"#define CHECKOUT_BROWSER_ORIGIN {c_string(browser_origin)}",
            f"#define CHECKOUT_DEVICE_ORIGIN {c_string(device_origin)}",
            f"#define CHECKOUT_KEY_BYTES {{ {key_literal} }}",
            f"#define CHECKOUT_USB_MOCK {int(args.usb_mock)}",
            "",
        )),
    )
    # PlatformIO may have compiled the source before the optional header existed.
    os.utime(PROJECT / "src" / "parking_checkout.c", None)
    print("Checkout settings saved. The Wi-Fi password and device key are kept in ignored local files.")


if __name__ == "__main__":
    main()
