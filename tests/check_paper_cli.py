#!/usr/bin/env python3
"""FR-MODE-02/04/06. Paper CLI записывает события локального узла, backtest их читает."""

import gzip
import hashlib
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import json
import os
from pathlib import Path
import shlex
import signal
import subprocess
import sys
import tempfile
import threading
import time

from paper_fixture_transport import CONTRACT, ENDPOINT, LIVE_ACCOUNT, MARKET, PENDLE, QUOTE_SELECTORS, SNAPSHOT
from market_stream import READ_METHODS, SYNTHETIC_PAPER_SOURCE
from protocol_snapshot import MORPHO

USDC = "0xa0b86991c6218b36c1d19d4a2e9eb0ce3606eb48"
COLLATERAL = "0x" + "cd" * 20
SCALE = 10**36
PRICE_QUARTERS = {100: 4, 101: 8, 102: 8, 103: 2}
OPTIONS = f"market={MARKET}\ncapital=1000\ntarget=0.5\ndepeg=0.1\nrecording=paper.jsonl\n"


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
    def __init__(self, hold_after=None):
        super().__init__(("127.0.0.1", 0), FixtureHandler)
        self.head = 99
        self.hold_after = hold_after
        self.waiting_for_next = threading.Event()
        self.release_next = threading.Event()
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
                if self.head == self.hold_after:
                    self.waiting_for_next.set()
                    assert self.release_next.wait(25), "Ожидание следующего блока не освободили"
                    return None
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
                     "logIndex": hex(index), "address": emitter,
                     "topics": ["0x" + "aa" * 32] + ([MARKET] if emitter == MORPHO else []),
                     "data": "0x", "removed": False}
                    for index, emitter in ((8, PENDLE), (7, CONTRACT), (9, MORPHO), (8, PENDLE))]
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
            result = self.server.reply(request["method"], request["params"])
            if result is None:
                return  # Запрос следующего блока закрывается после выхода CLI.
            response = {"jsonrpc": "2.0", "id": request["id"], "result": result}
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
        f'if [ "$1" = "-B" ] && [ "$2" = {real_script} ] && [ "$3" != "--replay" ]; then\n'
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
    return result


def paper_config(dest, node, options=OPTIONS):
    url = f"http://127.0.0.1:{node.server_address[1]}{ENDPOINT}"
    config = dest / "paper.conf"
    config.write_text(f"mode=paper-trading\nrpc={url}\njournal=paper.jsonl.gz\n" + options, encoding="utf-8")
    return config


def replay(binary, dest, options=OPTIONS, expected_report=None):
    config = dest / "replay.conf"
    config.write_text("mode=backtest\njournal=replay.jsonl.gz\n" + options, encoding="utf-8")
    result = run_cli(binary, config, dest)
    if expected_report is not None:
        assert json.loads(result.stdout.splitlines()[-1]) == expected_report
    return read_journal(dest / "replay.jsonl.gz")


def verified_recording(path):
    lines = path.read_bytes().splitlines(keepends=True)
    assert json.loads(lines[0]) == {"schema": 1, "source": SYNTHETIC_PAPER_SOURCE}
    payload = b"".join(lines[:-1])
    digest = hashlib.sha256(payload).hexdigest()
    assert json.loads(lines[-1]) == {"sha256": digest}
    assert b"127.0.0.1" not in payload
    return payload, digest


