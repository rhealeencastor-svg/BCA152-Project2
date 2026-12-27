#!/usr/bin/env python3
"""PayPal Sandbox or explicitly selected mock checkout for the tabletop parking demo."""

import argparse
import base64
from dataclasses import dataclass, field
from decimal import Decimal
from html import escape
from http.client import HTTPException, HTTPSConnection
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import hmac
import json
import os
from pathlib import Path
import re
import secrets
import string
from threading import Lock
import time
from urllib.parse import parse_qs, urlencode, urlsplit
from uuid import uuid4


KEY_FILE = Path(__file__).resolve().parents[1] / "checkout.local.json"
SESSION_SECONDS = 600
PAID_SECONDS = 45
FORM_SECONDS = 120
AMOUNT = "10.00"
CURRENCY = "PHP"
CODE_ALPHABET = string.ascii_uppercase + string.digits
SANDBOX_API = "api-m.sandbox.paypal.com"
SANDBOX_CHECKOUT = "www.sandbox.paypal.com"
DEVICE_PATH = re.compile(r"/s/([a-f0-9]{32})")
BROWSER_PATH = re.compile(r"/([A-Z0-9]{4})(?:/(return|cancel))?")
HEX32 = re.compile(r"[a-f0-9]{32}")
HEX64 = re.compile(r"[a-f0-9]{64}")
PAYPAL_ID = re.compile(r"[A-Z0-9]{10,32}")
PAYPAL_MERCHANT_ID = re.compile(r"[2-9A-HJ-NP-Z]{13}")


def tag(key, message):
    return hmac.digest(key, message.encode("ascii"), "sha256").hex()


def load_key():
    value = json.loads(KEY_FILE.read_text(encoding="utf-8"))
    key = value.get("key") if isinstance(value, dict) else None
    if not isinstance(key, str) or not re.fullmatch(r"[a-fA-F0-9]{64}", key):
        raise ValueError("checkout.local.json must contain a 64-character hexadecimal key")
    return bytes.fromhex(key)


def parse_fields(query, max_fields):
    try:
        return parse_qs(query, keep_blank_values=True, strict_parsing=True,
                        max_num_fields=max_fields, errors="strict")
    except (UnicodeError, ValueError):
        return {}


@dataclass(frozen=True)
class PayPalOrder:
    order_id: str
    approval_url: str
    callback_state: str
    capture_request_id: str = field(default_factory=lambda: str(uuid4()))


class PayPalError(Exception):
    """An incomplete, rejected, or unexpected Sandbox transaction."""


