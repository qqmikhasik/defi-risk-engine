"""FR-POS-05, FR-EXEC-02/03. Открытие двух позиций через сетевой CLI на архивном RPC."""
import argparse
import gzip
import json
import signal
import sqlite3
import subprocess
import tempfile
import threading
import time
from http.server import ThreadingHTTPServer
from pathlib import Path

from check_aave_paper_archive import Handler, identifier, ROOT, Rpc
from archive_opening import BLOCK, MARKET_ID, TX
from morpho_twap_execution import GAS_HEIGHT, execution_inputs
from protocol_meta import ETH_USD, USDC_USD

EARLY_ID = "0xd174bb7b8dd6ef16b116753b56679932ee13382b94f81bf66a2b37962cb41f56"
SAMPLES = {GAS_HEIGHT: (MARKET_ID, "10000", ".6"), 24_200_000: (EARLY_ID, "100", ".001")}


class Archive(ThreadingHTTPServer):
    def __init__(self, number, urls, scratch):
        super().__init__(("127.0.0.1", 0), Handler)
        self.number = number
        self.archive = ROOT / f"data/protocol_morpho/paper-rpc-{number}.json.gz"
        self.nodes = [Rpc(url) for url in urls]
        self.cache = {} if urls else json.loads(gzip.decompress(self.archive.read_bytes()))
        self.progress = sqlite3.connect(scratch, check_same_thread=False) if urls else None
        if self.progress:
            self.progress.execute("create table if not exists rpc(key text primary key, raw text)")
            self.cache.update((key, json.loads(raw)) for key, raw in self.progress.execute("select key,raw from rpc"))
        self.waiting = threading.Event()
        self.polls = 0
        self.errors = []

    def read(self, method, params):
        if method == "eth_getBlockByNumber" and params == ["latest", False]:
            self.polls += 1
            if self.polls >= 2:
                self.waiting.set()
            params = [hex(self.number), False]
        if method not in ("eth_chainId", "eth_getBlockByNumber", "eth_getBlockByHash", "eth_call", "eth_getCode"):
            raise ValueError(f"Вне перечня архивных чтений: {method}")
        key = identifier(method, params)
        if key in self.cache:
            return self.cache[key]
        if not self.nodes:
            raise ValueError("Нет ответа в архиве: " + key)
        for attempt in range(3 * len(self.nodes)):
            try:
                raw = self.nodes[attempt % len(self.nodes)].read(method, params)
                break
            except (ValueError, OSError):
                if attempt + 1 == 3 * len(self.nodes):
                    raise
                time.sleep(.5)
        if method in ("eth_getBlockByHash", "eth_getBlockByNumber"):
            fields = {k:raw[k] for k in ("number", "timestamp", "hash", "parentHash")}
            if params[1]:
                fields["transactions"] = [dict(gasPrice=tx["gasPrice"], hash=tx["hash"]) for tx in raw["transactions"]]
            raw = fields
        self.cache[key] = raw
        with self.progress:
            self.progress.execute("insert or replace into rpc values(?,?)", (key, json.dumps(raw)))
        return raw


