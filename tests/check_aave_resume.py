"""FR-MODE-08/К1. SIGKILL после открытия Aave, пока источник ожидает следующий блок."""
import argparse
import gzip
import json
from pathlib import Path
import signal
import sqlite3
import subprocess
import tempfile
import threading
import time

from aave_cli_test import create_fixture
from check_aave_paper_archive import Archive, GAS_BLOCK, HEIGHT, PT, ROOT, identifier
from protocol_snapshot import Rpc

FOLLOWUP = ROOT / "data/protocol_aave/followup-22470515.json.gz"


class TwoBlocks(Archive):
    def __init__(self, rpc=None):
        super().__init__(None)
        self.capture = Rpc(rpc) if rpc else None
        self.followup = {} if rpc else json.loads(gzip.decompress(FOLLOWUP.read_bytes()))
        self.advance = threading.Event()
        self.processed = threading.Event()
        self.next_polls = 0
        self.before_restart = True
        self.historical_quotes = []

    def read(self, method, params):
        if method == "eth_blockNumber":
            if self.advance.is_set():
                self.next_polls += 1
                if self.next_polls == 2:
                    self.processed.set()
                return hex(HEIGHT + 1)
            return super().read(method, params)
        if method == "eth_getBlockByNumber" and params == ["latest", False]:
            params = [hex(HEIGHT + int(self.advance.is_set())), False]
        key = identifier(method, params)
        if key in self.cache:
            if not self.before_restart and method == "eth_call" and params[-1].get("blockHash") == GAS_BLOCK:
                self.historical_quotes.append(key)
            return self.cache[key]
        if key not in self.followup:
            if not self.capture or method not in ("eth_getBlockByNumber", "eth_getBlockByHash", "eth_getLogs",
                                                   "eth_getStorageAt", "eth_getCode", "eth_call"):
                raise ValueError(f"Нет ответа следующего блока: {key}")
            raw = self.capture.read(method, params)
            if method.startswith("eth_getBlockBy"):
                result = {k: raw[k] for k in ("number", "hash", "timestamp", "parentHash")}
                if params[1]:
                    result["transactions"] = [{"gasPrice": tx["gasPrice"]} for tx in raw["transactions"]]
                raw = result
            self.followup[key] = raw
        return self.followup[key]


def wait_at(boundary, proc, node):
    for _ in range(600):
        if boundary.wait(.25):
            return
        if proc.poll() is not None:
            raise AssertionError((proc.communicate(), node.errors))
    raise AssertionError(("Нет границы события Aave", node.errors))


def read_log(path):
    return list(map(json.loads, gzip.decompress(path.read_bytes()).splitlines()))


def fixed_recovery(binary, path, mode):
    path.mkdir()
    def add_logs(row, index):
        if index == 2:
            row["logs"] = [dict(index=i, address="0x"+"ab"*20, topic="0x"+"cd"*32) for i in range(256)]
    market, dataset = create_fixture(path, add_logs)
    source = f"dataset={dataset}" if mode == "backtest" else f"recording={dataset}\nrpc=https://example.invalid/"
    opening = "account=0x"+"55"*20 if mode == "live" else "capital=11\ntarget=0.8910891089108911"
    cfg = path / "fixed.conf"
    log = path / "fixed.gz"
    checkpoint = path / "fixed.gz.checkpoint.sqlite"
    cfg.write_text(f"mode={mode}\nmarket=aave-v3:{market}\n{source}\n{opening}\njournal={log}\n")
    command = [binary, "--config", cfg]
    with subprocess.Popen(command, cwd=path, stdout=subprocess.PIPE, stderr=subprocess.PIPE) as proc:
        try:
            deadline = time.monotonic() + 15
            while time.monotonic() < deadline and proc.poll() is None:
                if log.exists() and log.stat().st_size >= 8192:
                    break
                time.sleep(.002)
            else:
                error = proc.communicate()[1].decode() if proc.poll() is not None else ""
                raise AssertionError(("Не достигнут подтверждённый префикс фиксированного Aave", error))
        finally:
            proc.kill()
            proc.communicate(timeout=10)
        assert proc.returncode == -signal.SIGKILL
    # После SIGKILL SQLite может сначала откатить незавершённую транзакцию.
    with sqlite3.connect(checkpoint.as_uri()+"?mode=rw", uri=True) as db:
        prefix = [json.loads(row[0]) for row in db.execute("SELECT line FROM records ORDER BY id")]
    assert prefix[-1]["kind"] == "log" and prefix[-1]["block"]["number"] == 2
    resumed = subprocess.run(command, cwd=path, capture_output=True, check=True, timeout=30)
    result = read_log(log)
    assert result[:len(prefix)] == prefix
    assert result[len(prefix)]["sequence"] == prefix[-1]["sequence"] + 1 and not checkpoint.exists()
    continuous = subprocess.run(command, cwd=path, capture_output=True, check=True, timeout=30)
    assert read_log(log) == result and continuous.stdout.splitlines()[-1] == resumed.stdout.splitlines()[-1]


