#!/usr/bin/env python3
"""Воспроизводит обработку пары логов и догрузку после обрыва (FR-MODE-04/07, FR-DATA-03)."""

import gzip
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import json
from pathlib import Path
import subprocess
import sys
import tempfile
import threading

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "tools"))
from market_stream import Delivery, Header, READ_METHODS, Recorder, wire_event


MARKET = "0x" + "03" * 32
USDC = "0xa0b86991c6218b36c1d19d4a2e9eb0ce3606eb48"
PRICE = "1000000000000000000000000000000000000"


def header(number):
    return Header(number, f"0x{number:064x}", f"0x{number - 1:064x}", number * 12)


def observation(block):
    return {
        "market_id": MARKET,
        "loan_token": USDC,
        "collateral_token": "0x" + "05" * 20,
        "oracle_type": "synthetic-linear",
        "oracle_price": PRICE,
        "collateral": "0",
        "borrow_shares": "0",
        "total_borrow_assets": "500",
        "total_borrow_shares": "500000000",
        "last_update": block.timestamp,
        "borrow_rate_wad": "0",
        "lltv_wad": "800000000000000000",
        "expiry": 10000000,
        "log_implied_rate_wad": "0",
        "gas_usdc": "0",
        "protocol_fee_usdc": "0",
        "slippage_usdc": "0",
        "rebalance_cost_usdc": "0",
        "redemption_num": "1",
        "redemption_den": "1",
        "stress_rate": "0",
        "switch_seconds": "0",
        "base_price": PRICE,
        "discount_wad": "0",
    }


def record_scenario(path, wrong_linear_price=False):
    blocks = [header(number) for number in (100, 101, 102)]
    with Recorder(path) as recording:
        def write_event(event, quotes=(), first=False):
            recording.stage(["INIT" if first else "NEXT"], wire_event(event))
            for leg in quotes:
                recording.stage(["QUOTE", event.header.hash, leg, "2000"],
                                ["QUOTE", "2000", "-", "0"])
            recording.accept()

        first, second, third = blocks
        write_event(Delivery("start", first, observation=observation(first)),
                    ("usdc_to_base", "base_to_pt"), first=True)
        write_event(Delivery("log", second, index=8))
        write_event(Delivery("log", second, index=7))
        # Источник подтвердил price() протокола, хотя его фид помечен устаревшим (FR-DATA-07/К2).
        current = observation(second)
        if wrong_linear_price:
            current["oracle_price"] = str(int(current["oracle_price"]) + 1)
        current["stale_oracle_feed"] = True
        write_event(Delivery("end_block", second, observation=current,
                             parent_timestamp=first.timestamp),
                    () if wrong_linear_price else ("pt_to_base", "base_to_usdc", "base_to_usdc"))
        write_event(Delivery("interrupted", second, issue="disconnected"))
        write_event(Delivery("end_block", third, observation=observation(third),
                             parent_timestamp=second.timestamp))
        write_event(Delivery("recovered", third, observation=observation(third)),
                    ("pt_to_base", "base_to_usdc", "base_to_usdc"))


def record_pending_at_eof(path):
    first, last = header(100), header(101)
    final_observation = observation(last)
    final_observation.update(oracle_price=str(2 * int(PRICE)), base_price=str(2 * int(PRICE)),
                             log_implied_rate_wad="100000000000000000")

    with Recorder(path) as recording:
        recording.stage(["INIT"], wire_event(Delivery("start", first, observation=observation(first))))
        for leg in ("usdc_to_base", "base_to_pt"):
            recording.stage(["QUOTE", first.hash, leg, "2000"], ["QUOTE", "2000", "-", "0"])
        recording.accept()
        recording.stage(["NEXT"], wire_event(Delivery(
            "end_block", last, observation=final_observation, parent_timestamp=first.timestamp)))
        for leg in ("pt_to_base", "base_to_usdc", "base_to_usdc"):
            recording.stage(["QUOTE", last.hash, leg, "2000"], ["QUOTE", "2000", "-", "0"])
        recording.accept()


def verify_pending_at_eof(binary, directory):
    filename = "pending-delivery.jsonl"
    record_pending_at_eof(directory / filename)
    _, decision_event, terminal = [json.loads(line) for line in
                                   replay(binary, directory, "pending", filename).splitlines()]
    order = decision_event["created_order"]
    assert decision_event["decision"]["action"] == "increase_leverage"
    assert order["debt_amount_usdc"] == "2000"
    assert order["decision_block"]["number"] == 101
    assert decision_event["operations"] == []
    assert terminal["status"] == "stream_ended"
    assert terminal["block"] == decision_event["block"]
    assert terminal["position"] == decision_event["position"]
    assert terminal["position"]["debt_usdc"] == "1000"
    assert terminal["cumulative_costs"] == decision_event["cumulative_costs"]
    operation, = terminal["operations"]
    assert operation["kind"] == "unfilled"
    assert operation["order"] == order
    assert operation["before"] == operation["after"] == terminal["position"]
    assert all(amount == "0" for amount in operation["costs"].values())


