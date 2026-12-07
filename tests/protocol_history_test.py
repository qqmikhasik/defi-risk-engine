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
    virtual_shares = None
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
        if virtual_shares is None:
            virtual_shares = row["borrow_shares"]
        actual = subprocess.check_output(
            [probe, "virtual", *(str(row[k]) for k in FIELDS[:5]), virtual_shares], text=True)
        expected = reference({**row, "borrow_shares": virtual_shares})[0]
        if int(actual) != expected:
            raise ValueError(f"не совпал виртуальный долг в долях на блоке {row['block_number']}")
        previous = row
    print(f"{len(rows)}/{len(rows)} блоков Morpho совпали для сети и виртуальных долей в единицах USDC")



def verify_quotes():
    raw = (DATA.parent / "quotes-v1.jsonl").read_bytes()
    if hashlib.sha256(raw).hexdigest() != "d6d5acbc19f15ea199b8fb7c69600e084bb552e685106be8ed213c2a83025b55":
        raise ValueError("изменён набор котировок v1")
    rows = [json.loads(line) for line in raw.splitlines()]
    positions = [json.loads(line) for line in DATA.read_bytes().splitlines()]
    if len(rows) != len(positions):
        raise ValueError("пропущены котировки")
    for pos, row in zip(positions, rows):
        sell, swap = row["pt_to_base"], row["base_to_usdc"]
        if (row["block_number"] != pos["block_number"] or
                not sell["block_hash"] == swap["block_hash"] == pos["block_hash"] or
                sell["amount_in"] != pos["collateral"] or sell["amount_out"] != swap["amount_in"] or
                sell["token_in"] != pos["collateral_token"] or sell["token_out"] != swap["token_in"] or
                swap["token_out"] != pos["loan_token"] or int(swap["amount_out"]) <= 0):
            raise ValueError(f"несогласованные обмены на блоке {row['block_number']}")
    print(f"{len(rows)}/{len(rows)} исторических маршрутов PT → sUSDe → USDC проверены")



def verify_oracle(probe):
    raw = (DATA.parent / "oracle-v1.jsonl").read_bytes()
    if hashlib.sha256(raw).hexdigest() != "bbbdece3f36723e265551882a286072104b4f484c6fab24e7edf0122a409cde0":
        raise ValueError("изменён набор наблюдений оракула v1")
    rows = [json.loads(line) for line in raw.splitlines()]
    blocks = sorted([*range(22720446, 22720456), *range(22300000, 23200000, 10000)])
    if [row["block_number"] for row in rows] != blocks or len({r["block_hash"] for r in rows}) != 100:
        raise ValueError("состав 100 исторических блоков изменился")
    for row in rows:
        cached = int(row["cache_index"] and row["py_last_block"] == row["block_number"])
        fields = [row["cumulative_before"], row["cumulative_now"], row["twap_seconds"], row["timestamp"],
                  row["expiry"], row["sy_index"], row["py_index_stored"], cached, row["scale"]]
        price = subprocess.check_output([probe, "oracle", *map(str, fields)], text=True).strip()
        if price != row["price"]:
            raise ValueError(f"блок {row['block_number']}: расчёт {price}, оракул {row['price']}")
    print("100/100 цен Pendle совпали с Morpho.price() в целых единицах")


if __name__ == "__main__":
    verify(sys.argv[1])
    verify_quotes()
    verify_oracle(sys.argv[1])
