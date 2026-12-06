"""Offline checks for tools/r6_ledger_fee_probe.py: the analysis of the account and trade answers, and that the probe can only read."""

import json
import sys
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
import r6_ledger_fee_probe as probe

ACCOUNT = {
    "commissionRates": {"maker": "0.00100000", "taker": "0.00100000", "buyer": "0.00000000", "seller": "0.00000000"},
    "balances": [
        {"asset": "BTC", "free": "1.50000000", "locked": "0.00000000"},
        {"asset": "BNB", "free": "7777.12345678", "locked": "0.00000000"},
    ],
}


def trade(asset, amount, buyer=True):
    return {"symbol": "BTCUSDT", "id": 1, "orderId": 2, "price": "100.00", "qty": "1.000", "commission": amount, "commissionAsset": asset,
            "isBuyer": buyer, "isMaker": False}


class AccountAnalysis(unittest.TestCase):
    def test_a_bnb_entry_is_described_by_shape_and_never_by_amount(self):
        out = probe.analyze_account(json.dumps(ACCOUNT))
        self.assertEqual(out["commissionRates"]["maker"], "0.00100000")
        entry = out["bnb_entry"]
        self.assertTrue(entry["present"])
        self.assertEqual(entry["free"], {"type": "string", "int_digits": 4, "frac_digits": 8, "native_parser_accepts": True, "refusal": None})
        self.assertNotIn("7777", json.dumps(out), "no balance amount may be echoed")

    def test_no_bnb_entry_is_reported_as_absent(self):
        out = probe.analyze_account(json.dumps({"balances": [{"asset": "BTC", "free": "1.0", "locked": "0.0"}]}))
        self.assertEqual(out["bnb_entry"], {"present": False})

    def test_a_balance_the_native_parser_would_refuse_is_flagged(self):
        bad = {"balances": [{"asset": "BNB", "free": "1.123456789", "locked": "0"}]}
        out = probe.analyze_account(json.dumps(bad))
        self.assertFalse(out["bnb_entry"]["free"]["native_parser_accepts"])
        self.assertEqual(out["bnb_entry"]["free"]["refusal"], "more_than_8_fraction_digits")

    def test_garbage_is_not_parsed(self):
        self.assertEqual(probe.analyze_account("not json"), {"parsed": False})


class TradeAnalysis(unittest.TestCase):
    def analyze(self, trades):
        return probe.analyze_trades(json.dumps(trades))

    def test_commission_in_the_received_asset_is_ok(self):
        trades = self.analyze([trade("BTC", "0.00100000"), trade("USDT", "0.10000000", buyer=False)])
        self.assertEqual(trades["commission_asset_tally"], {"BTC": 1, "USDT": 1})
        self.assertEqual(trades["uncovered_assets"], [])
        self.assertTrue(probe.verdict({}, trades).startswith("OK:"))

    def test_commission_in_bnb_says_the_scope_must_carry_it(self):
        trades = self.analyze([trade("BNB", "0.00000100"), trade("BTC", "0.001")])
        account = probe.analyze_account(json.dumps(ACCOUNT))
        self.assertTrue(probe.verdict(account, trades).startswith("BNB IS CHARGED ("))

    def test_bnb_charged_but_absent_from_the_account_answer_is_called_out(self):
        trades = self.analyze([trade("BNB", "0.00000100")])
        no_bnb = probe.analyze_account(json.dumps({"balances": []}))
        self.assertTrue(probe.verdict(no_bnb, trades).startswith("BNB IS CHARGED BUT"))

    def test_an_asset_outside_the_scope_is_not_covered(self):
        trades = self.analyze([trade("XRP", "0.5")])
        self.assertEqual(trades["uncovered_assets"], ["XRP"])
        self.assertTrue(probe.verdict({}, trades).startswith("NOT COVERED"))

    def test_no_trades_is_not_an_answer(self):
        trades = self.analyze([])
        self.assertTrue(probe.verdict({}, trades).startswith("NO TRADES YET"))

    def test_a_commission_the_native_parser_would_refuse_is_flagged(self):
        trades = self.analyze([trade("BTC", "0.123456789")])
        self.assertIn("BTC:more_than_8_fraction_digits", trades["refusals"])
        self.assertTrue(probe.verdict({}, trades).startswith("CHECK:"))

    def test_only_the_last_few_trades_are_listed_and_no_order_id_is_printed(self):
        trades = self.analyze([trade("BTC", "0.001") for _ in range(12)])
        self.assertEqual(len(trades["last_trades"]), probe.LAST_TRADES_SHOWN)
        self.assertNotIn("orderId", json.dumps(trades["last_trades"]))

    def test_a_non_array_is_not_parsed(self):
        out = probe.analyze_trades(json.dumps({"code": -1}))
        self.assertFalse(out["parsed"])
        self.assertTrue(probe.verdict({}, out).startswith("UNKNOWN"))


class ReadOnly(unittest.TestCase):
    def test_the_probe_can_only_read(self):
        source = Path(probe.__file__).read_text(encoding="utf-8")
        for forbidden in ("POST", "DELETE", "PUT", "order/test", "/api/v3/order", "newOrderRespType", "withdraw"):
            self.assertNotIn(forbidden, source, forbidden)
        self.assertIn("testnet.binance.vision", probe.r6.HOST)
        for path in ("/api/v3/time", "/api/v3/account", "/api/v3/myTrades"):
            self.assertIn(path, source)


if __name__ == "__main__":
    unittest.main()
