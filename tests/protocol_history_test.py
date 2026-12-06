"""FR-POS-01/К1. Независимый пересчёт десяти исторических позиций через целые Python."""
import hashlib
import json
from pathlib import Path
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[1]
DATA = ROOT / "data/protocol_morpho/snapshots.jsonl"
VERSION_1 = "450b87c35bdf9b09e53b071f324e43e03946cd4703caa5bf9aea6031e419d83d"
FIELDS = ("total_borrow_assets", "total_borrow_shares", "borrow_rate_wad",
          "last_update", "timestamp", "borrow_shares", "collateral", "oracle_price", "lltv_wad")
WAD = 10**18


def reference(row):
    assets, shares, rate, last, now, position, collateral, price, lltv = map(int, (row[k] for k in FIELDS))
    x = rate * (now - last)
    square = x * x // (2 * WAD)
    growth = x + square + square * x // (3 * WAD)
    total = assets + assets * growth // WAD
    # -floor(-n/d) реализует округление вверх, без поправки к числителю из MathLib.
    debt = -(-(position * (total + 1)) // (shares + 10**6))
    value = collateral * price // 10**36
    limit = value * lltv // WAD
    return [debt, value, limit, int(debt > limit)]


def verify(probe):
    raw = DATA.read_bytes()
    if hashlib.sha256(raw).hexdigest() != VERSION_1:
        raise ValueError("изменён набор v1; требуется проверка и новый номер версии")
    previous = None
    rows = [json.loads(line) for line in raw.splitlines()]
    if len(rows) != 10:
        raise ValueError("ожидаются 10 исторических блоков")
    for row in rows:
        if previous and (row["parent_hash"] != previous["block_hash"] or
                         row["block_number"] != previous["block_number"] + 1):
            raise ValueError("нарушена последовательность блоков")
        result = subprocess.check_output([probe, *(str(row[k]) for k in FIELDS)], text=True)
        if list(map(int, result.split())) != reference(row):
            raise ValueError(f"не совпала позиция на блоке {row['block_number']}")
        previous = row
    print(f"{len(rows)}/{len(rows)} блоков Morpho совпали в минимальных единицах USDC")


if __name__ == "__main__":
    verify(sys.argv[1])
