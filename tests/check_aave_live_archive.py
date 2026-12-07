"""FR-MODE-03/04, FR-EXEC-04. Рекомендация Aave live для публичного счёта на блоке открытия."""
import argparse
import gzip
import json
from pathlib import Path
import signal
import subprocess
import tempfile
import threading

from check_aave_paper_archive import Archive, GAS_BLOCK, GAS_TX, HEIGHT, PT, ROOT, identifier
from protocol_snapshot import Rpc

DATA = ROOT / "data/protocol_aave/live-22470514.json.gz"


class AccountArchive(Archive):
    def __init__(self, rpc):
        super().__init__(None)
        self.capture = Rpc(rpc) if rpc else None
        self.calls = {} if rpc else json.loads(gzip.decompress(DATA.read_bytes()))

    def read(self, method, params):
        if method in ("eth_blockNumber", "eth_getBlockByNumber") or identifier(method, params) in self.cache:
            return super().read(method, params)
        if method != "eth_call" or params[-1] != {"blockHash": GAS_BLOCK, "requireCanonical": True}:
            raise ValueError(f"Вне разрешённых чтений архива: {method} {params}")
        key = identifier(method, params)
        if key not in self.calls:
            if not self.capture:
                raise ValueError(f"Нет архивного вызова: {key}")
            self.calls[key] = self.capture.read(method, params)
        return self.calls[key]


def check(binary, rpc, target, *, stale=False):
    with AccountArchive(rpc) as node, tempfile.TemporaryDirectory() as work:
        if stale:
            # Контрольный опыт на реальном архиве: сдвигается только updatedAt, цена прежняя.
            proxy = "0x3e7d1eab13ad0104d2750b8863b489d65364e32d"
            pin = dict(blockHash=GAS_BLOCK, requireCanonical=True)
            key = identifier("eth_call", [dict(to=proxy, data="0xfeaf968c"), pin])
            raw = node.cache[key]
            header = node.cache[identifier("eth_getBlockByNumber", [hex(HEIGHT), False])]
            old_time = int(header["timestamp"], 16) - 86_401
            node.cache[key] = raw[:194] + f"{old_time:064x}" + raw[258:]
        path = Path(work)
        receipt = node.cache[identifier("eth_getTransactionReceipt", [GAS_TX])]
        supply = next(row for row in receipt["logs"] if int(row["logIndex"], 16) == 335)
        account = "0x" + supply["topics"][2][-40:]
        cfg = path / "live.conf"
        cfg.write_text(f"mode=live\nmarket=aave-v3:{PT}\nrpc=http://127.0.0.1:{node.server_port}\n"
                       f"account={account}\ntarget={target}\njournal=live.gz\n")
        thread = threading.Thread(target=node.serve_forever)
        thread.start()
        try:
            with subprocess.Popen([binary, "--config", cfg], cwd=path, stdout=subprocess.PIPE,
                                  stderr=subprocess.PIPE, text=True) as proc:
                try:
                    for _ in range(1200):
                        if node.waiting.wait(.25):
                            break
                        if proc.poll() is not None:
                            raise AssertionError((proc.communicate(), node.errors))
                    else:
                        raise TimeoutError("Не получен конец архивного блока Aave")
                    proc.send_signal(signal.SIGINT)
                    stdout, errors = proc.communicate(timeout=10)
                    assert not proc.returncode and not node.errors, (stdout, errors, node.errors)
                finally:
                    if proc.poll() is None:
                        proc.kill()
                        proc.wait()
        finally:
            node.shutdown()
            thread.join()
        head, *events = map(json.loads, gzip.decompress((path/"live.gz").read_bytes()).splitlines())
        event = events[-1]
        if stale:
            assert event["issue"] == "stale_oracle_feed" and "устаревшее значение фида" in event["reason"]
            assert "устаревшее значение фида" in stdout, stdout
        assert event["kind"] == "end_block" and event["block"]["hash"] == GAS_BLOCK
        assert head["settings"]["mode"] == "live" and not any(e["operations"] for e in events)
        assert event["position"] == head["initial_position"] and event["position"]["open"]
        balances = [int(value, 16) for key, value in node.calls.items()
                    if json.loads(key)[1][0]["data"] == "0x70a08231" + account[2:].zfill(64)]
        assert sorted(balances) == sorted(int(event["position"][name]) for name in ("collateral_pt", "debt_usdc"))
        assert all(balances)
        if target == .9:
            assert event["decision"] is None and not event["recommendation"] and "8840" in event["reason"], event
            print("Aave: цель 0,9 отклонена по пределу заимствования 0,884")
            return
        expected = "hold" if target == .8 else "increase_leverage"
        assert event["decision"] and event["decision"]["action"] == expected, event
        if expected == "hold":
            assert event["recommendation"] == "Держать позицию"
        else:
            assert "Aave v3" in event["recommendation"] and "USDC" in event["recommendation"]
            assert event["decision"]["debt_amount_usdc"] in event["recommendation"]
        assert event["decision"]["hold_to_maturity_usdc"] is not None and event["exit_quote"], event
        assert event["recommendation"] in stdout or event["decision"]["action"] == "hold"
        print(json.dumps(dict(block=HEIGHT, position=event["position"], recommendation=event["recommendation"],
                              decision=event["decision"], live_calls=len(node.calls)), ensure_ascii=False))
        if rpc:
            raw = json.dumps(node.calls, sort_keys=True, separators=(",", ":")).encode()
            DATA.write_bytes(gzip.compress(raw, mtime=0))


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("binary", type=Path)
    parser.add_argument("--capture", metavar="ARCHIVE_RPC")
    args = parser.parse_args()
    check(args.binary.resolve(), args.capture, .8)
    check(args.binary.resolve(), None, .883)
    check(args.binary.resolve(), None, .9)
    check(args.binary.resolve(), None, .8, stale=True)
