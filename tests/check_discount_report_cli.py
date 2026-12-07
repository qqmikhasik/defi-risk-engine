#!/usr/bin/env python3
"""FR-OUT-04/К1. Независимый пересчёт отчёта со скидкой при выходе."""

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


VERSION = "discounted-exit-v1"
OPENING_PT = 2000 * UNIT
OPENING_DEBT = 1000 * UNIT
PRIOR_POOL = 1500 * UNIT
PRIOR_ORACLE = 1650 * UNIT
CURRENT_ORACLE = 1350 * UNIT
EXECUTION_BLOCK = 102
PROTOCOL_FEE = 3 * UNIT
GAS = 2 * UNIT
SLIPPAGE = 4 * UNIT


def create_fixture(directory):
    database = directory / f"{VERSION}.sqlite"
    make_dataset(database)
    with closing(sqlite3.connect(database)) as db, db:
        hashes = dict(db.execute("SELECT number,hash FROM blocks WHERE number IN (101,102)"))
        db.execute("UPDATE metadata SET value=? WHERE key='version'", (VERSION,))
        db.execute("UPDATE observations SET redemption_num='2'")
        db.execute("UPDATE observations SET fee=?,gas=?,slippage=? WHERE hash=?",
                   (str(PROTOCOL_FEE), str(GAS), str(SLIPPAGE), hashes[EXECUTION_BLOCK]))
        db.executemany("INSERT INTO quotes VALUES (?,'base_to_usdc',?,?,?,?)", [
            (hashes[101], str(OPENING_PT), str(PRIOR_POOL), str(PRIOR_ORACLE), 0),
            # На блоке решения удержание оценивается по отдельной котировке выкупа.
            (hashes[101], str(2 * OPENING_PT), str(OPENING_DEBT), None, 0),
            (hashes[EXECUTION_BLOCK], str(OPENING_PT), None, str(CURRENT_ORACLE), 1),
        ])
    digest = hashlib.sha256(database.read_bytes()).hexdigest()
    manifest = directory / f"{VERSION}.manifest"
    manifest.write_text(f"schema=1\nversion={VERSION}\nfile={database.name}\nsha256={digest}\n",
                        encoding="ascii")
    config = directory / "discount.conf"
    config.write_text(f"mode=backtest\nmarket={MARKET}\ncapital=1000\ntarget=.5\ndepeg=.05\n"
                      f"dataset={manifest.name}\n", encoding="ascii")
    return config


def check_report_with_discount(binary, directory):
    config = create_fixture(directory)
    run = subprocess.run([binary, "--config", config.name], cwd=directory, capture_output=True,
                         check=True, encoding="utf-8", timeout=25)
    report = json.loads(run.stdout.splitlines()[-1])
    header, entries = parse_journal(directory / "decisions.jsonl.gz")
    verify(calculate_report(header, entries), report)

    discount = Fraction(PRIOR_ORACLE - PRIOR_POOL, PRIOR_ORACLE)
    recovered_usdc = int(CURRENT_ORACLE * (1 - discount))
    assert discount == Fraction(1, 11)
    assert recovered_usdc == 1_227_272_727
    leg, = report["fallbacks"]
    exchange = leg["exchange"]
    assert leg["block"]["number"] == EXECUTION_BLOCK
    assert exchange["leg"] == "base_to_usdc"
    assert exchange["prior_block"]["number"] == 101
    assert Fraction(int(exchange["discount_numerator"]), int(exchange["discount_denominator"])) == discount
    assert int(exchange["oracle_amount_out"]) == CURRENT_ORACLE
    assert int(leg["usdc_amount"]) == int(exchange["amount_out"]) == recovered_usdc
    trades = [(row, op) for row in entries for op in row["operations"] if op["kind"] == "executed"]
    (execution, trade), = trades
    assert execution["block"] == leg["block"]
    assert trade["order"]["action"] == "close" and trade["order"]["decision_block"]["number"] == 101
    assert trade["quote"]["fallbacks"] == [exchange]
    assert report["costs"] == {"protocol_fee_usdc": str(PROTOCOL_FEE), "gas_usdc": str(GAS),
                               "slippage_usdc": str(SLIPPAGE)}
    assert int(report["final_equity_usdc"]) == recovered_usdc - OPENING_DEBT - PROTOCOL_FEE - GAS


if __name__ == "__main__":
    with tempfile.TemporaryDirectory() as path:
        check_report_with_discount(Path(sys.argv[1]).resolve(), Path(path))