class PayPalSandbox:
    def __init__(self, client_id, secret, merchant_id, public_base_url):
        self.basic_auth = base64.b64encode(f"{client_id}:{secret}".encode()).decode("ascii")
        self.merchant = merchant_id
        self.public_base_url = public_base_url

    @classmethod
    def from_environment(cls):
        names = ("PAYPAL_CLIENT_ID", "PAYPAL_CLIENT_SECRET", "PAYPAL_MERCHANT_ID",
                 "PAYPAL_PUBLIC_BASE_URL")
        values = [os.environ.get(name, "").strip() for name in names]
        missing = [name for name, value in zip(names, values) if not value]
        if missing:
            raise ValueError(f"Set {', '.join(missing)} for PayPal Sandbox, or deliberately select --mock")
        if not PAYPAL_MERCHANT_ID.fullmatch(values[2]):
            raise ValueError("PAYPAL_MERCHANT_ID must be the Sandbox business account merchant ID")
        try:
            origin = urlsplit(values[3])
            if (origin.scheme != "https" or not origin.hostname or origin.username is not None
                    or origin.password is not None or origin.path not in ("", "/")
                    or origin.query or origin.fragment or any(c.isspace() for c in values[3])):
                raise ValueError
            _ = origin.port  # Reject invalid port syntax too.
        except ValueError:
            raise ValueError("PAYPAL_PUBLIC_BASE_URL must be an externally reachable HTTPS origin") from None
        return cls(*values[:3], values[3].rstrip("/"))

    def request(self, method, path, headers, body=None):
        # A fixed TLS host and direct connection prevent redirects from receiving credentials.
        connection = HTTPSConnection(SANDBOX_API, timeout=8)
        try:
            connection.request(method, path, body, {"Accept": "application/json", **headers})
            response = connection.getresponse()
            raw_payload = response.read(128 * 1024 + 1)
            if not 200 <= response.status < 300 or len(raw_payload) > 128 * 1024:
                raise PayPalError(f"Sandbox request rejected (HTTP {response.status})")
            payload = json.loads(raw_payload)
            if not isinstance(payload, dict):
                raise PayPalError("Unexpected Sandbox response")
            return payload
        except (HTTPException, OSError, ValueError) as error:
            raise PayPalError("Could not read the Sandbox response") from error
        finally:
            connection.close()

    def token(self):
        auth = self.request("POST", "/v1/oauth2/token", {
            "Authorization": f"Basic {self.basic_auth}",
            "Content-Type": "application/x-www-form-urlencoded",
        }, "grant_type=client_credentials")
        access_token = auth.get("access_token")
        if not isinstance(access_token, str) or not re.fullmatch(r"[A-Za-z0-9._~+/=-]+", access_token):
            raise PayPalError("Sandbox authorization failed")
        return {"Authorization": f"Bearer {access_token}"}

    def create_order(self, session_id, browser_code):
        callback_state = secrets.token_hex(16)
        browser_url = f"{self.public_base_url}/{browser_code}"
        query = urlencode({"state": callback_state})
        payload = {
            "intent": "CAPTURE",
            "purchase_units": [{
                "reference_id": session_id,
                "custom_id": session_id,
                "payee": {"merchant_id": self.merchant},
                "amount": {"currency_code": CURRENCY, "value": AMOUNT},
            }],
            "payment_source": {"paypal": {"experience_context": {
                "return_url": f"{browser_url}/return?{query}",
                "cancel_url": f"{browser_url}/cancel?{query}",
                "shipping_preference": "NO_SHIPPING",
                "user_action": "PAY_NOW",
            }}},
        }
        response = self.request("POST", "/v2/checkout/orders", {
            **self.token(),
            "Content-Type": "application/json",
            "PayPal-Request-Id": str(uuid4()),
        }, json.dumps(payload))
        order_id = response.get("id")
        if not isinstance(order_id, str) or not PAYPAL_ID.fullmatch(order_id):
            raise PayPalError("Missing order reference")
        links = response.get("links")
        for link in links if isinstance(links, list) else []:
            if isinstance(link, dict) and link.get("rel") in ("approve", "payer-action"):
                href = link.get("href")
                if not isinstance(href, str) or any(ord(c) < 33 or ord(c) >= 127 for c in href):
                    continue
                try:
                    approval = urlsplit(href)
                except ValueError:
                    continue
                if approval.scheme == "https" and approval.netloc == SANDBOX_CHECKOUT:
                    return PayPalOrder(order_id, href, callback_state)
        raise PayPalError("Missing Sandbox approval link")

    def verify_capture(self, order, session_id):
        headers = self.token()
        path = f"/v2/checkout/orders/{order.order_id}"
        details = self.request("GET", path, headers)
        unit = order_unit(details, order.order_id, session_id)
        payee = unit.get("payee")
        if (details.get("intent") != "CAPTURE" or unit.get("custom_id") != session_id
                or not isinstance(payee, dict) or payee.get("merchant_id") != self.merchant
                or not expected_money(unit.get("amount"))):
            raise PayPalError("Order does not match the parking session")
        if details.get("status") == "APPROVED":
            details = self.request("POST", f"{path}/capture", {
                **headers,
                "Content-Type": "application/json",
                "PayPal-Request-Id": order.capture_request_id,
                "Prefer": "return=representation",
            }, "{}")
            unit = order_unit(details, order.order_id, session_id)
            # The capture representation can omit the fields already verified on the order.
            payee = unit.get("payee", {"merchant_id": self.merchant})
            if (unit.get("custom_id", session_id) != session_id
                    or not isinstance(payee, dict) or payee.get("merchant_id") != self.merchant):
                raise PayPalError("Capture metadata does not match the stored order")
        payments = unit.get("payments")
        captures = payments.get("captures") if isinstance(payments, dict) else None
        capture = captures[0] if isinstance(captures, list) and len(captures) == 1 else None
        if (details.get("status") != "COMPLETED" or not isinstance(capture, dict)
                or capture.get("status") != "COMPLETED"
                or not isinstance(capture.get("id"), str) or not PAYPAL_ID.fullmatch(capture["id"])
                or capture.get("custom_id", session_id) != session_id
                or not expected_money(capture.get("amount"))):
            raise PayPalError("Sandbox payment was not captured in full")


def order_unit(order, order_id, session_id):
    units = order.get("purchase_units")
    unit = units[0] if isinstance(units, list) and len(units) == 1 else None
    if (order.get("id") != order_id or not isinstance(unit, dict)
            or unit.get("reference_id") != session_id):
        raise PayPalError("Response does not match the stored order")
    return unit


