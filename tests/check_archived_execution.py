"""FR-EXEC-02/К1. Контрольный приказ исполняется по архивным данным блока 22494433."""
import gzip
import hashlib
import json
from pathlib import Path
import sqlite3
import subprocess
import sys
from tempfile import TemporaryDirectory

from check_archived_opening import ROOT, SCHEMA, TARGET, UNIT, WAD, archived_quotes
from archive_opening import REBALANCE_BLOCK


def build(directory, raw):
    state = raw["snapshot"]
    block = raw["block"]
    version = "archived-increase-22494433-v1"
    path = directory / "execution.sqlite"
    ancestors = raw["ancestors"]
    blocks = [(row["hash"], int(row["number"], 16), row["parentHash"], int(row["timestamp"], 16))
              for row in ancestors]
    blocks.append((block, state["block_number"], state["parent_hash"], state["timestamp"]))
    assert all(after[2] == before[0] and after[1] == before[1]+1 for before, after in zip(blocks, blocks[1:]))
    gas_num = raw["gas_used"] * raw["gas_price_wei"] * raw["feeds"]["eth"][1] * UNIT
    gas_den = WAD * raw["feeds"]["usdc"][1]
    gas = (gas_num + gas_den - 1) // gas_den
    with sqlite3.connect(path) as db:
        db.executescript(SCHEMA)
        # Положение виртуального счёта и сигнал на двух первых блоках заданы тестом.
        metadata = dict(schema="1", version=version, market="controlled-decision-archived-fill", network="ethereum",
                        provenance="synthetic", order="historical", start_block=str(blocks[0][1]),
                        maturity=str(state["expiry"]), collateral_decimals="18", loan_decimals="6",
                        oracle_kind="synthetic-linear", oracle_address="scenario")
        db.executemany("INSERT INTO metadata VALUES (?,?)", metadata.items())
        db.executemany("INSERT INTO blocks VALUES (?,?,?,?)", blocks)
        prices = (10**24, 146666667 * 10**16, int(state["oracle_price"]))
        for i, ((hash_, _, _, _), price) in enumerate(zip(blocks, prices), 1):
            db.execute("INSERT INTO delivery(sequence,hash,kind) VALUES(?,?,'end_block')", (i, hash_))
            db.execute("INSERT INTO observations VALUES(?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?)",
                       (hash_, str(price), str(price), "0", state["lltv_wad"], 0., 0., 0, .1, 0.,
                        "0", str(gas if hash_ == block else 0), "0", "0", "1", "1"))
        db.execute("ALTER TABLE quotes ADD COLUMN pool_fee_usdc TEXT")
        db.execute("ALTER TABLE quotes ADD COLUMN slippage_usdc TEXT")
        db.executemany("INSERT INTO quotes VALUES(?,?,?,?,NULL,0,?,?)",
                       [(blocks[0][0], "usdc_to_base", str(100 * UNIT), str(100 * WAD), "0", "0"),
                        (blocks[0][0], "base_to_pt", str(100 * WAD), str(100 * WAD), "0", "0")])
        for leg, amount, output, fee, slippage in archived_quotes(raw, raw["rebalance_quotes"]):
            db.execute("INSERT INTO quotes VALUES(?,?,?,?,NULL,0,?,?)",
                       (block, leg, str(amount), str(output), str(fee), str(slippage)))
    digest = hashlib.sha256(path.read_bytes()).hexdigest()
    manifest = directory / "execution.manifest"
    manifest.write_text(f"schema=1\nversion={version}\nfile={path.name}\nsha256={digest}\n", encoding="ascii")
    config = directory / "execution.conf"
    config.write_text(f"mode=backtest\nmarket=controlled-decision-archived-fill\ncapital=40\ntarget={TARGET}\n"
                      f"depeg=.01\ndataset={manifest.name}\njournal=execution.jsonl.gz\n", encoding="ascii")
    return config


def check(binary, directory):
    raw = json.loads((ROOT / "data/protocol_morpho/increase-22494433.json").read_text(encoding="utf-8"))
    assert raw["block"] == raw["snapshot"]["block_hash"] == REBALANCE_BLOCK
    assert raw["prior_position"][1] > 0 and raw["prior_position"][2] > 0
    cfg = build(directory, raw)
    result = subprocess.run([binary, "--config", cfg], cwd=directory, check=True, capture_output=True,
                            encoding="utf-8", timeout=30)
    _, start, decision, fill = [json.loads(line) for line in gzip.decompress(
        (directory / "execution.jsonl.gz").read_bytes()).splitlines()]
    order = decision["created_order"]
    assert start["created_order"] is None and order["action"] == "increase_leverage"
    assert decision["block"]["number"] == 22494432 and order["debt_amount_usdc"] == "70000000"
    assert fill["block"]["number"] == 22494433 and fill["block"]["hash"] == REBALANCE_BLOCK
    operation, = fill["operations"]
    assert operation["kind"] == "executed" and operation["order"] == order
    assert operation["costs"] == {"protocol_fee_usdc": "149788", "gas_usdc": "3706652", "slippage_usdc": "32"}
    assert int(operation["after"]["debt_usdc"]) - int(operation["before"]["debt_usdc"]) == 70 * UNIT
    assert operation["quote"]["pt_amount"] == str(raw["rebalance_quotes"][0]["pendle"][0])
    assert operation["quote"]["usdc_amount"] == "66293348"
    assert json.loads(result.stdout.splitlines()[-1])["costs"] == operation["costs"]
    print(json.dumps(dict(block=fill["block"], operation=operation), ensure_ascii=False))


if __name__ == "__main__":
    with TemporaryDirectory() as directory:
        check(str(Path(sys.argv[1]).resolve()), Path(directory))
