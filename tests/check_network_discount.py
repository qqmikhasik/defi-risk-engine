"""FR-EXEC-03/К2. Обе ноги обмена от канонических ответов RPC до отчёта paper и replay."""
import argparse
from fractions import Fraction
import hashlib
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import json
import os
from pathlib import Path
import shlex
import sys
import tempfile
import threading

from check_paper_cli import header, observation, read_journal, run_cli
from paper_fixture_transport import MARKET as FIXTURE_ID
from market_stream import BlockStream, ReadOnlyRpc, SYNTHETIC_PAPER_SOURCE, serve_live
from protocol_quotes import BALANCER, CURVE, MARKET, PT, ROUTER, STABLE_POOLS, SUSDE, UNIV2, USDC, VAULT
from protocol_quotes import quote_with_oracle, stable_pool, susde_usdc_price
from protocol_snapshot import ZERO

ROOT = Path(__file__).resolve().parents[1]
WAD = 10**18
UNIT = 10**6


def abi(*values):
    return "0x" + "".join(f"{v:064x}" for v in values)


class FixtureRPC(ThreadingHTTPServer):
    def __init__(self, missing_leg):
        super().__init__(("127.0.0.1", 0), Handler)
        self.missing_leg = missing_leg
        self.head = 99
        self.errors = []

    def reply(self, method, params):
        if method == "eth_chainId":
            return "0x1"
        if method == "eth_getBlockByNumber":
            if params[0] == "latest":
                self.head = min(self.head + 1, 103)
                return header(self.head)
            return header(int(params[0], 16))
        if method == "eth_getLogs":
            return []
        pin = params[-1]
        assert pin["requireCanonical"] and set(pin) == {"blockHash", "requireCanonical"}
        number = int(pin["blockHash"], 16)
        assert number <= self.head, "Запрос будущего блока"
        missing = number == 102
        if method == "eth_getCode":
            pool = params[0]
            group = (MARKET,) if self.missing_leg == "pt_to_base" else STABLE_POOLS
            return "0x" if missing and pool in group else "0x6000"
        assert method == "eth_call"
        to, data = params[0]["to"], params[0]["data"][2:]
        sig = data[:8]
        args = [int(data[i:i+64], 16) for i in range(8, len(data), 64)]
        if sig == "fca513a8":
            return abi(123)
        if sig == "b3596f07":
            base_down = missing and self.missing_leg == "base_to_usdc" and args[0] == int(SUSDE, 16)
            return abi(90_000_000 if base_down else 100_000_000)
        if to == ROUTER:
            if sig == "31562d05":
                if missing and self.missing_leg == "pt_to_base":
                    return "0x"
                output = args[1] * (97 if self.missing_leg == "pt_to_base" and number == 101 else 100) // 100
            elif sig == "26e44ccf":
                output = args[2]
            else:
                raise ValueError(f"Неожиданный вызов Pendle {sig}")
            return abi(output, 0, 0, 0, 0)
        if missing and self.missing_leg == "base_to_usdc":
            return "0x"
        if to == CURVE and sig == "4903b0d1":
            return abi(100*WAD)
        if sig == "70a08231":
            return abi(1)
        if to == UNIV2 and sig == "0902f1ac":
            return abi(1, 1, 0)
        if to == VAULT and sig == "f94d4668":
            return abi(96, 224, 0, 3, int(SUSDE, 16), int(USDC, 16), int(BALANCER, 16), 3, 1, 1, 0)
        if to == CURVE and sig == "5e0d443f":
            if args[0] == 0:
                return abi(args[2] * 10**12)
            output = args[2] // 10**12
            return abi(output * (97 if self.missing_leg == "base_to_usdc" and number == 101 else 100) // 100)
        raise ValueError((method, params))


class Handler(BaseHTTPRequestHandler):
    def log_message(self, *_):
        pass

    def do_POST(self):
        msg = json.loads(self.rfile.read(int(self.headers["Content-Length"])))
        def answer(q):
            try:
                return dict(id=q["id"], jsonrpc="2.0", result=self.server.reply(q["method"], q["params"]))
            except Exception as error:
                self.server.errors.append(repr(error))
                return dict(id=q["id"], jsonrpc="2.0", error={"code": -32602, "message": str(error)})
        response = [answer(q) for q in msg] if isinstance(msg, list) else answer(msg)
        raw = json.dumps(response).encode()
        self.send_response(200)
        self.send_header("Content-Length", str(len(raw)))
        self.end_headers()
        self.wfile.write(raw)


def source(options):
    def read(_node, market_id, _account, number):
        price = 9*10**23 if number == 102 and os.environ["DRE_MISSING_LEG"] == "pt_to_base" else 10**24
        return dict(observation(number), market_id=market_id, pendle_market=MARKET, collateral_token=PT,
                    oracle_price=str(price), base_price=str(price), redemption_num="1", redemption_den="4",
                    borrow_rate_wad="0", gas_usdc="0", protocol_fee_usdc="0", rebalance_cost_usdc="0")
    def open_stream(request, checkpoint=None):
        return BlockStream([ReadOnlyRpc(request[4])], FIXTURE_ID, ZERO, read_snapshot=read, checkpoint=checkpoint)
    serve_live(options, open_stream=open_stream, source=SYNTHETIC_PAPER_SOURCE)


def exercise(binary, missing_leg):
    with tempfile.TemporaryDirectory() as temp, FixtureRPC(missing_leg) as node:
        directory = Path(temp)
        shim = directory / "python3"
        python = shlex.quote(sys.executable)
        fixture = shlex.quote(str(Path(__file__).resolve()))
        real = shlex.quote(str(ROOT / "tools/market_stream.py"))
        shim.write_text(f'#!/bin/sh\nif [ "$2" = {real} ] && [ "$3" = "--record" ]; then\n'
                        f'    shift 2\n    exec {python} -B {fixture} --source "$@"\nfi\nexec {python} "$@"\n')
        shim.chmod(0o700)
        env = {**os.environ, "PATH": str(directory) + os.pathsep + os.environ.get("PATH", ""),
               "DRE_MISSING_LEG": missing_leg}
        worker = threading.Thread(target=node.serve_forever, daemon=True)
        worker.start()
        common = f"market={FIXTURE_ID}\ncapital=1000\ntarget=.5\ndepeg=.1\nrecording=paper.jsonl\n"
        config = directory / "run.conf"
        config.write_text(f"mode=paper-trading\nrpc=http://127.0.0.1:{node.server_port}\n"
                          "journal=paper.gz\n" + common)
        try:
            paper = run_cli(binary, config, directory, env)
        finally:
            node.shutdown()
            worker.join()
        assert not node.errors, node.errors
        report = json.loads(paper.stdout.splitlines()[-1])
        config.write_text("mode=backtest\njournal=replay.gz\n" + common)
        replay = run_cli(binary, config, directory)
        events = read_journal(directory / "paper.gz")[1:]
        assert events == read_journal(directory / "replay.gz")[1:]
        assert json.loads(replay.stdout.splitlines()[-1])["fallbacks"] == report["fallbacks"]
        row, = report["fallbacks"]
        discount = row["exchange"]
        assert row["block"]["number"] == 102 and discount["prior_block"]["number"] == 101
        assert discount["leg"] == missing_leg
        assert Fraction(int(discount["discount_numerator"]), int(discount["discount_denominator"])) == Fraction(3, 100)
        assert int(discount["amount_out"]) == int(discount["oracle_amount_out"]) * 97 // 100
        assert int(row["usdc_amount"]) == 1746 * UNIT
        operation, = [op for event in events for op in event["operations"] if op["kind"] == "executed"]
        assert operation["order"]["action"] == "close" and operation["quote"]["fallbacks"] == [discount]


def verify_reference():
    raw = (ROOT / "data/protocol_morpho/quote-oracle-susde-v1.json").read_bytes()
    assert hashlib.sha256(raw).hexdigest() == "64c0c5a3805398a630b064051fae18894f5f238f7fa370528a8efe2442190d4f"
    for row in json.loads(raw):
        class Archive:
            def read(self, m, p):
                reply, = [answer for method, params, answer in row["answers"] if (method, params) == (m, p)]
                return reply
        prices = {22_720_446: (117801300, 99986254), 24_200_000: (121380676, 99978347)}
        susde, usdc = prices[row["number"]]
        assert susde_usdc_price(Archive(), row["hash"]) == Fraction(susde, usdc * 10**12)


def verify_presence():
    block_hash = header(102)["hash"]
    class Unavailable:
        def __init__(self, deployed):
            self.deployed = deployed

        def read(self, method, params):
            assert params[-1] == dict(blockHash=block_hash, requireCanonical=True)
            if method == "eth_getCode":
                return "0x6000" if params[0] in self.deployed else "0x"
            raise ValueError("RPC не смог выполнить вызов")

        def batch(self, calls):
            for _, params in calls:
                assert params[-1] == dict(blockHash=block_hash, requireCanonical=True)
            if len(calls) == 1 and calls[0][1][0]["to"] == UNIV2:
                return [abi(50*WAD, 40*UNIT, 0)]
            raise ValueError("Резервы не прочитаны")

    pool, reserves = stable_pool(Unavailable([UNIV2]), block_hash)
    assert pool == UNIV2 and reserves == {UNIV2: (40*UNIT, 50*WAD)}
    for direction, deployed in (("pt_to_base", [MARKET]), ("base_to_usdc", STABLE_POOLS)):
        try:
            quote_with_oracle(Unavailable(deployed), block_hash, MARKET, direction, WAD,
                              pt_usdc=Fraction(1,10**12), base_usdc=Fraction(1,10**12))
        except ValueError:
            pass
        else:
            raise AssertionError("Ошибка чтения существующего пула ошибочно принята за отсутствие")


if __name__ == "__main__":
    if sys.argv[1:2] == ["--source"]:
        parser = argparse.ArgumentParser()
        parser.add_argument("--source", action="store_true")
        parser.add_argument("--record", type=Path)
        parser.add_argument("--checkpoint", type=Path)
        parser.add_argument("--lease-fd", type=int)
        source(parser.parse_args())
    else:
        verify_reference()
        verify_presence()
        for leg in ("pt_to_base", "base_to_usdc"):
            exercise(str(Path(sys.argv[1]).resolve()), leg)
