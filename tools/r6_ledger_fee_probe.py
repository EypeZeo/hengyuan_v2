#!/usr/bin/env python3
"""Which asset does the Binance Spot Testnet charge a BTCUSDT fill's commission in -- and does the account answer carry it the way the ledger needs?

Why it exists: the spot ledger (LEDGER-01) posts a fill's commission as a balance change of the asset it was paid in, and the reconcile gate compares the
ledger with the account snapshot. The preflight harness declares only BTC and USDT to the account reader, plus BNB when HY_SPOT_LEDGER=1. If the Testnet
charges commission in BNB, BNB must be in that scope (it is); if it charges only in the received asset, the BNB entry is harmless; if it charges in some
OTHER asset, the gate would close on it. Nothing in the repository has seen a real Testnet fill's commission yet -- this probe reads it.

What it does (GET only, testnet.binance.vision only, writes no file):
  [1] GET /api/v3/time          -> the clock offset for the signed requests
  [2] GET /api/v3/account       -> the commission-rate block, and the shape of the BNB entry (present? strings? up to 8 decimals?)
  [3] GET /api/v3/myTrades      -> the last N BTCUSDT trades: commissionAsset and commission, tallied

What it never prints: the API key, the secret, a signature, the uid, any balance amount, any order id, any URL. It prints field names and JSON types,
counts, digit counts, public ticker names, the account's commission RATES, and for the last few trades the side, the commission asset and the commission
amount (a fee, not a balance).

Credentials: the same names as tools/r6_account_shape_probe.py, from the environment or the file named by --env-file (default ./.env):
    HENGYUAN_OPERATOR_TESTNET_API_KEY / HENGYUAN_OPERATOR_TESTNET_API_SECRET
    HENGYUAN_BINANCE_TESTNET_API_KEY  / HENGYUAN_BINANCE_TESTNET_SECRET
The key needs only USER_DATA (it reads the account and the account's own trades). No TRADE permission is needed and none is used.

Run (PowerShell, from the repository root), after the account has at least one BTCUSDT fill (for example from a --scope-run Testnet run):
    python tools/r6_ledger_fee_probe.py --env-file .env
The last block of the output is a small JSON object that is safe to paste into the chat. Python 3.8+, standard library only.
An AI session never runs this with real credentials (CLAUDE.md); the owner does.
"""
import argparse
import json
import os
import sys
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import r6_account_shape_probe as shape  # noqa: E402  (same directory: tools/)
import r6_testnet_probe as r6  # noqa: E402

SYMBOL = "BTCUSDT"
COVERED = ("BTC", "USDT", "BNB")  # the assets the harness's account scope keeps with HY_SPOT_LEDGER=1
LAST_TRADES_SHOWN = 5
RATE_FIELDS = ("maker", "taker", "buyer", "seller")


def analyze_account(text):
    """The commission-rate block and the shape of the BNB entry, from the body of GET /api/v3/account."""
    doc = r6.parse_json(text)
    out = {}
    if not isinstance(doc, dict):
        return {"parsed": False}
    out["parsed"] = True
    rates = doc.get("commissionRates")
    if isinstance(rates, dict):
        out["commissionRates"] = {k: rates.get(k) for k in RATE_FIELDS if isinstance(rates.get(k), str)}
    else:
        out["commissionRates"] = "missing" if "commissionRates" not in doc else shape.type_name(rates)
    balances = doc.get("balances")
    if not isinstance(balances, list):
        out["balances"] = "missing" if "balances" not in doc else shape.type_name(balances)
        return out
    entry = None
    for candidate in balances:
        if isinstance(candidate, dict) and candidate.get("asset") == "BNB":
            entry = candidate
            break
    if entry is None:
        out["bnb_entry"] = {"present": False}
        return out
    info = {"present": True, "keys": sorted(entry.keys())}
    for field in ("free", "locked"):
        value = entry.get(field)
        if not isinstance(value, str):
            info[field] = {"type": shape.type_name(value)}
            continue
        ticks, reason = shape.ticks_of(value)
        digits = shape.digits_of(value)
        info[field] = {"type": "string", "int_digits": digits[0], "frac_digits": digits[1],
                       "native_parser_accepts": reason is None, "refusal": reason}
    out["bnb_entry"] = info
    return out


def analyze_trades(text):
    """What the last trades paid their commission in, from the body of GET /api/v3/myTrades."""
    doc = r6.parse_json(text)
    if not isinstance(doc, list):
        return {"parsed": False, "type": shape.type_name(doc)}
    tally = {}
    refusals = {}
    key_sets = {}
    rows = []
    for trade in doc:
        if not isinstance(trade, dict):
            refusals["trade_not_an_object"] = refusals.get("trade_not_an_object", 0) + 1
            continue
        sig = ",".join(sorted(trade.keys()))
        key_sets[sig] = key_sets.get(sig, 0) + 1
        asset = trade.get("commissionAsset")
        amount = trade.get("commission")
        if not isinstance(asset, str) or not isinstance(amount, str):
            refusals["commission_fields_missing_or_not_strings"] = refusals.get("commission_fields_missing_or_not_strings", 0) + 1
            continue
        name = shape.shown_name(asset)
        tally[name] = tally.get(name, 0) + 1
        _ticks, reason = shape.ticks_of(amount)
        if reason is not None:
            refusals[name + ":" + reason] = refusals.get(name + ":" + reason, 0) + 1
        rows.append({"side": "BUY" if trade.get("isBuyer") is True else "SELL" if trade.get("isBuyer") is False else "?",
                     "commissionAsset": name, "commission": amount,
                     "maker": trade.get("isMaker") if isinstance(trade.get("isMaker"), bool) else None})
    uncovered = sorted(name for name in tally if name not in COVERED)
    return {"parsed": True, "trades": len(doc), "commission_asset_tally": tally, "uncovered_assets": uncovered,
            "refusals": refusals, "key_sets": key_sets, "last_trades": rows[-LAST_TRADES_SHOWN:]}


