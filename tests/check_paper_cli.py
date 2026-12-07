#!/usr/bin/env python3
"""FR-MODE-02/04. Реальный paper CLI записывает события локального узла, backtest их читает."""

import gzip
import hashlib
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import json
import os
from pathlib import Path
import shlex
import subprocess
import sys
import tempfile
import threading

from paper_fixture_transport import CONTRACT, ENDPOINT, MARKET, PENDLE, QUOTE_SELECTORS, SNAPSHOT
from market_stream import READ_METHODS, SYNTHETIC_PAPER_SOURCE

USDC = "0xa0b86991c6218b36c1d19d4a2e9eb0ce3606eb48"
COLLATERAL = "0x" + "cd" * 20
SCALE = 10**36
PRICE_QUARTERS = {100: 4, 101: 8, 102: 8, 103: 2}


def hash_at(number):
    return f"0x{number:064x}"


def header(number):
    return {"number": hex(number), "hash": hash_at(number),
            "parentHash": hash_at(number - 1), "timestamp": hex(number * 12)}


def observation(number):
    price = str(SCALE * PRICE_QUARTERS[number] // 4)
    return {
        "market_id": MARKET, "block_hash": hash_at(number),
        "loan_token": USDC, "collateral_token": COLLATERAL,
        "oracle": CONTRACT, "oracle_type": "synthetic-linear", "oracle_price": price,
        "pendle_market": PENDLE, "collateral": "0", "borrow_shares": "0",
        "total_borrow_assets": "5000000000", "total_borrow_shares": "5000000000000000",
        "last_update": 1200, "borrow_rate_wad": "1000000000",
        "lltv_wad": "800000000000000000", "expiry": 10000000,
        "log_implied_rate_wad": "100000000000000000",
        "gas_usdc": "2000000", "protocol_fee_usdc": "1000000", "slippage_usdc": "0",
        "rebalance_cost_usdc": "250000", "redemption_num": "3", "redemption_den": "1",
        "stress_rate": "0", "switch_seconds": "0", "base_price": price, "discount_wad": "0",
    }


class FixtureNode(ThreadingHTTPServer):
    def __init__(self):
        super().__init__(("127.0.0.1", 0), FixtureHandler)
        self.head = 99
        self.methods = []
        self.quoted = []
        self.errors = []

    def reply(self, method, params):
        self.methods.append(method)
        assert method in READ_METHODS
        if method == "eth_chainId":
            return "0x1"
        if method == "eth_getBlockByNumber":
            if params[0] == "latest":
                self.head = min(self.head + 1, 103)
                return header(self.head)
            number = int(params[0], 16)
            assert number <= self.head
            return header(number)
        if method == "eth_getLogs":
            assert PENDLE in params[0]["address"]
            if params[0]["blockHash"] != hash_at(101):
                return []
            return [{"blockHash": hash_at(101), "blockNumber": hex(101),
                     "logIndex": hex(index), "address": PENDLE,
                     "topics": ["0x" + "aa" * 32], "data": "0x", "removed": False}
                    for index in (8, 7, 8)]
        assert method == "eth_call" and params[0]["to"] == CONTRACT
        assert params[1]["requireCanonical"] is True
        number = int(params[1]["blockHash"], 16)
        assert 100 <= number <= self.head
        payload = params[0]["data"]
        if payload == SNAPSHOT:
            return observation(number)
        leg = next(name for name, selector in QUOTE_SELECTORS.items() if selector == payload[:10])
        amount = int(payload[10:], 16)
        self.quoted.append((number, leg))
        if leg == "base_to_pt":
            amount = amount * 4 // PRICE_QUARTERS[number]
        elif leg == "pt_to_base":
            amount = amount * PRICE_QUARTERS[number] // 4
        return [str(amount), "-", "0"]


class FixtureHandler(BaseHTTPRequestHandler):
    def log_message(self, *_):
        pass

    def do_POST(self):
        try:
            assert self.path == ENDPOINT
            request = json.loads(self.rfile.read(int(self.headers["Content-Length"])))
            response = {"jsonrpc": "2.0", "id": request["id"],
                        "result": self.server.reply(request["method"], request["params"])}
        except (AssertionError, StopIteration, ValueError, TypeError, KeyError) as error:
            self.server.errors.append(repr(error))
            response = {"jsonrpc": "2.0", "id": 1,
                        "error": {"code": -32602, "message": "Некорректный запрос к фикстуре"}}
        raw = json.dumps(response).encode("utf-8")
        self.send_response(200)
        self.send_header("Content-Type", "application/json")
        self.send_header("Content-Length", str(len(raw)))
        self.end_headers()
        self.wfile.write(raw)


def fixture_environment(root, dest):
    shim_dir = dest / "bin"
    shim_dir.mkdir()
    shim = shim_dir / "python3"
    python = shlex.quote(sys.executable)
    real_script = shlex.quote(str(root / "tools/market_stream.py"))
    fixture = shlex.quote(str(root / "tests/paper_fixture_transport.py"))
    shim.write_text(
        f'#!/bin/sh\n'
        f'if [ "$1" = "-B" ] && [ "$2" = {real_script} ] && [ "$3" = "--record" ]; then\n'
        f'    shift 2\n'
        f'    exec {python} -B {fixture} "$@"\n'
        f'fi\n'
        f'exec {python} "$@"\n', encoding="utf-8")
    shim.chmod(0o700)
    return dict(os.environ, PATH=str(shim_dir) + os.pathsep + os.environ.get("PATH", ""))


def read_journal(path):
    return [json.loads(line) for line in gzip.decompress(path.read_bytes()).splitlines()]


def run_cli(binary, config, directory, environment=None):
    result = subprocess.run([str(binary), "--config", str(config)], cwd=directory,
                            capture_output=True, text=True, encoding="utf-8", timeout=30,
                            env=environment, check=False)
    assert result.returncode == 0, (result.returncode, result.stdout, result.stderr)


def exercise(binary, root, dest):
    options = f"market={MARKET}\ncapital=1000\ntarget=0.5\ndepeg=0.1\nrecording=paper.jsonl\n"
    first_config = dest / "paper.conf"
    second_config = dest / "replay.conf"
    with FixtureNode() as node:
        thread = threading.Thread(target=node.serve_forever)
        thread.start()
        try:
            url = f"http://127.0.0.1:{node.server_address[1]}{ENDPOINT}"
            first_config.write_text(
                f"mode=paper-trading\nrpc={url}\njournal=paper.jsonl.gz\n" + options, encoding="utf-8")
            run_cli(binary, first_config, dest, fixture_environment(root, dest))
        finally:
            node.shutdown()
            thread.join()
        assert not node.errors, node.errors
        assert "eth_getLogs" in node.methods and "eth_call" in node.methods
        assert (100, "usdc_to_base") in node.quoted and (102, "base_to_pt") in node.quoted

    second_config.write_text("mode=backtest\njournal=replay.jsonl.gz\n" + options, encoding="utf-8")
    run_cli(binary, second_config, dest)
    paper_header, *paper_events = read_journal(dest / "paper.jsonl.gz")
    replay_header, *replay_events = read_journal(dest / "replay.jsonl.gz")
    assert paper_header["network"] == replay_header["network"] == "synthetic"
    assert paper_header["provenance"] == replay_header["provenance"] == "synthetic_paper_fixture"
    assert paper_header["dataset_version"] == replay_header["dataset_version"] == SYNTHETIC_PAPER_SOURCE
    for field in ("initial_position", "start_block", "opening_costs"):
        assert paper_header[field] == replay_header[field]
    assert any(int(cost) > 0 for cost in paper_header["opening_costs"].values())

    lines = (dest / "paper.jsonl").read_bytes().splitlines(keepends=True)
    assert json.loads(lines[0]) == {"schema": 1, "source": SYNTHETIC_PAPER_SOURCE}
    digest = hashlib.sha256(b"".join(lines[:-1])).hexdigest()
    assert json.loads(lines[-1]) == {"sha256": digest}
    assert replay_header["dataset_sha256"] == digest
    assert all(b"127.0.0.1" not in line for line in lines)
    assert [event["log_index"] for event in paper_events if event["kind"] == "log"] == [8, 7]
    decisions = [event for event in paper_events if event["kind"] == "end_block"]
    assert [event["block"]["number"] for event in decisions] == [101, 102, 103]
    assert decisions[0]["decision"]["action"] == "increase_leverage"
    executed, = [op for op in decisions[1]["operations"] if op["kind"] == "executed"]
    assert executed["order"] == decisions[0]["created_order"]
    assert int(executed["after"]["debt_usdc"]) > int(executed["before"]["debt_usdc"])
    assert not decisions[2]["position"]["open"]
    assert any(op["kind"] == "liquidation" for op in decisions[2]["operations"])
    assert paper_events == replay_events


if __name__ == "__main__":
    with tempfile.TemporaryDirectory() as scratch:
        exercise(Path(sys.argv[1]).resolve(), Path(sys.argv[2]).resolve(), Path(scratch))