def expected_money(value):
    if not isinstance(value, dict) or value.get("currency_code") != CURRENCY:
        return False
    amount = value.get("value")
    return (isinstance(amount, str) and re.fullmatch(r"[0-9]+(?:\.[0-9]{1,2})?", amount)
            and Decimal(amount) == Decimal(AMOUNT))


@dataclass
class Session:
    session_id: str
    code: str
    expires: float
    paid_until: float | None = None
    order: PayPalOrder | None = None
    busy: bool = False
    consumed_forms: dict[str, int] = field(default_factory=dict)

    def status(self, now):
        if now >= self.expires:
            return "expired"
        if self.paid_until is not None:
            return "paid" if now < self.paid_until else "expired"
        return "pending"


class Checkout:
    def __init__(self, key, paypal, clock=time.monotonic):
        self.device_key = key
        self.form_key = secrets.token_bytes(32)
        self.paypal = paypal
        self.clock = clock
        self.lock = Lock()
        # Preserve session and code tombstones for the lifetime of this process.
        self.sessions = {}
        self.codes = {}

    def register(self, session_id):
        session = self.sessions.get(session_id)
        now = self.clock()
        if session is None:
            if len(self.codes) == len(CODE_ALPHABET) ** 4:
                return None
            while True:
                code = "".join(secrets.choice(CODE_ALPHABET) for _ in range(4))
                if code not in self.codes:
                    break
            session = Session(session_id, code, now + SESSION_SECONDS)
            self.sessions[session_id] = session
            self.codes[code] = session
        return session if session.status(now) != "expired" else None

    def form_token(self, session, nonce, choice):
        expiry = min(int(session.expires), int(self.clock() + FORM_SECONDS))
        frame = f"{choice}:{session.session_id}:{session.code}:{CURRENCY}:{AMOUNT}:{nonce}:{expiry}"
        return f"{choice}.{nonce}.{expiry}.{tag(self.form_key, frame)}"

    def consume_form(self, session, token, choices):
        parts = token.split(".")
        if len(parts) != 4:
            return None
        choice, nonce, expiry, signature = parts
        if (choice not in choices or not HEX32.fullmatch(nonce) or not re.fullmatch(r"[0-9]{1,16}", expiry)
                or not HEX64.fullmatch(signature)):
            return None
        now = self.clock()
        session.consumed_forms = {key: limit for key, limit in session.consumed_forms.items() if limit > now}
        if session.status(now) != "pending" or now >= int(expiry) or nonce in session.consumed_forms:
            return None
        frame = f"{choice}:{session.session_id}:{session.code}:{CURRENCY}:{AMOUNT}:{nonce}:{expiry}"
        if not hmac.compare_digest(signature, tag(self.form_key, frame)):
            return None
        session.consumed_forms[nonce] = int(expiry)
        return choice

    def mark_paid(self, session):
        now = self.clock()
        if session.status(now) == "pending":
            session.paid_until = min(session.expires, now + PAID_SECONDS)
            return True
        return False


class CheckoutServer(ThreadingHTTPServer):
    def __init__(self, address, checkout):
        self.checkout = checkout
        super().__init__(address, Handler)

    def get_request(self):
        connection, address = super().get_request()
        connection.settimeout(10)
        return connection, address


