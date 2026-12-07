"""FR-RISK-04/05, FR-EXEC-02/03. Первое решение после виртуального открытия Morpho по архиву Ethereum."""
import argparse
import gzip
import json
import math
from pathlib import Path
import signal
import subprocess
import tempfile
import threading
import time

from check_morpho_twap_paper import Archive, ROOT, SAMPLES, identifier
from market_stream import UPDATE_IMPLIED_RATE
from protocol_snapshot import Rpc


def compact(method, params, raw):
    if method in ("eth_getBlockByNumber", "eth_getBlockByHash"):
        head = {key: raw[key] for key in ("number", "timestamp", "hash", "parentHash")}
        if params[1]:
            head["transactions"] = [dict(hash=tx["hash"], gasPrice=tx["gasPrice"]) for tx in raw["transactions"]]
        return head
    if method == "eth_getLogs":
        keys = ("address", "blockHash", "blockNumber", "data", "topics", "logIndex", "removed")
        return [{key: row[key] for key in keys} for row in raw]
    return raw


class NextBlock(Archive):
    def __init__(self, number):
        super().__init__(number, [], ":memory:")
        path = ROOT / f"data/protocol_morpho/decision-rpc-{number+1}.json.gz"
        self.additions = json.loads(gzip.decompress(path.read_bytes()))
        self.cache.update(self.additions)
        self.reads = set()

    def read(self, method, params):
        if method == "eth_getBlockByNumber" and params == ["latest",False]:
            self.polls += 1
            params = [hex(self.number + int(self.polls > 1)), False]
            if self.polls == 3:
                self.waiting.set()
        key = identifier(method, params)
        self.reads.add(key)
        return self.cache[key]


def verify_history(node, event):
    tip = event["block"]
    logs = []
    windows = []
    for key in node.reads:
        method, params = json.loads(key)
        if method != "eth_getLogs" or params[0].get("topics") != [UPDATE_IMPLIED_RATE]:
            continue
        query = params[0]
        first, last = (int(query[k],16) for k in ("fromBlock","toBlock"))
        windows.append((first,last))
        logs.extend(node.cache[key])
    windows.sort()
    assert windows and windows[-1][1] == tip["number"] and all(
        tail+1 == first for (_, tail),(first, _) in zip(windows,windows[1:]))
    origin = node.cache[identifier("eth_getBlockByNumber",[hex(windows[0][0]-1),False])]
    cutoff = tip["timestamp"] - 14 * 86400
    next_block = node.cache[identifier("eth_getBlockByNumber",[hex(windows[0][0]),False])]
    assert int(origin["timestamp"],16) <= cutoff < int(next_block["timestamp"],16)
    canonical = set()
    for log in logs:
        block = node.cache[identifier("eth_getBlockByNumber",[log["blockNumber"],False])]
        assert block["hash"] == log["blockHash"] and int(block["timestamp"],16) == int(log["topics"][1],16)
        assert cutoff < int(block["timestamp"],16) <= tip["timestamp"] and not log["removed"]
        event_id = (block["hash"],int(log["logIndex"],16))
        assert event_id not in canonical
        canonical.add(event_id)
    return len(canonical)


def check(binary, number, verify):
    market, capital, target = SAMPLES[number]
    with NextBlock(number) as node, tempfile.TemporaryDirectory() as temp:
        if verify:
            rpc = Rpc(verify)
            for key, expected in node.additions.items():
                method, params = json.loads(key)
                assert compact(method, params, rpc.read(method,params)) == expected, key
        path = Path(temp)
        config = path/"run.conf"
        source = f"rpc=http://127.0.0.1:{node.server_port}\n"
        common = f"market={market}\ncapital={capital}\ntarget={target}\nrecording=paper.jsonl\n"
        config.write_text("mode=paper-trading\n" + source + "journal=paper.gz\n" + common)
        worker = threading.Thread(target=node.serve_forever)
        worker.start()
        try:
            with subprocess.Popen([binary,"--config",config],cwd=path,text=True,
                                  stdout=subprocess.PIPE, stderr=subprocess.PIPE) as process:
                deadline = time.monotonic() + 90
                while not node.waiting.wait(.1):
                    if process.poll() is not None or time.monotonic() > deadline:
                        process.kill()
                        raise AssertionError((process.communicate(),node.errors))
                process.send_signal(signal.SIGINT)
                stdout, stderr = process.communicate(timeout=10)
                assert process.returncode == 0 and not node.errors, (stdout,stderr,node.errors)
        finally:
            node.shutdown()
            worker.join()
        def journal(name):
            return list(map(json.loads,gzip.decompress((path/name).read_bytes()).splitlines()))
        head,*events = journal("paper.gz")
        assert head["initial_position"]["open"] and head["start_block"]["number"] == number
        event = events[-1]
        assert event["kind"] == "end_block" and event["block"]["number"] == number+1
        assert event["block"]["parent_hash"] == head["start_block"]["hash"]
        assert event["decision"] and event["exit_quote"], event
        assert event["decision"]["liquidation_probability"] is not None
        trades = verify_history(node,event)
        expected = {
            22_516_665: (1180, 0.6007768251812547, 0.9116248520223847, "9868308681", "10012205556"),
            24_200_000: (511, 0.0010050842457162198, 0.9146803698492166, "98333421", "98709220"),
        }
        count, ltv, upper, exit_value, hold_value = expected[number]
        decision = event["decision"]
        assert trades == count and decision["action"] == "hold" and not event["created_order"]
        assert math.isclose(decision["ltv"],ltv,rel_tol=1e-12)
        assert math.isclose(decision["upper_ltv"],upper,rel_tol=1e-10)
        assert decision["early_exit_usdc"] == exit_value and decision["hold_to_maturity_usdc"] == hold_value
        assert decision["liquidation_probability"] == 0 and "хвоста" in event["observed_risk"]["warning"]
        config.write_text("mode=backtest\njournal=replay.gz\n" + common)
        subprocess.run([binary,"--config",config],cwd=path,text=True,check=True,capture_output=True,timeout=30)
        assert journal("replay.gz")[1:] == events
        print(json.dumps(dict(block=number+1,implied_rate_events=trades,decision=event["decision"]),ensure_ascii=False))


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("binary",type=Path)
    parser.add_argument("--height",type=int,choices=SAMPLES)
    parser.add_argument("--verify-rpc",help="Дополнительно сверить каждый сохранённый ответ с архивным узлом")
    args = parser.parse_args()
    for block in [args.height] if args.height else SAMPLES:
        check(args.binary.resolve(),block,args.verify_rpc)
