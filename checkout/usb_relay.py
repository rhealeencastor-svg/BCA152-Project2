#!/usr/bin/env python3
"""Relay ESP32 checkout requests over USB to a local mock checkout server."""

import argparse
from http.client import HTTPConnection, HTTPException
from ipaddress import IPv4Address, IPv4Network
import re
import sys
from urllib.parse import urlsplit

import serial


BAUD_RATE = 115200
MAX_SERIAL_LINE = 2048
MAX_BODY = 176
REQUEST_MARKER = "USB_CHECKOUT_REQUEST"
REQUEST = re.compile(
    rf"(?<!\S){REQUEST_MARKER} ([a-f0-9]{{8}}) (GET|POST) "
    r"(/s/([a-f0-9]{32})(?:\?r=([a-f0-9]{32}))?) ([a-f0-9]{64})$"
)
ANSI_COLOR = re.compile(r"\x1b\[[0-9;]*m")
LOCAL_NETWORKS = tuple(IPv4Network(network) for network in (
    "127.0.0.0/8", "10.0.0.0/8", "172.16.0.0/12", "192.168.0.0/16",
))
ORIGIN = re.compile(r"http://(?:localhost|[0-9.]+)(?::[0-9]{1,5})?/?")
RELAY_ERROR = (502, "-")


def local_origin(value):
    error = argparse.ArgumentTypeError("use an HTTP origin on localhost or a private IPv4 address")
    if not ORIGIN.fullmatch(value):
        raise error
    try:
        target = urlsplit(value)
        address = IPv4Address("127.0.0.1" if target.hostname == "localhost" else target.hostname)
        port = target.port if target.port is not None else 80
    except ValueError:
        raise error from None
    if port == 0 or not any(address in network for network in LOCAL_NETWORKS):
        raise error
    return str(address), port


def require_mock(origin):
    connection = HTTPConnection(*origin, timeout=3)
    try:
        connection.request("GET", "/", headers={"Connection": "close"})
        response = connection.getresponse()
        if response.getheader("X-Parking-Mode") != "mock" or 300 <= response.status < 400:
            raise ValueError("the checkout server must be running in --mock mode")
    finally:
        connection.close()


def request_from_line(line):
    match = REQUEST.search(ANSI_COLOR.sub("", line))
    if match is None:
        return None
    request_id, method, path, session_id, nonce, signature = match.groups()
    if (method == "GET") != (nonce is not None):
        return None
    return request_id, method, path, session_id, nonce, signature


def exchange(origin, method, path, session_id, nonce, signature):
    connection = HTTPConnection(*origin, timeout=3)
    try:
        connection.request(method, path, headers={
            "X-Device-Signature": signature,
            "Accept": "text/plain",
            "Connection": "close",
        })
        response = connection.getresponse()
        if (response.getheader("X-Parking-Mode") != "mock"
                or (response.status != 200 and not 400 <= response.status <= 599)):
            return RELAY_ERROR
        raw = response.read(MAX_BODY + 1)
        if len(raw) > MAX_BODY or any(not 32 <= byte <= 126 for byte in raw):
            return RELAY_ERROR
        body = raw.decode("ascii")
        if response.status == 200:
            frame = (rf"(?:pending|paid|expired):{session_id}:{nonce}:[a-f0-9]{{64}}" if method == "GET"
                     else rf"checkout:{session_id}:[A-Z0-9]{{4}}:[a-f0-9]{{64}}")
            if not re.fullmatch(frame, body):
                return RELAY_ERROR
        return response.status, body or "-"
    except (OSError, HTTPException):
        return RELAY_ERROR
    finally:
        connection.close()


def serial_lines(uart):
    partial = bytearray()
    overflow = False
    while True:
        chunk = uart.read_until(b"\n", MAX_SERIAL_LINE + 1)
        if len(partial) + len(chunk) > MAX_SERIAL_LINE:
            overflow = True
            partial.clear()
        if not overflow:
            partial.extend(chunk)
        if chunk.endswith(b"\n"):
            if not overflow:
                yield partial.rstrip(b"\r\n").decode("utf-8", errors="replace")
            partial.clear()
            overflow = False


def relay(uart, origin):
    for line in serial_lines(uart):
        if REQUEST_MARKER not in line:
            print(line, flush=True)
            continue
        request = request_from_line(line)
        if request is None:
            continue
        request_id, method, path, session_id, nonce, signature = request
        status, body = exchange(origin, method, path, session_id, nonce, signature)
        reply = f"USB_CHECKOUT_REPLY {request_id} {status} {body}\n".encode("ascii")
        if uart.write(reply) != len(reply):
            raise serial.SerialTimeoutException("could not write the complete USB checkout reply")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--port", required=True, help="ESP32 serial device, e.g. /dev/cu.SLAB_USBtoUART")
    parser.add_argument("--origin", type=local_origin, default="http://127.0.0.1:8000",
                        help="local --mock service origin (default: http://127.0.0.1:8000)")
    args = parser.parse_args()
    try:
        require_mock(args.origin)
    except (OSError, HTTPException, ValueError) as error:
        parser.exit(1, f"USB checkout relay could not connect to the mock checkout server: {error}\n")
    try:
        with serial.Serial(port=None, baudrate=BAUD_RATE, timeout=0.25, write_timeout=2,
                           exclusive=True) as uart:
            uart.dtr = False
            uart.rts = False
            uart.port = args.port
            uart.open()
            host, port = args.origin
            print(f"USB checkout relay listening on {args.port} at {BAUD_RATE} baud. "
                  f"Mock server: http://{host}:{port}", flush=True)
            relay(uart, args.origin)
    except KeyboardInterrupt:
        print("USB checkout relay stopped.", flush=True)
    except serial.SerialException as error:
        print(f"USB checkout relay serial error: {error}", file=sys.stderr, flush=True)
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