def replay(binary, directory, index, recording="delivery.jsonl"):
    config = directory / f"run-{index}.conf"
    output = directory / f"decisions-{index}.jsonl.gz"
    config.write_text(
        f"mode=backtest\nmarket={MARKET}\ncapital=0.001\ntarget=0.5\n"
        f"depeg=0.1\nrecording={recording}\njournal={output}\n",
        encoding="utf-8",
    )
    result = subprocess.run([binary, "--config", str(config)], cwd=directory,
                            capture_output=True, encoding="utf-8", timeout=20, check=False)
    if result.returncode:
        raise AssertionError(f"Replay exited with {result.returncode}\n{result.stdout}{result.stderr}")
    return gzip.decompress(output.read_bytes())


class EthereumFixture(ThreadingHTTPServer):
    def __init__(self):
        super().__init__(("127.0.0.1", 0), EthereumHandler)
        self.methods = []
        self.head_polls = 0
        self.waiting_at_head = threading.Event()

    def response(self, method, params):
        self.methods.append(method)
        if method == "eth_chainId":
            return "0x1"
        if method == "eth_getBlockByNumber":
            if params[0] == "latest":
                self.head_polls += 1
                if self.head_polls >= 3:
                    self.waiting_at_head.set()
                number = 100 if self.head_polls < 2 else 101
            else:
                number = int(params[0], 16)
            h = header(number)
            return {"number": hex(h.number), "hash": h.hash, "parentHash": h.parent,
                    "timestamp": hex(h.timestamp)}
        if method == "eth_getLogs":
            return []
        if method == "eth_getCode":
            return "0x01"
        if method == "eth_call":
            selectors = {
                "0x2c3c9157": [int(USDC, 16), 5, 2, 0, 800000000000000000],
                "0x5c60e39a": [0, 0, 500, 500000000, 1200, 0],
                "0x93c52062": [0, 300000000, 500],
                "0xa035b1fe": [int(PRICE)],
            }
            return "0x" + "".join(f"{value:064x}" for value in selectors[params[0]["data"][:10]])
        raise ValueError(f"Метод не поддерживается тестовым узлом: {method}")


class EthereumHandler(BaseHTTPRequestHandler):
    def log_message(self, *_):
        pass

    def do_POST(self):
        request = json.loads(self.rfile.read(int(self.headers["Content-Length"])))
        response = json.dumps({"jsonrpc": "2.0", "id": request["id"],
                               "result": self.server.response(request["method"], request["params"])
                              }).encode()
        self.send_response(200)
        self.send_header("Content-Type", "application/json")
        self.send_header("Content-Length", str(len(response)))
        self.end_headers()
        self.wfile.write(response)


def rejects_unknown_live_oracle(binary, directory):
    config = directory / "live.conf"
    output = directory / "live.jsonl.gz"
    with EthereumFixture() as node:
        thread = threading.Thread(target=node.serve_forever)
        thread.start()
        try:
            config.write_text(
                f"mode=live\nmarket={MARKET}\naccount=0x{'11' * 20}\n"
                f"rpc=http://127.0.0.1:{node.server_address[1]}\n"
                f"journal={output}\n", encoding="utf-8")
            result = subprocess.run([binary, "--config", str(config)], cwd=directory,
                                    capture_output=True, encoding="utf-8", timeout=8)
            assert result.returncode == 1
            assert "Неподдерживаемый компонент оракула" in result.stderr
            assert f"0x{2:040x}" in result.stderr
            assert not output.exists()
            assert set(node.methods) <= READ_METHODS
            assert "eth_call" in node.methods
        finally:
            node.shutdown()
            thread.join()


def main():
    binary = str(Path(sys.argv[1]).resolve())
    with tempfile.TemporaryDirectory() as name:
        directory = Path(name)
        record_scenario(directory / "delivery.jsonl")
        first = replay(binary, directory, 1)
        second = replay(binary, directory, 2)
        assert first == second
        start, *events = [json.loads(line) for line in first.splitlines()]
        assert start["dataset_version"] == "paper-stream-v1"
        assert len(start["dataset_sha256"]) == 64
        assert [event["log_index"] for event in events if event["kind"] == "log"] == [8, 7]
        assert [event["block"]["number"] for event in events if event["kind"] == "end_block"] == [101, 102]
        assert [event["decision"]["action"] if event["decision"] else None for event in events] == [
            None, None, "hold", None, None, "hold"]
        assert all(event["position"]["debt_usdc"] == "1000" for event in events)
        stale = next(event for event in events if event["issue"] == "stale_oracle_feed")
        assert stale["status"] == "applied" and stale["decision"]["action"] == "hold"
        assert stale["observed_oracle_price"] == PRICE and stale["decision"]["ltv"] == 0.5
        assert "устаревшее значение фида" in stale["reason"]
        damaged = directory / "price-mismatch"
        damaged.mkdir()
        record_scenario(damaged / "delivery.jsonl", wrong_linear_price=True)
        _, *rows = [json.loads(line) for line in replay(binary, damaged, 1).splitlines()]
        bad = next(row for row in rows if row["kind"] == "end_block")
        assert bad["status"] == "paused" and bad["decision"] is None
        assert "Формула price() Morpho не подтверждена" in bad["reason"]
        assert rows[-1]["decision"]["action"] == "hold"
        verify_pending_at_eof(binary, directory)
        rejects_unknown_live_oracle(binary, directory)


if __name__ == "__main__":
    main()