def exercise(binary, root, dest):
    with FixtureNode() as node:
        thread = threading.Thread(target=node.serve_forever)
        thread.start()
        try:
            run_cli(binary, paper_config(dest, node), dest, fixture_environment(root, dest))
        finally:
            node.shutdown()
            thread.join()
        assert not node.errors, node.errors
        assert "eth_getLogs" in node.methods and "eth_call" in node.methods
        assert (100, "usdc_to_base") in node.quoted and (102, "base_to_pt") in node.quoted

    paper_header, *paper_events = read_journal(dest / "paper.jsonl.gz")
    replay_header, *replay_events = replay(binary, dest)
    assert paper_header["network"] == replay_header["network"] == "synthetic"
    assert paper_header["provenance"] == replay_header["provenance"] == "synthetic_paper_fixture"
    assert paper_header["dataset_version"] == replay_header["dataset_version"] == SYNTHETIC_PAPER_SOURCE
    for field in ("initial_position", "start_block", "opening_costs"):
        assert paper_header[field] == replay_header[field]
    assert any(int(cost) > 0 for cost in paper_header["opening_costs"].values())

    _, digest = verified_recording(dest / "paper.jsonl")
    assert replay_header["dataset_sha256"] == digest
    assert [(event["block"]["number"], event["kind"], event["log_index"], event.get("log_address"))
            for event in paper_events] == [(101,"log",8,PENDLE), (101,"log",7,CONTRACT), (101,"log",9,MORPHO),
                                          (101,"end_block",None,None), (102,"end_block",None,None),
                                          (103,"end_block",None,None)]
    decisions = [event for event in paper_events if event["kind"] == "end_block"]
    assert [event["block"]["number"] for event in decisions] == [101, 102, 103]
    assert decisions[0]["decision"]["action"] == "increase_leverage"
    executed, = [op for op in decisions[1]["operations"] if op["kind"] == "executed"]
    assert executed["order"] == decisions[0]["created_order"]
    assert int(executed["after"]["debt_usdc"]) > int(executed["before"]["debt_usdc"])
    assert not decisions[2]["position"]["open"]
    assert any(op["kind"] == "liquidation" for op in decisions[2]["operations"])
    assert paper_events == replay_events
    return paper_header, paper_events


class RedemptionNode(FixtureNode):
    """FR-POS-11/К2. 100 PT дают 80 sUSDe, их продажа даёт 99 USDC."""

    expiry_block = 101

    def __init__(self):
        super().__init__()
        self.volumes = []

    def reply(self, method, params):
        if method == "eth_getLogs":
            return []
        if method != "eth_call":
            return super().reply(method, params)
        number = int(params[1]["blockHash"], 16)
        payload = params[0]["data"]
        if payload == SNAPSHOT:
            return dict(observation(number), oracle_price=str(self.price(number)), base_price=str(self.price(number)),
                        expiry=self.expiry_block*12, redemption_num="4", redemption_den="5",
                        borrow_rate_wad="0", gas_usdc=str(1_000_000 if number >= 101 else 0),
                        protocol_fee_usdc="0")
        leg = next(name for name, selector in QUOTE_SELECTORS.items() if selector == payload[:10])
        volume = int(payload[10:], 16)
        self.volumes.append((number, leg, volume))
        fee, slippage = {"usdc_to_base": (200000, 100000), "base_to_pt": (100000, 200000),
                         "base_to_usdc": (300000, 700000)}.get(leg, (0, 0))
        return [str(self.quote(number, leg, volume)), "-", "0", str(fee), str(slippage)]

    def price(self, number):
        return SCALE

    def quote(self, number, leg, volume):
        if leg == "redeem_pt":
            assert number == 101 and volume == 100_000_000
            return volume * 4 // 5
        if leg == "base_to_usdc" and number == 101:
            assert volume == 80_000_000
            return 99_000_000
        return volume


