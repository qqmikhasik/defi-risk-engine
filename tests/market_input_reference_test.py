"""FR-DATA-01, FR-RISK-01. Состояния двух протоколов и состав февральского адаптера."""
import csv
import hashlib
import json
from pathlib import Path
import sys

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tools"))
from aave_source import read_position
from market_stream import BlockStream, Header
from protocol_oracle_history import words
from protocol_snapshot import address


def load(relative, digest):
    content = (ROOT / "data" / relative).read_bytes()
    if hashlib.sha256(content).hexdigest() != digest:
        raise ValueError(f"Неверная контрольная сумма {relative}")
    return json.loads(content)


def from_archive(raw):
    answers = {(m, json.dumps(p, sort_keys=True)): v for m, p, v in raw["responses"]}
    class Replay:
        def read(self, method, params):
            return answers[method, json.dumps(params, sort_keys=True)]
    return read_position(Replay(), raw["header"], raw["pt"], raw["account"])


def verify():
    sample = load("protocol_morpho/market-inputs-reference-v1.json",
                  "6e848f47624f7d60d5f72931c88dacbf89420598472e9ab2856701c507944f87")
    aave = load("protocol_aave/market-inputs-26392161.json",
                "44aee700f1bafe64eb712d005010e2c628366b58f74605fbe331ffe0b701f247")
    a = from_archive(aave)
    ref = sample["aave"]
    assert a["number"] == ref["block"] and a["hash"] == ref["hash"]
    def decode(key, count):
        return words(ref["answers"][key]["result"], count)
    assert a["liquidity_index_ray"] == decode("collateral_reserve", 15)[1]
    assert a["variable_borrow_index_ray"] == decode("debt_reserve", 15)[3]
    assert a["emode_category"] == decode("category", 1)[0] == 27
    assert a["emode_collateral_bitmap"] == decode("bitmap", 1)[0]
    assert [a["emode_ltv_bps"], a["emode_lt_bps"], a["emode_bonus_bps"]] == decode("emode", 3)
    assert a["lt_bps"] == a["emode_lt_bps"] and a["bonus_bps"] == a["emode_bonus_bps"]

    feb = load("protocol_aave/oracle-source-24200000.json",
               "4859fcd8cc0e141c65f0c231aa0b8370594a39aecd2dac3f0c45c740cab1f225")
    row = from_archive(feb)
    assert row["adapter"] == "0x4e89f87f24c13819bbddb56f99b38746c91677d8"
    assert row["stable"] == "0x260326c220e469358846b187ee53328303efe19c"
    assert row["chainlink_proxy"] == "0x3e7d1eab13ad0104d2750b8863b489d65364e32d"
    assert row["chainlink_aggregator"] == "0x0d5f4aadf3fde31bbb55db5f42c080f18ad54df5"
    assert row["pt_price"] == 99432978 and row["stable_price"] == 99875081

    ref = sample["morpho"]
    first = json.loads((ROOT / "data/protocol_morpho/snapshots.jsonl").read_text().splitlines()[0])
    assert (first["block_number"], first["block_hash"]) == (ref["block"], ref["hash"])
    params = decode("params", 5)
    assert [first[k] for k in ("loan_token", "collateral_token", "oracle", "irm")] == list(map(address, params[:4]))
    assert int(first["lltv_wad"]) == params[4]
    _, shares, collateral = decode("position", 3)
    assert [int(first["borrow_shares"]), int(first["collateral"])] == [shares, collateral]
    state = decode("state", 6)
    assert [int(first[k]) for k in ("total_borrow_assets", "total_borrow_shares", "last_update")] == state[2:5]
    assert int(first["borrow_rate_wad"]) == decode("borrow_rate", 1)[0]
    assert int(first["oracle_price"]) == decode("price", 1)[0]
    chain_rate = decode("pendle_state", 9)[-1]
    with (ROOT / "bench/risk_model_pt_susde_31jul2025.csv").open(encoding="utf-8-sig") as file:
        trades = [r for r in csv.DictReader(file) if int(r["block"]) <= ref["block"]]
    assert chain_rate == int(trades[-1]["last_ln_implied_rate_wad"])

    class PendleCall:
        def read(self, method, params):
            raw = ref["answers"]["pendle_state"]
            assert method == "eth_call" and params == [dict(to=raw["to"], data=raw["data"]),
                                                      dict(blockHash=ref["hash"], requireCanonical=True)]
            return raw["result"]

    h = Header(ref["block"], ref["hash"], first["parent_hash"], first["timestamp"])
    assert int(BlockStream._log_implied_rate(PendleCall(), first["pendle_market"], h)) == chain_rate


if __name__ == "__main__":
    verify()
