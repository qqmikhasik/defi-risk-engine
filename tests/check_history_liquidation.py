#!/usr/bin/env python3
"""Ликвидация виртуальной позиции после пересчёта цены в backtest (FR-POS-06)."""

from contextlib import closing
import gzip
import hashlib
import json
from pathlib import Path
import sqlite3
import subprocess
import sys
import tempfile

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "tools"))
from control_dataset import MARKET, PRICE_SCALE, UNIT, WAD, make_dataset


VERSION = "virtual-liquidation-v1"
LIQUIDATION_BLOCK = 101
SHOCKED_PRICE = 85 * PRICE_SCALE // 100
LLTV = 915 * WAD // 1000


def create_scenario(directory):
    dataset = directory / f"{VERSION}.sqlite"
    make_dataset(dataset)
    with closing(sqlite3.connect(dataset)) as db, db:
        shocked_hash, = db.execute("SELECT hash FROM blocks WHERE number=?",
                                   (LIQUIDATION_BLOCK,)).fetchone()
        db.execute("UPDATE metadata SET value=? WHERE key='version'", (VERSION,))
        db.execute("UPDATE observations SET oracle=?, base_price=? WHERE hash=?",
                   (str(SHOCKED_PRICE), str(SHOCKED_PRICE), shocked_hash))
        assert db.execute("SELECT count(*) FROM logs WHERE liquidated != '0'").fetchone() == (0,)
    digest = hashlib.sha256(dataset.read_bytes()).hexdigest()
    manifest = directory / f"{VERSION}.manifest"
    manifest.write_text(f"schema=1\nversion={VERSION}\nfile={dataset.name}\nsha256={digest}\n",
                        encoding="ascii")
    config = directory / "liquidation.conf"
    config.write_text(f"mode=backtest\nmarket={MARKET}\ncapital=1000\ndepeg=0.05\n"
                      f"dataset={manifest.name}\n", encoding="ascii")
    return config


def verify_liquidation(binary, directory):
    config = create_scenario(directory)
    run = subprocess.run([binary, "--config", config.name], cwd=directory, capture_output=True,
                         check=True, encoding="utf-8", timeout=20)
    journal = gzip.decompress((directory / "decisions.jsonl.gz").read_bytes())
    header, *rows = [json.loads(line) for line in journal.splitlines()]
    opened = header["initial_position"]
    collateral = int(opened["collateral_pt"])
    debt = int(opened["debt_usdc"])
    assert collateral == 5000 * UNIT and debt == 4000 * UNIT
    assert debt <= collateral * LLTV // WAD
    assert debt > (collateral * SHOCKED_PRICE // PRICE_SCALE) * LLTV // WAD

    liquidations = [(row, operation) for row in rows for operation in row["operations"]
                    if operation["kind"] == "liquidation"]
    (row, liquidation), = liquidations
    assert row["block"]["number"] == LIQUIDATION_BLOCK
    assert row["observed_oracle_price"] == str(SHOCKED_PRICE)
    assert row["decision"] is None
    assert liquidation["before"] == opened
    assert liquidation["after"] == row["position"]
    incentive = min(115 * WAD // 100, WAD**2 // (WAD - 3 * (WAD - LLTV) // 10))
    seized = min(collateral, (debt * incentive // WAD) * PRICE_SCALE // SHOCKED_PRICE)
    assert int(row["position"]["collateral_pt"]) == collateral - seized
    assert row["position"]["debt_usdc"] == "0"
    assert row["position"]["open"] is False
    assert all(value == "0" for value in liquidation["costs"].values())

    later = [item for item in rows if item["block"]["number"] > LIQUIDATION_BLOCK]
    assert later
    assert all(item["decision"] is None and item["position"] == row["position"] for item in later)
    report = json.loads(run.stdout.splitlines()[-1])
    assert report["liquidations"] == 1
    assert report["rebalances"] == 0


if __name__ == "__main__":
    with tempfile.TemporaryDirectory() as name:
        verify_liquidation(str(Path(sys.argv[1]).resolve()), Path(name))