def check(binary, number, urls, scratch):
    market, capital, target = SAMPLES[number]
    with Archive(number, urls, scratch) as node, tempfile.TemporaryDirectory() as temp:
        path = Path(temp)
        config = path / "paper.conf"
        config.write_text(f"mode=paper-trading\nmarket={market}\nrpc=http://127.0.0.1:{node.server_port}\n"
                          f"capital={capital}\ntarget={target}\njournal=paper.gz\nrecording=paper.jsonl\n")
        worker = threading.Thread(target=node.serve_forever)
        worker.start()
        try:
            with subprocess.Popen([binary, "--config", config], cwd=path, text=True,
                                  stdout=subprocess.PIPE, stderr=subprocess.PIPE) as process:
                deadline = time.monotonic() + (900 if urls else 20)
                while not node.waiting.wait(.1):
                    if process.poll() is not None or time.monotonic() > deadline:
                        process.kill()
                        raise AssertionError((process.communicate(), node.errors))
                process.send_signal(signal.SIGINT)
                streams = process.communicate(timeout=10)
                assert process.returncode == 0 and not node.errors, (streams, node.errors)
            if number == 24_200_000:
                # Тот же реальный запас USDC позволяет открыть меньшую позицию.
                # Второй запуск запрашивает больше доступного остатка.
                rejected = path / "larger.conf"
                rejected.write_text(config.read_text().replace("target=.001", "target=.02")
                                    .replace("paper.gz","larger.gz").replace("paper.jsonl","larger.jsonl"))
                result = subprocess.run([binary, "--config", rejected], cwd=path, text=True,
                                        capture_output=True, timeout=120 if urls else 15)
                assert result.returncode != 0 and "доступную ликвидность" in result.stderr, result.stderr
                assert not (path/"larger.gz").exists()
        finally:
            node.shutdown()
            worker.join()
        header = json.loads(gzip.decompress((path/"paper.gz").read_bytes()).splitlines()[0])
        assert header["start_block"]["number"] == number and TX in header["opening_gas_basis"]
        block = header["start_block"]["hash"]
        full = node.cache[identifier("eth_getBlockByHash", [block, True])]
        transactions = full["transactions"]
        if block == BLOCK:
            price, = [int(tx["gasPrice"],16) for tx in transactions if tx["hash"] == TX]
        else:
            prices = sorted(int(tx["gasPrice"], 16) for tx in transactions)
            price = prices[len(prices)//2]
        feed_rates = []
        for feed in (ETH_USD, USDC_USD):
            params = [dict(to=feed, data="0xfeaf968c"), dict(blockHash=block, requireCanonical=True)]
            feed_rates.append(int(node.cache[identifier("eth_call", params)][66:130], 16))
        costs = header["opening_costs"]
        expected_gas = -(-(990824 * price * feed_rates[0] * 10**6) // (10**18 * feed_rates[1]))
        assert int(costs["gas_usdc"]) == expected_gas
        position = header["initial_position"]
        assert 0 < int(position["debt_usdc"]) <= int(header["available_borrow_usdc"])
        assert all(int(value) > 0 for value in (costs["gas_usdc"],costs["protocol_fee_usdc"]))
        assert int(costs["slippage_usdc"]) >= 0
        if number == GAS_HEIGHT:
            assert header["start_block"]["hash"] == BLOCK
            assert costs == dict(gas_usdc="2450361", protocol_fee_usdc="56013272", slippage_usdc="7843423")
            assert position["collateral_pt"] == "25258567062764986445719"
        else:
            assert header["available_borrow_usdc"] == "193173"
            assert position["collateral_pt"] == "99824373034117473926" and position["debt_usdc"] == "99954"
            assert costs == dict(gas_usdc="146915", protocol_fee_usdc="304697", slippage_usdc="387155")
        replay = config.read_text().replace("mode=paper-trading", "mode=backtest").replace("journal=paper.gz", "journal=replay.gz")
        replay = "\n".join(line for line in replay.splitlines() if not line.startswith("rpc=")) + "\n"
        config.write_text(replay)
        result = subprocess.run([binary, "--config", config], cwd=path, text=True, capture_output=True, timeout=20)
        assert result.returncode == 0, (result.stderr, result.stdout)
        replayed = json.loads(gzip.decompress((path/"replay.gz").read_bytes()).splitlines()[0])
        for field in ("opening_costs", "opening_gas_basis", "initial_position", "available_borrow_usdc", "start_block"):
            assert replayed[field] == header[field], field
        if urls:
            packed = json.dumps(node.cache, sort_keys=True, separators=(",",":")).encode()
            node.archive.write_bytes(gzip.compress(packed, mtime=0))
        print(json.dumps(dict(block=number, position=position, costs=costs, available=header["available_borrow_usdc"],
                              reads=len(node.cache)), ensure_ascii=False), flush=True)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("binary", type=Path)
    parser.add_argument("--height", type=int, choices=SAMPLES)
    parser.add_argument("--capture", action="append", default=[], metavar="ARCHIVE_RPC")
    parser.add_argument("--scratch", default=":memory:", help="Локальный кеш частичной дозагрузки")
    args = parser.parse_args()
    try:
        execution_inputs(None, dict(block_number=GAS_HEIGHT-1))
    except ValueError as exc:
        assert "ещё недоступен" in str(exc)
    else:
        raise AssertionError("Взята газовая оценка из будущего")
    for height in [args.height] if args.height else SAMPLES:
        check(args.binary.resolve(), height, args.capture, args.scratch)
