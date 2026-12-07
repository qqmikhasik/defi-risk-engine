"""FR-DATA-01. Прямые вызовы второго архива для позиции, индексов и ставки Pendle."""
import argparse
import json
from pathlib import Path

from aave_source import POOL, USDC
from market_stream import READ_PENDLE_STATE
from protocol_oracle_history import calldata, words
from protocol_snapshot import MORPHO, Rpc, address

ROOT = Path(__file__).resolve().parents[1]
AAVE_PT = "0x62c6e813b9589c3631ba0cdb013acdb8544038b7"
ACCOUNT = "0x7460339c10cf19df91f2fb9138f4be69fff85155"
AAVE_BLOCK = 26_392_161
AAVE_HASH = "0xa4ebb5865a5e0aaafc698e061403d5f127bb4188ec1a555a3d985b89f6f4cbe8"


def fetch(rpc):
    morpho = json.loads((ROOT / "data/protocol_morpho/snapshots.jsonl").read_text().splitlines()[0])
    result = {}
    for tag, number, digest in (("morpho", morpho["block_number"], morpho["block_hash"]),
                                ("aave", AAVE_BLOCK, AAVE_HASH)):
        header = rpc.read("eth_getBlockByNumber", [hex(number), False])
        if header["hash"] != digest or int(header["number"], 16) != number:
            raise ValueError("Узел вернул другую каноническую цепочку")
        pin = dict(blockHash=digest, requireCanonical=True)
        answers = {}

        def query(key, target, data, count):
            raw = rpc.read("eth_call", [dict(to=target, data=data), pin])
            answers[key] = dict(to=target, data=data, result=raw)
            return words(raw, count)

        if tag == "morpho":
            mid = int(morpho["market_id"], 16)
            params = query("params", MORPHO, calldata("2c3c9157", mid), 5)
            state = query("state", MORPHO, calldata("5c60e39a", mid), 6)
            query("position", MORPHO, calldata("93c52062", mid, int(morpho["account"], 16)), 3)
            query("borrow_rate", address(params[3]), calldata("8c00bf6b", *params, *state), 1)
            query("price", address(params[2]), "0xa035b1fe", 1)
            query("pendle_state", morpho["pendle_market"], READ_PENDLE_STATE, 9)
        else:
            query("collateral_reserve", POOL, calldata("35ea6a75", int(AAVE_PT, 16)), 15)
            query("debt_reserve", POOL, calldata("35ea6a75", int(USDC, 16)), 15)
            category, = query("category", POOL, calldata("eddf1b79", int(ACCOUNT, 16)), 1)
            query("bitmap", POOL, calldata("b0771dba", category), 1)
            query("emode", POOL, calldata("b286f467", category), 3)
        result[tag] = dict(block=number, hash=digest, answers=answers)
    return result


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--rpc", required=True)
    args = parser.parse_args()
    print(json.dumps(fetch(Rpc(args.rpc)), sort_keys=True, separators=(",", ":")))
