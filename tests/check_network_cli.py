#!/usr/bin/env python3
"""Воспроизводит обработку пары логов и догрузку после обрыва (FR-MODE-04/07, FR-DATA-03)."""

import gzip
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import json
from pathlib import Path
import signal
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


def record_scenario(path):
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
        write_event(Delivery("end_block", second, observation=observation(second),
                             parent_timestamp=first.timestamp),
                    ("pt_to_base", "base_to_usdc", "base_to_usdc"))
        write_event(Delivery("interrupted", second, issue="disconnected"))
        write_event(Delivery("end_block", third, observation=observation(third),
                             parent_timestamp=second.timestamp))
        write_event(Delivery("recovered", third, observation=observation(third)),
                    ("pt_to_base", "base_to_usdc", "base_to_usdc"))


def replay(binary, directory, index):
    config = directory / f"run-{index}.conf"
    output = directory / f"decisions-{index}.jsonl.gz"
    config.write_text(
        f"mode=backtest\nmarket={MARKET}\ncapital=0.001\ntarget=0.5\n"
        f"depeg=0.1\nrecording=delivery.jsonl\njournal={output}\n",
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


def live_on_fixture(binary, directory, stop_signal):
    config = directory / "live.conf"
    output = directory / "live.jsonl.gz"
    recording = directory / f"{stop_signal.name}.jsonl"
    with EthereumFixture() as node:
        thread = threading.Thread(target=node.serve_forever)
        thread.start()
        try:
            config.write_text(
                f"mode=live\nmarket={MARKET}\naccount=0x{'11' * 20}\n"
                f"rpc=http://127.0.0.1:{node.server_address[1]}\n"
                f"journal={output}\nrecording={recording.name}\n", encoding="utf-8")
            with subprocess.Popen([binary, "--config", str(config)], cwd=directory,
                                  stdout=subprocess.PIPE, stderr=subprocess.PIPE) as process:
                try:
                    assert node.waiting_at_head.wait(8), "Программа не обработала первый блок заглушки"
                    process.send_signal(stop_signal)
                    _, error = process.communicate(timeout=8)
                    assert process.returncode == 0, error.decode()
                finally:
                    if process.poll() is None:
                        process.kill()
            assert set(node.methods) <= READ_METHODS
            assert "eth_call" in node.methods
            assert "eth_getLogs" in node.methods
        finally:
            node.shutdown()
            thread.join()
    initial, event = [json.loads(line) for line in gzip.decompress(output.read_bytes()).splitlines()]
    assert initial["settings"]["mode"] == "live"
    assert initial["start_block"]["number"] == 100
    assert event["block"]["number"] == 101
    assert event["position"]["debt_usdc"] == "300"
    assert event["position"]["collateral_pt"] == "500"
    assert event["observed_oracle_price"] == PRICE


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
        for stop_signal in (signal.SIGINT, signal.SIGTERM):
            live_on_fixture(binary, directory, stop_signal)


if __name__ == "__main__":
    main()