def verdict(account, trades):
    """One sentence for the owner, from the two analyses."""
    if not trades.get("parsed"):
        return "UNKNOWN: GET /api/v3/myTrades did not answer a JSON array."
    if trades["trades"] == 0:
        return "NO TRADES YET: the account has no %s fill, so the commission asset is unknown. Run a Testnet fill (--scope-run) and run this again." % SYMBOL
    if trades["uncovered_assets"]:
        return ("NOT COVERED: commission was paid in %s, which the account scope does not keep -- the reconcile gate would close on it."
                % ", ".join(trades["uncovered_assets"]))
    if trades["refusals"]:
        return "CHECK: a commission amount or field would be refused by the native parser: %s" % json.dumps(trades["refusals"], sort_keys=True)
    paid_bnb = trades["commission_asset_tally"].get("BNB", 0)
    entry = account.get("bnb_entry", {}) if isinstance(account, dict) else {}
    if paid_bnb:
        if not entry.get("present"):
            return "BNB IS CHARGED BUT THE ACCOUNT ANSWER HAS NO BNB ENTRY: the ledger would move BNB and the snapshot could not show it."
        return "BNB IS CHARGED (%d of %d trades): the scope must carry BNB -- it does with HY_SPOT_LEDGER=1." % (paid_bnb, trades["trades"])
    return "OK: every commission in the last %d trades was paid in BTC or USDT (the received asset); the BNB entry in the scope is harmless." % trades["trades"]


def main():
    parser = argparse.ArgumentParser(description="Which asset the Testnet charges BTCUSDT commission in (see the module docstring).")
    parser.add_argument("--env-file", default=".env", help="file with either pair of Testnet credential names (default ./.env)")
    parser.add_argument("--timeout", type=float, default=15.0, help="seconds per request (default 15)")
    parser.add_argument("--limit", type=int, default=20, help="how many of the latest %s trades to read, 1..1000 (default 20)" % SYMBOL)
    args = parser.parse_args()
    if not 1 <= args.limit <= 1000:
        print("error: --limit must be between 1 and 1000", file=sys.stderr)
        return 2

    key, secret, pair = shape.credentials(args.env_file)
    if not key or not secret:
        print("error: neither credential pair is set (environment, or %s); names looked for: %s"
              % (args.env_file, " | ".join(k + " + " + s for k, s in shape.NAME_PAIRS)), file=sys.stderr)
        return 2

    probe = r6.Probe(key, secret, args.timeout)
    print("== Testnet ledger fee probe (read-only, GET only; no key, secret, signature, uid, balance amount or order id is printed) ==")
    print("credential names used: %s" % pair)

    t0 = int(time.time() * 1000)
    status, text = probe.public("/api/v3/time")
    t1 = int(time.time() * 1000)
    body = r6.parse_json(text) if status == 200 else None
    if not isinstance(body, dict) or "serverTime" not in body:
        print("[1] GET /api/v3/time -> %s %s" % ("HTTP %d" % status if status else "transport error", text[:120] if status else text))
        return 1
    probe.offset_ms = int(body["serverTime"]) - (t0 + t1) // 2
    print("[1] GET /api/v3/time -> HTTP 200; clock offset %+d ms" % probe.offset_ms)

    status, text = probe.signed("/api/v3/account", {})
    if status != 200:
        code, msg = r6.error_fields(text) if status else (None, text)
        print("[2] GET /api/v3/account -> %s code=%s msg=%r" % ("HTTP %d" % status if status else "transport error", code, msg))
        return 1
    print("[2] GET /api/v3/account -> HTTP 200")
    account = analyze_account(text)

    status, text = probe.signed("/api/v3/myTrades", {"symbol": SYMBOL, "limit": args.limit})
    if status != 200:
        code, msg = r6.error_fields(text) if status else (None, text)
        print("[3] GET /api/v3/myTrades -> %s code=%s msg=%r" % ("HTTP %d" % status if status else "transport error", code, msg))
        return 1
    print("[3] GET /api/v3/myTrades?symbol=%s&limit=%d -> HTTP 200" % (SYMBOL, args.limit))
    trades = analyze_trades(text)

    result = {"host": r6.HOST, "symbol": SYMBOL, "account": account, "trades": trades}
    print()
    print("== result (safe to paste: no key, no secret, no signature, no uid, no balance amount, no order id) ==")
    print(json.dumps(result, indent=2, sort_keys=True))
    print()
    print("VERDICT: " + verdict(account, trades))
    return 0


if __name__ == "__main__":
    sys.exit(main())
