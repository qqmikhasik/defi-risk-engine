"""Проверка FR-POS-12/К3, FR-POS-06/К2, FR-RISK-18/К2 без обращения к сети."""
import json
from pathlib import Path
import sys
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "tools"))
from aave_source import BPS, KNOWN, MAX, WAD, discount_upper, evaluate, read_position
from protocol_oracle_history import calldata
from aave_source import POOL, PROVIDER


def position(collateral, debt, revision=12, implementation=None):
    return dict(collateral=collateral * 10**18, debt=debt * 10**6, pt_unit=10**18,
                debt_unit=10**6, pt_price=10**8, usdc_price=10**8,
                lt_bps=9000, bonus_bps=10500, revision=revision,
                implementation=implementation or KNOWN[revision],
                account_hf=0, account_lt=9000, account_collateral=collateral * 10**8,
                account_debt=debt * 10**8)


class AaveTest(unittest.TestCase):
    def test_backup_rpc_retains_pinned_request(self):
        from unittest.mock import patch
        from aave_source import AaveRpc

        calls = []
        block = {"blockHash": "0x" + "12" * 32, "requireCanonical": True}
        query = [{"to": POOL, "data": "0x12345678"}, block]

        def read(node, method, params):
            calls.append((node.url, method, params))
            if method == "eth_chainId":
                return "0x5" if node.url == "foreign" else "0x1"
            if node.url == "first":
                raise ConnectionError("Отключение")
            return "0x42"

        with patch("aave_source.AaveNode.read", read):
            rpc = AaveRpc("first,foreign,last")
            self.assertEqual(rpc.read("eth_call", query), "0x42")
            self.assertEqual(rpc.read("eth_call", query), "0x42")
        self.assertEqual([url for url, method, _ in calls if method == "eth_call"],
                         ["first", "last", "last"])
        self.assertTrue(all(params == query for _, method, params in calls if method == "eth_call"))

    def test_partial_network_delivery_resumes_with_canonical_ancestor(self):
        from tempfile import TemporaryDirectory
        from unittest.mock import patch
        from aave_source import network_rows
        from network_checkpoint import NetworkCheckpoint

        one = dict(number=100, hash="first")
        two = dict(number=101, hash="orphan")
        reorg = ("REORG", 100, "first")
        replacement = dict(number=101, hash="canonical")
        request = ["QUOTE", "first", "1", "200"]
        identity = ["OPEN", "paper-trading", "pt", None]
        with TemporaryDirectory() as tmp:
            path = Path(tmp) / "source.sqlite"
            checkpoint = NetworkCheckpoint(path)
            checkpoint.identity(identity, "aave-v3", None)
            with patch("aave_source.stream", return_value=iter([one, two, reorg])):
                rows = network_rows(None, "pt", None, checkpoint)
                self.assertEqual(next(rows), one)
                self.assertEqual(checkpoint.exchange(request, lambda: ["199"]), ["199"])
                self.assertEqual(next(rows), two)
                self.assertEqual(next(rows), reorg)
            checkpoint.close()

            checkpoint = NetworkCheckpoint(path)
            try:
                checkpoint.identity(identity, "aave-v3", None)
                with patch("aave_source.stream", return_value=iter([replacement])) as fresh:
                    rows = network_rows(None, "pt", None, checkpoint)
                    self.assertEqual(next(rows), one)
                    self.assertEqual(checkpoint.exchange(request, lambda: self.fail("Повторный RPC")), ["199"])
                    self.assertEqual(next(rows), two)
                    self.assertEqual(next(rows), reorg)
                    fresh.assert_not_called()
                    self.assertEqual(next(rows), replacement)
                    fresh.assert_called_once_with(None, "pt", None, headers={100: "first"}, interrupted=True)
            finally:
                checkpoint.close()

    def test_unknown_revision_uses_strict_crossing(self):
        for mode in ("live", "backtest", "paper-trading"):
            actual = []
            for percent in (101, 100, 99, 98):
                row = position(percent, 90, implementation="0x" + "ab" * 20)
                row["account_hf"] = percent * WAD // 100
                hf, _, _, _, known, action, _, _ = evaluate(row, mode)
                self.assertEqual(hf, row["account_hf"])
                self.assertFalse(known)
                actual.append(action)
            self.assertEqual(actual, ["none", "none"] + ["warn" if mode == "live" else "assumed_full"] * 2)

    def test_known_revision_partial_or_full(self):
        for revision in KNOWN:
            row = position(10000, 9500, revision)
            self.assertEqual(evaluate(row, "backtest")[-3:], ("full", 9500 * 10**6, 9975 * 10**18))
            row = position(10000, 9200, revision)
            self.assertEqual(evaluate(row, "paper-trading")[-3:], ("partial", 4600 * 10**6, 4830 * 10**18))
            row["collateral"] -= 4830 * 10**18
            row["debt"] -= 4600 * 10**6
            hf, *_ = evaluate(row, "paper-trading")
            self.assertEqual(hf, 1011521739130434782)

    def test_no_debt_and_full_collateral(self):
        row = position(100, 0)
        self.assertEqual(evaluate(row, "backtest")[0], MAX)
        self.assertEqual(evaluate(row, "backtest")[-3:], ("none", 0, 0))
        row = position(100, 160)
        self.assertEqual(evaluate(row, "backtest")[-3:], ("full", 95238096, 100 * 10**18))

    def test_replay_transport_all_modes(self):
        from aave_cli_test import create_fixture
        import subprocess
        import tempfile
        with tempfile.TemporaryDirectory() as tmp:
            market, db = create_fixture(Path(tmp))
            for mode in ("live", "paper-trading", "backtest"):
                command = [sys.executable, "-B", str(Path(__file__).resolve().parents[1] / "tools/aave_source.py"),
                           mode, market, str(db), "", "--replay"]
                result = subprocess.run(command, check=True, capture_output=True, text=True)
                lines = [line.split("\t") for line in result.stdout.splitlines()]
                self.assertEqual(lines[0][0:2], ["META", "synthetic-aave-k3"])
                self.assertEqual(len({len(line) for line in lines[1:]}), 1)
                self.assertTrue(all(len(line) > 25 for line in lines[1:]))
                self.assertEqual([r[13] for r in lines[1:]], ["none"] * 4 + ["warn" if mode == "live" else "none"] * 2)
                self.assertEqual(lines[4][17:19], [str(9*WAD*975//(10*980)), "1"])

    def test_disconnect_backfill_and_same_height_reorganization(self):
        from unittest.mock import patch
        from aave_source import stream

        branch = 0
        def header(number):
            suffix = branch if number >= 104 else 0
            parent = branch if number > 104 else 0
            return dict(number=hex(number), hash=f"0x{number * 2 + suffix:064x}",
                        parentHash=f"0x{(number - 1) * 2 + parent:064x}")
        heads = iter([100, 101, 102, ConnectionResetError(), *([114] * 15)])
        class Node:
            def read(_, method, params):
                if method == "eth_blockNumber":
                    value = next(heads)
                    if isinstance(value, Exception):
                        raise value
                    return hex(value)
                return header(int(params[0], 16))
        with patch("aave_source.read_position", side_effect=lambda _, h, *args: h), \
                patch("aave_source.market_events", return_value=[]):
            events = stream(Node(), "", "", lambda _: None)
            self.assertEqual([int(next(events)["number"], 16) for _ in range(3)], [100, 101, 102])
            self.assertEqual(next(events), ("INTERRUPTED", 102, header(102)["hash"]))
            self.assertEqual([int(next(events)["number"], 16) for _ in range(12)], list(range(103, 115)))
            self.assertEqual(next(events), ("RECOVERED", 114, header(114)["hash"]))
            branch = 1
            self.assertEqual(next(events), ("REORG", 103, header(103)["hash"]))
            self.assertEqual(next(events)["hash"], header(104)["hash"])

    def test_discount_step(self):
        expected = (9 * WAD * 975) // (10 * 980)
        self.assertEqual(discount_upper(9000, 4 * WAD // 100, WAD // 100, 31536000 // 2), expected)

    def test_all_market_events_on_pinned_block(self):
        from aave_events import FACTORIES, SWAP, TRANSFER, market_events
        from aave_source import USDC
        block = "0x" + "11" * 32
        def addr(n): return f"0x{n:040x}"
        def word(n): return f"0x{n:064x}"
        pt, market, feed, oracle = (addr(n) for n in (1, 2, 3, 4))
        factory = sorted(FACTORIES)[0]
        def log(index, emitter, topics):
            return dict(logIndex=hex(index), blockNumber="0x64", blockHash=block,
                        address=emitter, topics=topics, data="0x")
        reserve = log(2, POOL, [word(42), word(int(USDC, 16))])
        transfer = log(7, pt, [TRANSFER, word(2), word(99)])
        trade = log(8, market, [SWAP, word(9), word(5)])
        discount = log(9, feed, [word(55)])
        foreign = log(10, POOL, [word(42), word(999)])
        responses = {(oracle, "92bf2be0"): [5], (PROVIDER, "631adfca"): [6],
                     (market, "2c8ce6bc"): [12, 1, 13],
                     (factory, "58e6309f"): [1]}
        class Node:
            def read(_, method, params):
                if method == "eth_call":
                    self.assertEqual(params[1], dict(blockHash=block, requireCanonical=True))
                    values = responses[params[0]["to"], params[0]["data"][2:10]]
                    return "0x" + "".join(f"{value:064x}" for value in values)
                self.assertEqual(method, "eth_getLogs")
                self.assertEqual(params[0]["blockHash"], block)
                if "address" in params[0]:
                    return [discount, reserve, reserve, transfer, foreign]
                self.assertEqual(params[0]["topics"], [SWAP])
                return [trade]
        row = dict(hash=block, number=100, event_sources=[oracle, feed, addr(7), addr(8)])
        events = market_events(Node(), row, pt, USDC, POOL, PROVIDER)
        self.assertEqual([(r["index"], r["address"]) for r in events], [(2, POOL), (8, market), (9, feed)])

    def test_pinned_emode_input(self):
        pt, debt = "0x" + "11" * 20, "0x" + "22" * 20
        acc, atoken, oracle = "0x" + "33" * 20, "0x" + "44" * 20, "0x" + "55" * 20
        block_hash = "0x" + "ef" * 32
        header = {"hash": block_hash, "number": "0x10", "timestamp": "0x100", "parentHash": "0x" + "fe"*32}
        cfg = (18 << 48) | (10500 << 32) | (8000 << 16)
        coll = [cfg, 0, 0, 0, 0, 0, 0, 3, int(atoken, 16), 0, 0, 0, 0, 0, 0]
        loan = [6 << 48, 0, 0, 0, 0, 0, 0, 5, 0, 0, int(debt, 16), 0, 0, 0, 0]
        from aave_source import USDC
        responses = {(oracle,calldata("92bf2be0",int(pt,16))):[int(oracle,16)],(POOL,calldata("0148170e")):[12],(POOL,calldata("35ea6a75",int(pt,16))):coll,
                     (POOL,calldata("35ea6a75",int(USDC,16))):loan,(POOL,calldata("eddf1b79",int(acc,16))):[2],
                     (POOL,calldata("4417a583",int(acc,16))):[(1<<7)|(1<<10)],
                     (POOL,calldata("b0771dba",2)):[1<<3],(POOL,calldata("b286f467",2)):[8800,9000,10300],
                     (PROVIDER,calldata("fca513a8")):[int(oracle,16)],(oracle,calldata("b3596f07",int(pt,16))):[10**8],
                     (oracle,calldata("b3596f07",int(USDC,16))):[10**8],(atoken,calldata("70a08231",int(acc,16))):[101*10**18],
                     (debt,calldata("70a08231",int(acc,16))):[90*10**6],
                     (POOL,calldata("bf92857c",int(acc,16))):[101*10**8,90*10**8,0,9000,8800,101*10**16]}

        class Node:
            def read(_, method, params):
                self.assertEqual(params[-1], dict(blockHash=block_hash, requireCanonical=True))
                if method == "eth_getCode": return "0x"
                if method == "eth_getStorageAt":
                    return "0x" + f"{int(KNOWN[12],16):064x}"
                r = responses[params[0]["to"],params[0]["data"]]
                return "0x" + "".join(f"{n:064x}" for n in r)
        out = read_position(Node(), header, pt, acc)
        self.assertEqual((out["lt_bps"],out["bonus_bps"],out["account_hf"]),(9000,10300,101*10**16))
        responses[POOL,calldata("b0771dba",2)] = [0]
        out = read_position(Node(), header, pt, acc)
        self.assertEqual((out["lt_bps"],out["bonus_bps"]),(8000,10500))


if __name__ == "__main__":
    unittest.main()