class ReductionNode(RedemptionNode):
    """FR-RISK-16 и FR-EXEC-02. Depeg резервного источника, продажа PT на N+1."""

    expiry_block = 103

    def reply(self, method, params):
        result = super().reply(method, params)
        if method == "eth_call" and params[0]["data"] == SNAPSHOT and params[1]["blockHash"] == hash_at(101):
            result.update(oracle_price=str(SCALE), base_price=str(SCALE),
                          reserve_price=str(SCALE * 4 // 5), switch_at=101*12+57600)
        return result

    def price(self, number):
        return SCALE if number == 100 else SCALE * 4 // 5

    def quote(self, number, leg, volume):
        if leg == "pt_to_base":
            return volume * self.price(number) // SCALE
        return volume * 4 // 5 if leg == "redeem_pt" else volume


def exercise_redemption(binary, root, dest):
    dest.mkdir()
    options = f"market={MARKET}\ncapital=40\ntarget=.6\ndepeg=.1\nrecording=paper.jsonl\n"
    with RedemptionNode() as node:
        thread = threading.Thread(target=node.serve_forever)
        thread.start()
        try:
            paper_run = run_cli(binary, paper_config(dest, node, options), dest, fixture_environment(root, dest))
        finally:
            node.shutdown()
            thread.join()
        assert not node.errors, node.errors
        assert [(leg, volume) for number, leg, volume in node.volumes if number == 101] == [
            ("redeem_pt", 100_000_000), ("base_to_usdc", 80_000_000)]
    report = json.loads(paper_run.stdout.splitlines()[-1])
    assert report["costs"] == {"protocol_fee_usdc": "600000", "slippage_usdc": "1000000", "gas_usdc": "1000000"}
    assert report["final_equity_usdc"] == "38000000"
    header, *events = read_journal(dest / "paper.jsonl.gz")
    replay_header, *replayed = replay(binary, dest, options, report)
    assert replayed == events and replay_header["initial_position"] == header["initial_position"]
    assert header["opening_costs"] == replay_header["opening_costs"] == {
        "protocol_fee_usdc": "300000", "slippage_usdc": "300000", "gas_usdc": "0"}
    first = events[0]
    assert first["block"]["number"] == 101 and len(first["operations"]) == 1
    redemption, = first["operations"]
    assert redemption["kind"] == "redemption" and redemption["order"] is None
    assert redemption["before"]["collateral_pt"] == "100000000"
    assert redemption["before"]["debt_usdc"] == "60000000"
    assert redemption["quote"]["base_amount"] == "80000000"
    assert redemption["quote"]["usdc_amount"] == "99000000"
    assert redemption["costs"]["gas_usdc"] == "1000000"
    assert redemption["costs"]["protocol_fee_usdc"] == "300000"
    assert redemption["costs"]["slippage_usdc"] == "700000"
    assert first["position"]["cash_usdc"] == "38000000" and not first["position"]["open"]


def exercise_reduction(binary, root, dest):
    dest.mkdir()
    options = f"market={MARKET}\ncapital=40\ntarget=.6\ndepeg=.1\nrecording=paper.jsonl\n"
    with ReductionNode() as node:
        thread = threading.Thread(target=node.serve_forever)
        thread.start()
        try:
            run_cli(binary, paper_config(dest, node, options), dest, fixture_environment(root, dest))
        finally:
            node.shutdown()
            thread.join()
        assert not node.errors, node.errors
    _, *paper = read_journal(dest / "paper.jsonl.gz")
    _, *backtest = replay(binary, dest, options)
    assert paper == backtest
    for rows in (paper, backtest):
        assert [r["block"]["number"] for r in rows] == [101, 102, 103]
        order = rows[0]["created_order"]
        assert order["action"] == "reduce_leverage" and not rows[0]["operations"]
        decision = rows[0]["decision"]
        assert decision["ltv"] == .6 and decision["reserve_ltv"] == .75
        assert decision["ltv"] < decision["upper_ltv"] < decision["reserve_ltv"]
        assert decision["switch_seconds_left"] == 57600 and "резервной цене" in decision["reason"]
        # Минимальная продажа проверяется в единицах токена с округлением вниз.
        sold = int(order["collateral_amount_pt"])
        def feasible(sale):
            available = sale * 4 // 5 - 1_000_000
            remaining_value = (100_000_000 - sale) * 4 // 5
            return 5 * (60_000_000 - available) <= 3 * remaining_value
        assert feasible(sold) and not feasible(sold - 1)
        repaid = 60_000_000 - (3 * ((100_000_000 - sold) * 4 // 5) // 5)
        assert int(order["debt_amount_usdc"]) == repaid
        matches = [(r["block"]["number"], op) for r in rows for op in r["operations"]
                   if op["order"] == order]
        (block, fill), = matches
        assert block == 102 and fill["kind"] == "executed"
        assert int(rows[1]["position"]["debt_usdc"]) == 60_000_000 - repaid
        assert rows[1]["created_order"] is None


class InterruptedNode(FixtureNode):
    """Транспорт обрывает TCP после 101. При повторном подключении вершина уже 112."""

    def __init__(self):
        super().__init__()
        self.polls = 0

    def reply(self, method, params):
        if method == "eth_getBlockByNumber" and params[0] == "latest":
            self.polls += 1
            if self.polls == 3:
                return None
            if self.polls >= 16:  # 11 догруженных блоков, recovered, следующий опрос.
                self.waiting_for_next.set()
                self.release_next.wait(20)
                return None
            self.head = 99 + self.polls if self.polls < 3 else 112
            return header(self.head)
        if method == "eth_getLogs":
            return []
        if method == "eth_call":
            number = int(params[1]["blockHash"], 16)
            if params[0]["data"] == SNAPSHOT:
                # На 106: индекс долга ровно 1,1 от начального, далее он постоянен.
                return dict(observation(100), block_hash=hash_at(number), last_update=number*12,
                            collateral="100000000", borrow_shares="60000000000000",
                            total_borrow_assets=str(99_999_999 + (10_000_000 if number >= 106 else 0)),
                            total_borrow_shares="99999999000000", borrow_rate_wad="0",
                            redemption_num="1", gas_usdc="0", protocol_fee_usdc="0", slippage_usdc="0")
            return [str(int(params[0]["data"][10:], 16)), "-", "0"]
        return super().reply(method, params)


def exercise_interruption(binary, root, dest, mode):
    dest.mkdir()
    options = f"market={MARKET}\ntarget=.6\ndepeg=.1\n"
    if mode == "paper-trading":
        options += "capital=40\nrecording=paper.jsonl\n"
    else:
        options += f"account={LIVE_ACCOUNT}\n"
    with InterruptedNode() as node:
        thread = threading.Thread(target=node.serve_forever)
        thread.start()
        try:
            config = dest / "run.conf"
            endpoint = f"http://127.0.0.1:{node.server_address[1]}{ENDPOINT}"
            config.write_text(f"mode={mode}\nrpc={endpoint}\njournal=decisions.jsonl.gz\n" + options)
            with subprocess.Popen([binary, "--config", config], cwd=dest, stdout=subprocess.PIPE,
                                  stderr=subprocess.PIPE, encoding="utf-8",
                                  env=fixture_environment(root, dest), start_new_session=True) as proc:
                try:
                    assert node.waiting_for_next.wait(15), (mode, proc.poll(), node.errors)
                    proc.send_signal(signal.SIGTERM)
                    output, errors = proc.communicate(timeout=10)
                    assert proc.returncode == 0, (output, errors)
                finally:
                    if proc.poll() is None:
                        os.killpg(proc.pid, signal.SIGKILL)
        finally:
            node.release_next.set()
            node.shutdown()
            thread.join()
        assert not node.errors, node.errors
    _, before, paused, *tail = read_journal(dest / "decisions.jsonl.gz")
    *catchup, recovered = tail
    assert before["block"]["number"] == 101 and before["decision"]["action"] == "hold"
    assert paused["kind"] == "interrupted" and paused["issue"] == "disconnected"
    assert paused["position"] == before["position"] and paused["decision"] is None
    assert paused["risk_basis"]["source"] == "last_confirmed_decision"
    for row in [paused, *catchup]:
        basis = row["risk_basis"]
        assert basis["limits"] and row["reason"]
        assert basis["block"] == before["block"] and basis["action"] == "hold"
        assert basis["ltv"] == before["decision"]["ltv"] and basis["lower_ltv"] == before["decision"]["lower_ltv"]
        assert basis["upper_ltv"] == before["decision"]["upper_ltv"] and basis["liquidation_probability"] is None
        assert all(int(amount) == 0 for amount in basis["estimated_costs"].values())
    assert "Предупреждение на блоке 101" in output and paused["reason"] in output
    assert [e["block"]["number"] for e in catchup] == list(range(102,113))
    assert all(e["kind"] == "end_block" and e["decision"] is None and not e["operations"]
               for e in catchup)
    assert recovered["kind"] == "recovered" and recovered["block"]["number"] == 112
    assert recovered["decision"]["action"] == "hold"
    for event in [before, paused, *tail]:
        assert event["position"]["collateral_pt"] == "100000000"
        assert int(event["position"]["debt_usdc"]) == (60_000_000 if event["block"]["number"] < 106 else 66_000_000)
    if mode == "paper-trading":
        _, *events = replay(binary, dest, options)
        assert events == [before, paused, *tail]


def exercise_signal(binary, root, dest, signum, baseline_header, baseline_events):
    dest.mkdir()
    recording = dest / "paper.jsonl"
    with FixtureNode(hold_after=101) as node:
        thread = threading.Thread(target=node.serve_forever)
        thread.start()
        try:
            config = paper_config(dest, node)
            with subprocess.Popen([str(binary), "--config", str(config)], cwd=dest,
                                  stdout=subprocess.PIPE, stderr=subprocess.PIPE, encoding="utf-8",
                                  env=fixture_environment(root, dest), start_new_session=True) as proc:
                completed = False
                try:
                    assert node.waiting_for_next.wait(10), (signum, proc.poll(), node.errors)
                    accepted = recording.read_bytes()
                    requests = [json.loads(line)[0] for line in accepted.splitlines()[1:]]
                    assert requests.count(["NEXT"]) == sum(e["block"]["number"] == 101 for e in baseline_events)
                    sent_at = time.monotonic()
                    proc.send_signal(signum)
                    output, errors = proc.communicate(timeout=10)
                    elapsed = time.monotonic() - sent_at
                    completed = True
                    assert proc.returncode == 0 and elapsed <= 10, (signum, elapsed, output, errors)
                    assert "Итоговое состояние." in output
                finally:
                    if not completed:
                        try:
                            os.killpg(proc.pid, signal.SIGKILL)
                        except ProcessLookupError:
                            pass
        finally:
            node.release_next.set()
            node.shutdown()
            thread.join()
        assert not node.errors, node.errors

    payload, digest = verified_recording(recording)
    assert payload == accepted
    header, *events = read_journal(dest / "paper.jsonl.gz")
    assert header == baseline_header
    assert events == [e for e in baseline_events if e["block"]["number"] == 101]
    assert events[-1]["block"]["number"] == 101 and events[-1]["position"]["open"]
    assert events[-1]["pending_order"]
    replay_header, *replay_events = replay(binary, dest)
    assert replay_header["dataset_sha256"] == digest
    assert replay_events[:len(events)] == events
    # В backtest естественный EOF может добавить служебную запись об оставшемся приказе.
    remaining = replay_events[len(events):]
    assert len(remaining) <= 1
    assert all(row["status"] == "stream_ended" for row in remaining)


if __name__ == "__main__":
    with tempfile.TemporaryDirectory() as scratch:
        binary, root = (Path(arg).resolve() for arg in sys.argv[1:])
        base = Path(scratch)
        baseline_header, baseline_events = exercise(binary, root, base)
        exercise_redemption(binary, root, base / "redemption")
        exercise_reduction(binary, root, base / "reduction")
        for mode in ("paper-trading", "live"):
            exercise_interruption(binary, root, base / ("interruption-" + mode), mode)
        for stop in (signal.SIGINT, signal.SIGTERM):
            exercise_signal(binary, root, base / stop.name, stop, baseline_header, baseline_events)
