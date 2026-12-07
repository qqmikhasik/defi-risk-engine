"""FR-EXEC-03/К1. Архивные котировки Pendle и одного известного пула reUSD/USDC."""
import argparse
import json
from pathlib import Path
import sys

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tools"))
from protocol_quotes import ROUTER, USDC, call_at
from protocol_snapshot import Rpc, address

HEIGHT = 25_400_000
MARKET = "0x13285bcbc27f92b47b4edb99d744c07b48c977c0"
CURVE = "0xf74c91b36c26543a0aa820bef407a577e5498bf0"
REUSD = "0x5086bf358635b81d8c47c66d1c8b9e567db70c72"
SY = "0x9487bd5a3b16ecb5f3184453e3ee75b800141648"
PT = "0xecfafdc7741323a945a163ed068b5a3c43483957"
YT = "0xa8bd3b21291ace53927b35563fc80615919e63d7"
BLOCK = "0xb4d6d97281983161d8a70a98640a697504c91c0e749cfc7deac4af7b9c3ee4dc"
DATA = ROOT / "data/protocol_morpho/ojo-route-25400000.json"


def verify(rpc):
    head = rpc.read("eth_getBlockByNumber", [hex(HEIGHT), False])
    assert int(head["number"], 16) == HEIGHT and head["hash"] == BLOCK
    tokens = call_at(rpc, BLOCK, MARKET, "2c8ce6bc", [], 3)
    assert list(map(address, tokens)) == [SY, PT, YT]
    coins = [address(call_at(rpc, BLOCK, CURVE, "c6610657", [i], 1)[0]) for i in (0, 1)]
    assert coins == [REUSD, USDC]
    assert [call_at(rpc, BLOCK, token, "313ce567", [], 1)[0] for token in (PT, REUSD, USDC)] == [6, 18, 6]
    usdc, pt = 10**6, 10**6
    base_out, *_ = call_at(rpc, BLOCK, ROUTER, "31562d05", [int(MARKET, 16), pt, int(REUSD, 16)], 5)
    usdc_out, = call_at(rpc, BLOCK, CURVE, "5e0d443f", [0, 1, base_out], 1)
    base_in, = call_at(rpc, BLOCK, CURVE, "5e0d443f", [1, 0, usdc], 1)
    pt_out, *_ = call_at(rpc, BLOCK, ROUTER, "26e44ccf", [int(MARKET, 16), int(REUSD, 16), base_in], 5)
    return dict(pt_in=pt, reusd_out=base_out, usdc_out=usdc_out, usdc_in=usdc, reusd_in=base_in, pt_out=pt_out)


class Archive:
    def __init__(self, rows=None, url=None):
        self.rows = {} if rows is None else {json.dumps([m,p], sort_keys=True): v for m,p,v in rows}
        self.rpc = Rpc(url) if url else None

    def read(self, method, params):
        key = json.dumps([method, params], sort_keys=True)
        if self.rpc:
            result = self.rpc.read(method, params)
            if method == "eth_getBlockByNumber":
                result = {k:result[k] for k in ("hash", "number", "timestamp", "parentHash")}
            self.rows[key] = result
        return self.rows[key]


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--capture", nargs=2, metavar=("RPC_1", "RPC_2"))
    args = parser.parse_args()
    if args.capture:
        nodes = [Archive(url=url) for url in args.capture]
        a, b = [verify(node) for node in nodes]
        assert a == b and nodes[0].rows == nodes[1].rows
        rows = [[*json.loads(k), v] for k, v in sorted(nodes[0].rows.items())]
        DATA.write_text(json.dumps(dict(height=HEIGHT, expected=a, answers=rows), indent=2) + "\n")
    raw = json.loads(DATA.read_text())
    assert verify(Archive(raw["answers"])) == raw["expected"]
    print(json.dumps(raw["expected"]))
