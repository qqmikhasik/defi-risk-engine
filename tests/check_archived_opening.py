"""FR-POS-05/К1,К2. Открытие через обычный CLI с точными котировками одного блока."""
from fractions import Fraction
import gzip
import hashlib
import json
from pathlib import Path
import sqlite3
import subprocess
import sys
from tempfile import TemporaryDirectory

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tools"))
from archive_opening import BLOCK, CAPITAL, MARKET_ID, TARGET, UNIT, WAD
from historical_dataset import BORROW_SCHEMA, ORACLE, PERFORMANCE_SCHEMA, SCHEMA, insert_block


def archived_quotes(raw, quotes):
    """Цена малого обмена включает его комиссию. Отклонение полного объёма даёт проскальзывание."""
    base_price = Fraction(raw["usdc_for_one_base"], WAD)
    for quote in quotes:
        usdc, base = quote["usdc_in"], quote["base_out"]
        pt, sy_minted, sy_fee, _, _ = quote["pendle"]
        fee = (usdc * raw["balancer_fee_wad"] + WAD - 1) // WAD
        lost_usdc = usdc - Fraction(base * UNIT, raw["base_for_one_usdc"])
        yield "usdc_to_base", usdc, base, fee, max(0, int(lost_usdc))
        sy_price = Fraction(base, sy_minted) * base_price
        lost_base = base - Fraction(pt * WAD, raw["pendle_for_one_base"][0])
        yield "base_to_pt", base, pt, int(sy_fee * sy_price), max(0, int(lost_base * base_price))


def build(directory, raw):
    state, oracle = raw["snapshot"], raw["twap"]
    gas = Fraction(raw["gas_used"] * raw["gas_price_wei"] * raw["feeds"]["eth"][1] * UNIT,
                   WAD * raw["feeds"]["usdc"][1])
    gas_cash = -(-gas.numerator // gas.denominator)
    version = "ethereum-opening-22516665-v1"
    path = directory / "opening.sqlite"
    with sqlite3.connect(path) as db:
        db.executescript(SCHEMA + PERFORMANCE_SCHEMA + BORROW_SCHEMA)
        metadata = dict(schema="1", version=version, market=MARKET_ID, network="ethereum",
                        provenance="ethereum_archived_opening_quotes", order="historical",
                        start_block=str(state["block_number"]), maturity=str(state["expiry"]),
                        collateral_decimals="18", loan_decimals="6", calibration_days="1",
                        oracle_kind="pendle_pt_to_asset_twap", oracle_address=ORACLE)
        db.executemany("INSERT INTO metadata VALUES (?,?)", metadata.items())
        insert_block(db, 1, oracle, state, None)
        db.execute("UPDATE observations SET gas=?,fee='0',slippage='0' WHERE hash=?", (str(gas_cash), BLOCK))
        db.execute("DELETE FROM synthetic_quotes")
        db.execute("INSERT INTO morpho_borrow_state VALUES (?,?,?,?,?)",
                   (BLOCK, state["total_borrow_assets"], state["total_borrow_shares"],
                    state["borrow_rate_wad"], state["last_update"]))
        db.execute("ALTER TABLE quotes ADD COLUMN pool_fee_usdc TEXT")
        db.execute("ALTER TABLE quotes ADD COLUMN slippage_usdc TEXT")
        for leg, amount, output, fee, slippage in archived_quotes(raw, raw["opening_quotes"]):
            db.execute("INSERT INTO quotes VALUES(?,?,?,?,NULL,0,?,?)",
                       (BLOCK, leg, str(amount), str(output), str(fee), str(slippage)))
    digest = hashlib.sha256(path.read_bytes()).hexdigest()
    manifest = directory / "opening.manifest"
    manifest.write_text(f"schema=1\nversion={version}\nfile={path.name}\nsha256={digest}\n", encoding="ascii")
    config = directory / "opening.conf"
    config.write_text(f"mode=backtest\nmarket={MARKET_ID}\ncapital={CAPITAL // UNIT}\ntarget={TARGET}\n"
                      f"dataset={manifest.name}\njournal=opening.jsonl.gz\n", encoding="ascii")
    return config


def check(binary, directory):
    raw = json.loads((ROOT / "data/protocol_morpho/opening-22516665.json").read_text(encoding="utf-8"))
    assert raw["prior_position"] == [0, 0, 0] and raw["snapshot"]["block_hash"] == raw["twap"]["block_hash"] == BLOCK
    cfg = build(directory, raw)
    result = subprocess.run([binary, "--config", cfg], cwd=directory, check=True, capture_output=True,
                            encoding="utf-8", timeout=30)
    header, *_ = [json.loads(line) for line in gzip.decompress((directory / "opening.jsonl.gz").read_bytes()).splitlines()]
    costs = header["opening_costs"]
    assert costs == {"gas_usdc": "2450361", "protocol_fee_usdc": "56013272", "slippage_usdc": "7843423"}, costs
    assert json.loads(result.stdout.splitlines()[-1])["costs"] == costs
    position = header["initial_position"]
    assert position["collateral_pt"] == "25258567062764986445719"
    assert abs(int(position["debt_usdc"]) - 14_911_574_736) <= 1  # Округление вверх до долговой доли.
    assert abs(int(position["debt_usdc"]) / int(header["initial_oracle_collateral_usdc"]) - TARGET) <= .001
    print(json.dumps(dict(block=header["start_block"], costs=costs, position=position), ensure_ascii=False))


if __name__ == "__main__":
    with TemporaryDirectory() as directory:
        check(str(Path(sys.argv[1]).resolve()), Path(directory))