class Handler(BaseHTTPRequestHandler):
    def log_message(self, format, *args):
        # Access logs would otherwise include checkout, session, and callback tokens.
        pass

    def reply(self, status, body, content_type="text/plain; charset=utf-8", location=None):
        payload = body.encode("utf-8")
        self.send_response(status)
        self.send_header("Content-Type", content_type)
        self.send_header("Content-Length", str(len(payload)))
        self.send_header("Cache-Control", "no-store")
        self.send_header("X-Parking-Mode", "mock" if self.server.checkout.paypal is None else "sandbox")
        self.send_header("Referrer-Policy", "no-referrer")
        self.send_header("X-Content-Type-Options", "nosniff")
        self.send_header("Content-Security-Policy", "default-src 'none'; base-uri 'none'; "
                         "frame-ancestors 'none'; form-action 'self' https://www.sandbox.paypal.com; "
                         "style-src 'unsafe-inline'")
        if location is not None:
            self.send_header("Location", location)
        self.end_headers()
        self.wfile.write(payload)

    def page(self, status, content):
        mode = ("Mock checkout · instructor approval required" if self.server.checkout.paypal is None
                else "PayPal Sandbox · test payments only")
        body = ("<!doctype html><html lang='en'><meta charset='utf-8'>"
                "<meta name='viewport' content='width=device-width,initial-scale=1'>"
                "<title>Parking checkout</title><style>body{font:1rem system-ui,sans-serif;margin:3rem auto;"
                "max-width:30rem;padding:0 1rem}button{font:inherit;padding:.7rem 1rem;margin:.3rem 0}"
                "button,a{touch-action:manipulation}</style><main><h1>Parking checkout</h1>"
                f"<p>{mode}</p>{content}</main></html>")
        self.reply(status, body, "text/html; charset=utf-8")

    def signed_reply(self, frame):
        self.reply(200, f"{frame}:{tag(self.server.checkout.device_key, frame)}")

    def authenticated(self, message):
        values = self.headers.get_all("X-Device-Signature", [])
        expected = tag(self.server.checkout.device_key, message)
        return len(values) == 1 and HEX64.fullmatch(values[0]) and hmac.compare_digest(values[0], expected)

    def do_GET(self):
        target = urlsplit(self.path)
        device = DEVICE_PATH.fullmatch(target.path)
        browser = BROWSER_PATH.fullmatch(target.path)
        if device:
            self.poll(device[1], target.query)
        elif browser and browser[2]:
            self.paypal_callback(browser[1], browser[2], target.query)
        elif browser and not target.query:
            self.browser_page(browser[1])
        elif target.path == "/" and not target.query:
            self.page(200, "<p>Scan the QR code on the OLED to open your parking session.</p>")
        else:
            self.page(404, "<p>Checkout link not found.</p>")

    def do_POST(self):
        target = urlsplit(self.path)
        device = DEVICE_PATH.fullmatch(target.path)
        browser = BROWSER_PATH.fullmatch(target.path)
        if device and not target.query:
            self.register_device(device[1])
        elif browser and not browser[2] and not target.query:
            self.browser_submit(browser[1])
        else:
            self.page(404, "<p>Checkout link not found.</p>")

    def register_device(self, session_id):
        checkout = self.server.checkout
        if not self.authenticated(f"register:{session_id}"):
            self.reply(401, "Unauthorized")
            return
        with checkout.lock:
            session = checkout.register(session_id)
        if session is None:
            self.reply(410, "Session unavailable")
        else:
            self.signed_reply(f"checkout:{session_id}:{session.code}")

    def poll(self, session_id, query):
        checkout = self.server.checkout
        fields = parse_fields(query, 1)
        nonce = fields.get("r", [""])[0]
        if not HEX32.fullmatch(nonce):
            self.reply(400, "Invalid poll nonce")
            return
        if not self.authenticated(f"poll:{session_id}:{nonce}"):
            self.reply(401, "Unauthorized")
            return
        with checkout.lock:
            session = checkout.sessions.get(session_id)
            status = session.status(checkout.clock()) if session is not None else "expired"
        self.signed_reply(f"{status}:{session_id}:{nonce}")

    def browser_page(self, code):
        checkout = self.server.checkout
        with checkout.lock:
            session = checkout.codes.get(code)
            status = session.status(checkout.clock()) if session is not None else "expired"
            if status == "pending":
                content = self.payment_form(checkout, session)
        if status == "pending":
            self.page(200, content)
        elif status == "paid":
            self.page(200, "<p>Payment verified. The parking gate can now open.</p>")
        else:
            self.page(410, "<p>This checkout link has expired.</p>")

    def payment_form(self, checkout, session):
        price = f"<p>Test amount <strong>{CURRENCY} {AMOUNT}</strong></p>"
        if session.busy:
            return price + "<p>Payment verification is in progress. Refresh to check again.</p>"
        if session.order is not None:
            return price + f"<p><a href='{escape(session.order.approval_url, quote=True)}'>Continue in PayPal Sandbox</a></p>"
        nonce = secrets.token_hex(16)
        choices = (("start", "Continue to PayPal Sandbox"),) if checkout.paypal else (
            ("accept", "Simulate successful payment"), ("decline", "Simulate declined payment"),
        )
        buttons = "".join(f"<p><button name='token' value='{checkout.form_token(session, nonce, choice)}'>"
                          f"{label}</button></p>" for choice, label in choices)
        return price + f"<form method='post' action='/{session.code}'>{buttons}</form>"

    def form_value(self):
        lengths = self.headers.get_all("Content-Length", [])
        if (self.headers.get_content_type() != "application/x-www-form-urlencoded"
                or len(lengths) != 1 or not re.fullmatch(r"[1-9][0-9]{0,2}", lengths[0])):
            return ""
        length = int(lengths[0])
        try:
            raw = self.rfile.read(length)
            if len(raw) == length:
                return parse_fields(raw.decode("ascii"), 1).get("token", [""])[0]
        except (OSError, UnicodeError):
            pass
        return ""

    def browser_submit(self, code):
        checkout = self.server.checkout
        token = self.form_value()
        with checkout.lock:
            session = checkout.codes.get(code)
            choice = None
            if session is not None and not session.busy and session.order is None:
                choices = ("start",) if checkout.paypal else ("accept", "decline")
                choice = checkout.consume_form(session, token, choices)
                if choice == "start":
                    session.busy = True
                elif choice == "accept" and not checkout.mark_paid(session):
                    choice = None
        if choice is None:
            self.page(409, "<p>This form has expired or already been used. Scan the current QR code again.</p>")
        elif choice == "decline":
            self.page(200, f"<p>Simulated payment declined. The gate stays closed.</p><p><a href='/{code}'>Try again</a></p>")
        elif choice == "accept":
            self.page(200, "<p>Simulated payment verified. The parking gate can now open.</p>")
        else:
            self.start_paypal(session)

    def start_paypal(self, session):
        checkout = self.server.checkout
        order = None
        try:
            order = checkout.paypal.create_order(session.session_id, session.code)
        except PayPalError:
            pass
        finally:
            with checkout.lock:
                session.busy = False
                live = session.status(checkout.clock()) == "pending"
                if live:
                    session.order = order
        if not live:
            self.page(410, "<p>This checkout link has expired.</p>")
        elif order is None:
            self.page(502, f"<p>Could not start PayPal Sandbox checkout.</p><p><a href='/{session.code}'>Try again</a></p>")
        else:
            self.reply(303, "Continue in PayPal Sandbox", location=order.approval_url)

    def paypal_callback(self, code, action, query):
        checkout = self.server.checkout
        fields = parse_fields(query, 5)
        state = fields.get("state", [])
        token = fields.get("token", [])
        with checkout.lock:
            session = checkout.codes.get(code)
            order = session.order if session is not None else None
            valid = (checkout.paypal is not None and order is not None and not session.busy
                     and session.status(checkout.clock()) == "pending" and len(state) == 1
                     and HEX32.fullmatch(state[0]) and hmac.compare_digest(state[0], order.callback_state)
                     and (token == [order.order_id] if action == "return" else token in ([], [order.order_id])))
            if valid and action == "cancel":
                session.order = None
            elif valid:
                session.busy = True
        if not valid:
            self.page(409, "<p>This checkout callback is no longer current.</p>")
        elif action == "cancel":
            self.page(200, f"<p>Checkout cancelled. The gate stays closed.</p><p><a href='/{code}'>Try again</a></p>")
        else:
            self.finish_paypal(session, order)

    def finish_paypal(self, session, order):
        checkout = self.server.checkout
        verified = False
        try:
            checkout.paypal.verify_capture(order, session.session_id)
            verified = True
        except PayPalError:
            pass
        finally:
            with checkout.lock:
                session.busy = False
                paid = verified and checkout.mark_paid(session)
        if paid:
            self.page(200, "<p>Sandbox payment verified. The parking gate can now open.</p>")
        else:
            self.page(409, f"<p>Payment could not be verified for this session. The gate stays closed.</p>"
                           f"<p><a href='/{session.code}'>Return to checkout</a></p>")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--bind", default="0.0.0.0", help="host interface (default: 0.0.0.0)")
    parser.add_argument("--port", default=8000, type=int, help="HTTP port (default: 8000)")
    parser.add_argument("--mock", action="store_true", help="enable simulated checkout with instructor approval")
    args = parser.parse_args()
    try:
        key = load_key()
        paypal = None if args.mock else PayPalSandbox.from_environment()
        server = CheckoutServer((args.bind, args.port), Checkout(key, paypal))
    except (OSError, ValueError) as error:
        if isinstance(error, json.JSONDecodeError):
            parser.error("checkout.local.json must contain valid JSON")
        parser.error(str(error))
    with server:
        mode = "mock checkout" if args.mock else "PayPal Sandbox"
        print(f"Parking {mode} listening on {args.bind}:{server.server_port}", flush=True)
        try:
            server.serve_forever()
        except KeyboardInterrupt:
            pass


if __name__ == "__main__":
    main()
