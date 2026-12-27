"""Offline tests for the tabletop gate's checkout service."""

import unittest

from checkout.server import Checkout, expected_money


class CheckoutTests(unittest.TestCase):
    def setUp(self):
        self.now = 0
        self.checkout = Checkout(bytes(32), paypal=None, clock=lambda: self.now)
        self.session = self.checkout.register("a" * 32)

    def test_retry_preserves_original_deadline(self):
        self.now = 599
        retry = self.checkout.register(self.session.session_id)
        self.assertIs(retry, self.session)
        self.assertEqual(retry.status(self.now), "pending")
        self.assertEqual(retry.status(600), "expired")

    def test_expired_session_cannot_be_reopened(self):
        self.now = 600
        self.assertIsNone(self.checkout.register(self.session.session_id))
        self.assertFalse(self.checkout.mark_paid(self.session))

    def test_payment_window(self):
        self.assertTrue(self.checkout.mark_paid(self.session))
        self.assertEqual(self.session.status(44), "paid")
        self.assertEqual(self.session.status(45), "expired")

    def test_payment_does_not_extend_session(self):
        self.now = 590
        self.assertTrue(self.checkout.mark_paid(self.session))
        self.assertEqual(self.session.status(600), "expired")

    def test_next_vehicle_starts_unpaid(self):
        self.checkout.mark_paid(self.session)
        other = self.checkout.register("b" * 32)
        self.assertNotEqual(other.code, self.session.code)
        self.assertEqual(other.status(self.now), "pending")

    def test_demo_price_and_currency(self):
        self.assertTrue(expected_money({"currency_code": "PHP", "value": "10.00"}))
        self.assertFalse(expected_money({"currency_code": "PHP", "value": "9.00"}))
        self.assertFalse(expected_money({"currency_code": "USD", "value": "10.00"}))


if __name__ == "__main__":
    unittest.main()
