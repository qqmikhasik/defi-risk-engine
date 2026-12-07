"""FR-POS-05, FR-EXEC-03. Февральский PT Aave, открытие по архивным ответам Ethereum."""
from fractions import Fraction
import gzip
from http.server import ThreadingHTTPServer
import json
from pathlib import Path
import signal
import subprocess
import sys
import tempfile
import threading
import time

from check_aave_paper_archive import Handler, ROOT, identifier
from protocol_oracle_history import calldata, words

FIRST = 24_235_596
PT = "0xe8483517077afa11a9b07f849cee2552f040d7b2"
MARKET = "0xed81f8ba2941c3979de2265c295748a6b6956567"
SY = "0x50cbf8837791ab3d8dcfb3ce3d1b0d128e1105d4"
TX = "0xe8fb85266289e78d64b86fd869adfa41e7042fbabaff98bf4f361d748e9304be"
BLOCK = "0x1dc703227c3c34c6459877b4deb501fb7780ec177153344e131ba4d50b5cacaa"
WAD, UNIT = 10**18, 10**6


class ArchivedBlocks(ThreadingHTTPServer):
    def __init__(self):
        super().__init__(("127.0.0.1", 0), Handler)
        self.responses = {}
        self.processed = threading.Event()
        self.errors = []
        self.polls = 0
        for n in (FIRST, FIRST + 1):
            with gzip.open(ROOT/f"data/protocol_aave/historical-{n}.json.gz", "rt") as source:
                for key, value in json.load(source).items():
                    if key in self.responses and self.responses[key] != value:
                        raise ValueError(f"Два ответа для {key}")
                    self.responses[key] = value

    def read(self, method, params):
        if method == "eth_blockNumber":
            self.polls += 1
            if self.polls >= 3:
                self.processed.set()
            return hex(FIRST + int(self.polls > 1))
        if method == "eth_getBlockByNumber" and params == ["latest", False]:
            params = [hex(FIRST + int(self.polls > 1)), False]
        return self.responses[identifier(method, params)]


def verify(server, rows, expected_mode="paper-trading"):
    from aave_paper import ETH_USD, USDC_USD
    from protocol_quotes import ROUTER, SUSDE, UNIV2

    head = rows[0]
    assert head["settings"]["mode"] == expected_mode and head["start_block"]["hash"] == BLOCK
    next_header = server.read("eth_getBlockByNumber", [hex(FIRST + 1), False])
    assert next_header["parentHash"] == BLOCK
    events = rows[1:]
    assert [(e["kind"], e["block"]["hash"]) for e in events] == [
        ("end_block", BLOCK), ("log", next_header["hash"]), ("log", next_header["hash"]),
        ("end_block", next_header["hash"])]
    assert [events[i]["decision"]["action"] for i in (0, 3)] == ["hold", "hold"]
    receipt = server.read("eth_getTransactionReceipt", [TX])
    assert receipt["blockHash"] == BLOCK and int(receipt["gasUsed"], 16) == 2_334_659
    assert int(receipt["effectiveGasPrice"], 16) == 91_082_168

    def call(contract, selector, *args, block=BLOCK):
        raw = server.read("eth_call", [dict(to=contract, data=calldata(selector, *args)),
                                       dict(blockHash=block, requireCanonical=True)])
        return words(raw, (len(raw) - 2) // 64)

    gas_wei = int(receipt["gasUsed"], 16) * int(receipt["effectiveGasPrice"], 16)
    gas = -(-gas_wei * call(ETH_USD, "feaf968c")[1] * UNIT // (WAD * call(USDC_USD, "feaf968c")[1]))
    debt = int(head["initial_position"]["debt_usdc"])
    volume = 1000 * UNIT - gas + debt
    base_reserve, usd_reserve, _ = call(UNIV2, "0902f1ac")

    # Uniswap V2: выход уже учитывает 0,3% комиссии и изменение цены от объёма.
    def v2(amount, reserve_in, reserve_out):
        return amount * 997 * reserve_out // (reserve_in * 1000 + amount * 997)

    base = v2(volume, usd_reserve, base_reserve)
    fee = volume * 3 // 1000
    impact = max(0, volume - fee - base * usd_reserve // base_reserve)
    args = (int(MARKET, 16), int(SUSDE, 16))
    pt, _, fee_sy, _, _ = call(ROUTER, "26e44ccf", *args, base)
    assert pt == int(head["initial_position"]["collateral_pt"])
    base_price = Fraction(v2(WAD, base_reserve, usd_reserve), WAD)
    fee += int(call(SY, "cbe52ae3", int(SUSDE, 16), fee_sy)[0] * base_price)
    unit_pt = call(ROUTER, "26e44ccf", *args, WAD)[0]
    impact += max(0, int((base - Fraction(pt * WAD, unit_pt)) * base_price))
    assert head["opening_costs"] == dict(gas_usdc=str(gas), protocol_fee_usdc=str(fee), slippage_usdc=str(impact))
    ltv = Fraction(debt, int(head["initial_oracle_collateral_usdc"]))
    assert abs(ltv - Fraction(3, 5)) <= Fraction(1, 1000)
    assert events[0]["position"] == head["initial_position"]
    pool, usdc = "0x87870bca3f3fd6335c3f4ce8392d69350b4fa4e2", "0xa0b86991c6218b36c1d19d4a2e9eb0ce3606eb48"
    first_debt = call(pool, "386497fd", int(usdc, 16))[0]
    next_debt = call(pool, "386497fd", int(usdc, 16), block=next_header["hash"])[0]
    first_supply = call(pool, "d15e0053", int(PT, 16))[0]
    next_supply = call(pool, "d15e0053", int(PT, 16), block=next_header["hash"])[0]
    assert int(events[-1]["position"]["debt_usdc"]) == -(-debt * next_debt // first_debt)
    assert int(events[-1]["position"]["collateral_pt"]) == pt * next_supply // first_supply
    print(f"Aave PT-5FEB2026 {FIRST}–{FIRST+1}, LTV={float(ltv):.9f}, расходы {head['opening_costs']}")


def check(binary):
    with ArchivedBlocks() as server, tempfile.TemporaryDirectory() as work:
        path = Path(work)
        config = path/"run.conf"
        config.write_text(f"mode=paper-trading\nmarket=aave-v3:{PT}\ncapital=1000\ntarget=0.6\n"
                          f"rpc=http://127.0.0.1:{server.server_port}\njournal=paper.gz\n")
        worker = threading.Thread(target=server.serve_forever)
        worker.start()
        try:
            with subprocess.Popen([binary, "--config", config], cwd=path, stdout=subprocess.DEVNULL,
                                  stderr=subprocess.PIPE, text=True) as proc:
                end = time.monotonic() + 30
                while not server.processed.wait(0.05):
                    if proc.poll() is not None or time.monotonic() > end:
                        proc.kill()
                        raise AssertionError((proc.communicate()[1], server.errors))
                proc.send_signal(signal.SIGINT)
                _, error = proc.communicate(timeout=10)
                assert proc.returncode == 0 and not server.errors, (error, server.errors)
        finally:
            server.shutdown()
            worker.join()
        with gzip.open(path/"paper.gz", "rt") as journal:
            verify(server, list(map(json.loads, journal)))


if __name__ == "__main__":
    check(Path(sys.argv[1]).resolve())
