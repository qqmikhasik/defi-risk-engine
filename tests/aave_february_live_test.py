"""FR-MODE-03. Live-рекомендация Aave для счёта, открывшего позицию в феврале."""
import argparse
import gzip
import json
from pathlib import Path
import signal
import subprocess
import tempfile
import threading
import time

from check_aave_february import ArchivedBlocks, BLOCK, FIRST, PT, TX
from check_aave_paper_archive import ROOT, identifier
from protocol_oracle_history import calldata, words
from protocol_snapshot import Rpc

EXTRA = ROOT / "data/protocol_aave/aave-live-24235596.json.gz"
POOL = "0x87870bca3f3fd6335c3f4ce8392d69350b4fa4e2"
USDC = "0xa0b86991c6218b36c1d19d4a2e9eb0ce3606eb48"


class ObservedAccount(ArchivedBlocks):
    def __init__(self, url):
        super().__init__()
        self.extra = {} if url else json.loads(gzip.decompress(EXTRA.read_bytes()))
        self.source = Rpc(url) if url else None

    def read(self, method, params):
        if method == "eth_blockNumber":
            self.polls += 1
            if self.polls >= 2:
                self.processed.set()
            return hex(FIRST)
        key = identifier(method, params)
        if key in self.responses:
            return self.responses[key]
        if key not in self.extra:
            if (not self.source or method != "eth_call" or
                    params[-1] != dict(blockHash=BLOCK, requireCanonical=True)):
                raise ValueError(f"Нет архивного ответа для {key}")
            self.extra[key] = self.source.read(method, params)
        return self.extra[key]


def check(binary, url):
    with ObservedAccount(url) as node, tempfile.TemporaryDirectory() as work:
        path = Path(work)
        tx = node.read("eth_getTransactionReceipt", [TX])
        log = next(row for row in tx["logs"] if int(row["logIndex"], 16) == 859)
        account = "0x" + log["topics"][2][-40:]
        worker = threading.Thread(target=node.serve_forever)
        worker.start()
        try:
            cfg = path/"live.conf"
            cfg.write_text(f"mode=live\nmarket=aave-v3:{PT}\naccount={account}\ntarget=0.8\n"
                           f"rpc=http://127.0.0.1:{node.server_port}\njournal=live.gz\n")
            with subprocess.Popen([binary, "--config", cfg], stdout=subprocess.DEVNULL,
                                  stderr=subprocess.PIPE, text=True, cwd=path) as proc:
                try:
                    deadline = time.monotonic() + (500 if url else 30)
                    while not node.processed.wait(.1):
                        if proc.poll() is not None or time.monotonic() > deadline:
                            proc.kill()
                            raise AssertionError((proc.communicate(), node.errors))
                    proc.send_signal(signal.SIGINT)
                    _, error = proc.communicate(timeout=10)
                    assert proc.returncode == 0 and not node.errors, (error, node.errors)
                finally:
                    if proc.poll() is None:
                        proc.kill()
                        proc.communicate()
        finally:
            node.shutdown()
            worker.join()
        rows = list(map(json.loads, gzip.decompress((path/"live.gz").read_bytes()).splitlines()))
        head, event = rows[0], rows[-1]
        assert event["block"]["hash"] == BLOCK == head["start_block"]["hash"]
        assert event["kind"] == "end_block" and not any(e["operations"] for e in rows[1:])
        assert event["position"] == head["initial_position"] and event["position"]["open"]
        def call(contract, selector, args, count):
            return words(node.read("eth_call", [dict(to=contract, data=calldata(selector,*args)),
                                                dict(blockHash=BLOCK,requireCanonical=True)]), count)
        def addr(raw):
            return "0x" + f"{raw:040x}"
        def balance(token, field):
            reserve = call(POOL, "35ea6a75", [int(token, 16)], 15)
            return call(addr(reserve[field]), "70a08231", [int(account, 16)], 1)[0]
        assert int(event["position"]["collateral_pt"]) == balance(PT,8) > 0
        assert int(event["position"]["debt_usdc"]) == balance(USDC,10) > 0
        assert event["decision"] and event["recommendation"] and event["exit_quote"], event
        if url:
            raw = json.dumps(node.extra,sort_keys=True,separators=(",",":")).encode()
            with EXTRA.open("xb") as target:
                target.write(gzip.compress(raw,mtime=0))
        print(f"Aave PT-5FEB2026 live: {event['decision']['action']}, счёт {account}, {len(node.extra)} чтений")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("binary", type=Path)
    parser.add_argument("--capture")
    args = parser.parse_args()
    check(args.binary.resolve(), args.capture)