def exercise(binary, path, crash, rpc=None, node_factory=TwoBlocks):
    with node_factory(rpc) as node:
        cfg = path / "paper.conf"
        log = path / "paper.gz"
        source = path / "paper.gz.source.sqlite"
        economy = path / "paper.gz.checkpoint.sqlite"
        cfg.write_text(f"mode=paper-trading\nmarket=aave-v3:{PT}\nrpc=http://127.0.0.1:{node.server_port}\n"
                       "capital=1000\ntarget=0.6\njournal=paper.gz\n")
        command = [binary, "--config", cfg]
        thread = threading.Thread(target=node.serve_forever)
        thread.start()
        proc = subprocess.Popen(command, cwd=path, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
        try:
            wait_at(node.waiting, proc, node)
            prefix = read_log(log)
            assert prefix[-1]["kind"] == "end_block" and prefix[-1]["block"]["number"] == HEIGHT, prefix[-1]
            assert [row["kind"] for row in prefix[1:]] == ["end_block"]
            if crash:
                concurrent = subprocess.run(command, cwd=path, capture_output=True, text=True, timeout=10)
                assert concurrent.returncode and "другой процесс" in concurrent.stderr
                proc.kill()
                proc.communicate(timeout=10)
                assert proc.returncode == -signal.SIGKILL and source.is_file() and economy.is_file()
                assert read_log(log) == prefix
                node.before_restart = False
            node.advance.set()
            if crash:
                proc = subprocess.Popen(command, cwd=path, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
            wait_at(node.processed, proc, node)
            proc.send_signal(signal.SIGINT)
            stdout, stderr = proc.communicate(timeout=10)
            assert proc.returncode == 0, (stdout, stderr)
            assert not node.errors, node.errors
            assert not node.historical_quotes, node.historical_quotes
            assert not source.exists() and not economy.exists()
            result = read_log(log)
            assert result[:len(prefix)] == prefix
            assert result[len(prefix)]["block"]["number"] == HEIGHT + 1
            assert result[-1]["kind"] == "end_block" and result[-1]["block"]["number"] == HEIGHT + 1
            if rpc:
                data = json.dumps(node.followup, sort_keys=True, separators=(",", ":")).encode()
                FOLLOWUP.write_bytes(gzip.compress(data, mtime=0))
            return result, json.loads(stdout.splitlines()[-1])
        finally:
            if proc.poll() is None:
                proc.kill()
                proc.communicate(timeout=10)
            node.shutdown()
            thread.join()


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("binary", type=Path)
    parser.add_argument("--capture", metavar="ARCHIVE_RPC")
    args = parser.parse_args()
    with tempfile.TemporaryDirectory() as work:
        folder = Path(work)
        uninterrupted = exercise(args.binary.resolve(), folder, False, args.capture)
        recovered = exercise(args.binary.resolve(), folder, True)
        assert uninterrupted == recovered
        records, report = recovered
        print(f"Позиция Aave и отчёт двух блоков совпали после SIGKILL. Число событий равно {len(records)-1}.")
        for mode in ("backtest", "paper-trading", "live"):
            fixed_recovery(args.binary.resolve(), folder / mode, mode)
            print(f"Aave {mode}: восстановлена середина блока из фиксированного потока")
