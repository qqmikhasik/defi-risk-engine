#!/usr/bin/env python3
"""FR-EXEC-03/К2 и FR-OUT-04/К1. Обе пары, история скидки и независимый отчёт."""

from contextlib import closing
from fractions import Fraction
import hashlib
import json
from pathlib import Path
import sqlite3
import subprocess
import sys
import tempfile

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "tools"))
from check_report import calculate_report, parse_journal, verify
from control_dataset import MARKET, UNIT, make_dataset


OPENING_PT = 2000 * UNIT
OPENING_DEBT = 1000 * UNIT
PRIOR_POOL = 1500 * UNIT
PRIOR_ORACLE = 1650 * UNIT
CURRENT_ORACLE = 1350 * UNIT
EXECUTION_BLOCK = 102
PROTOCOL_FEE = 3 * UNIT
GAS = 2 * UNIT
SLIPPAGE = 4 * UNIT


def create_fixture(directory, missing_leg, prior_pool, has_prior):
    version = f"discount-v2-{missing_leg}-{prior_pool}-{'known' if has_prior else 'missing'}"
    database = directory / f"{version}.sqlite"
    make_dataset(database)
    with closing(sqlite3.connect(database)) as db, db:
        hashes = dict(db.execute("SELECT number,hash FROM blocks WHERE number IN (101,102,103)"))
        db.execute("UPDATE metadata SET value=? WHERE key='version'", (version,))
        db.execute("UPDATE observations SET redemption_num='2'")
        db.execute("UPDATE observations SET fee=?,gas=?,slippage=? WHERE hash=?",
                   (str(PROTOCOL_FEE), str(GAS), str(SLIPPAGE), hashes[EXECUTION_BLOCK]))
        db.executemany("INSERT INTO quotes VALUES (?,?,?,?,?,?)", [
            (hashes[101], missing_leg, str(OPENING_PT), str(prior_pool),
             str(PRIOR_ORACLE) if has_prior else None, 0),
            (hashes[101], "base_to_usdc", str(2 * OPENING_PT), str(OPENING_DEBT), None, 0),
            (hashes[EXECUTION_BLOCK], missing_leg, str(OPENING_PT), None, str(CURRENT_ORACLE), 1),
            # Даже более выгодная котировка на 103 не известна к исполнению на 102.
            (hashes[103], missing_leg, str(OPENING_PT), str(5 * OPENING_PT), str(OPENING_PT), 0),
        ])
        db.execute("DELETE FROM delivery WHERE hash IN (SELECT hash FROM blocks WHERE number>102)")
    digest = hashlib.sha256(database.read_bytes()).hexdigest()
    manifest = directory / f"{version}.manifest"
    manifest.write_text(f"schema=1\nversion={version}\nfile={database.name}\nsha256={digest}\n",
                        encoding="ascii")
    config = directory / "discount.conf"
    config.write_text(f"mode=backtest\nmarket={MARKET}\ncapital=1000\ntarget=.5\ndepeg=.05\n"
                      f"dataset={manifest.name}\n", encoding="ascii")
    return config


def check_report_with_discount(binary, directory, missing_leg, prior_pool, has_prior):
    config = create_fixture(directory, missing_leg, prior_pool, has_prior)
    run = subprocess.run([binary, "--config", config.name], cwd=directory, capture_output=True,
                         check=True, encoding="utf-8", timeout=25)
    report = json.loads(run.stdout.splitlines()[-1])
    header, entries = parse_journal(directory / "decisions.jsonl.gz")
    verify(calculate_report(header, entries), report)

    orders = [(row, op) for row in entries for op in row["operations"]
              if op.get("order") and op["order"]["decision_block"]["number"] == 101]
    (execution, trade), = orders
    assert execution["block"]["number"] == EXECUTION_BLOCK and trade["order"]["action"] == "close"
    if not has_prior:
        assert trade["kind"] == "cancelled" and trade["before"] == trade["after"]
        assert all(int(value) == 0 for value in trade["costs"].values())
        assert not report["fallbacks"]
        return

    discount = Fraction(max(0, PRIOR_ORACLE - prior_pool), PRIOR_ORACLE)
    recovered_usdc = int(CURRENT_ORACLE * (1 - discount))
    leg, = report["fallbacks"]
    exchange = leg["exchange"]
    assert leg["block"]["number"] == EXECUTION_BLOCK
    assert exchange["leg"] == missing_leg
    assert exchange["prior_block"]["number"] == 101
    assert int(exchange["amount_in"]) == OPENING_PT
    assert int(exchange["prior_pool_amount_out"]) == prior_pool
    assert int(exchange["prior_oracle_amount_out"]) == PRIOR_ORACLE
    assert Fraction(int(exchange["discount_numerator"]), int(exchange["discount_denominator"])) == discount
    assert int(exchange["oracle_amount_out"]) == CURRENT_ORACLE
    assert int(leg["usdc_amount"]) == int(exchange["amount_out"]) == recovered_usdc
    assert trade["kind"] == "executed"
    assert execution["block"] == leg["block"]
    assert trade["order"]["action"] == "close" and trade["order"]["decision_block"]["number"] == 101
    assert trade["quote"]["fallbacks"] == [exchange]
    assert report["costs"] == {"protocol_fee_usdc": str(PROTOCOL_FEE), "gas_usdc": str(GAS),
                               "slippage_usdc": str(SLIPPAGE)}
    assert int(report["final_equity_usdc"]) == recovered_usdc - OPENING_DEBT - PROTOCOL_FEE - GAS


if __name__ == "__main__":
    for missing_leg in ("pt_to_base", "base_to_usdc"):
        for prior, available in ((PRIOR_POOL, True), (PRIOR_ORACLE, True),
                                 (PRIOR_ORACLE + 10, True), (PRIOR_POOL, False)):
            with tempfile.TemporaryDirectory() as path:
                check_report_with_discount(Path(sys.argv[1]).resolve(), Path(path),
                                           missing_leg, prior, available)
