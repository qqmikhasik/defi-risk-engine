#!/usr/bin/env python3
"""Синтетические проверки FR-DATA-02/03/07/08, FR-MODE-02/03/04/07."""

import json
from pathlib import Path
import sys
import tempfile
import unittest
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "tools"))
from market_stream import BlockStream, Recorder, Replay, UPDATE_IMPLIED_RATE, wire_event
from protocol_snapshot import MORPHO, ZERO


MARKET = "0x" + "03" * 32
PENDLE = "0x" + "11" * 20


def header(number, branch, parent_branch):
    return {
        "number": hex(number),
        "hash": f"0x{number:060x}{branch:04x}",
        "parentHash": f"0x{number - 1:060x}{parent_branch:04x}",
        "timestamp": hex(1000 + number * 12),
    }


class FakeNode:
    def __init__(self, blocks):
        self.blocks = {int(block["number"], 16): block for block in blocks}
        self.error = False
        self.methods = []
        self.logs = {}

    def read(self, method, parameters):
        self.methods.append(method)
        if self.error:
            raise OSError("синтетический обрыв")
        if method == "eth_chainId":
            return "0x1"
        if method == "eth_getBlockByNumber":
            selector = parameters[0]
            number = max(self.blocks) if selector == "latest" else int(selector, 16)
            return self.blocks[number]
        if method == "eth_getLogs":
            return self.logs.get(parameters[0]["blockHash"], [])
        raise AssertionError(f"Неожиданный вызов {method}")


def snapshot(node, market, account, number):
    assert market == MARKET and account == ZERO
    block = node.blocks[number]
    return {
        "block_hash": block["hash"],
        "loan_token": "0x" + "01" * 20,
        "collateral_token": "0x" + "05" * 20,
        "oracle": "0x" + "02" * 20,
        "base_feed": "0x" + "04" * 20,
        "pendle_market": PENDLE,
        "oracle_price": "1000000000000000000000000000000000000",
        "collateral": "0",
        "borrow_shares": "0",
        "total_borrow_assets": "500",
        "total_borrow_shares": "500000000",
        "last_update": int(block["timestamp"], 16),
        "borrow_rate_wad": "1000",
        "lltv_wad": "860000000000000000",
        "expiry": 10000000,
        "twap_seconds": 1800,
        "oracle_type": "pendle_pt_to_asset_twap",
    }


def log(block, index, address=PENDLE):
    return {"blockHash": block["hash"], "blockNumber": block["number"], "address": address,
            "logIndex": hex(index), "topics": [MARKET], "data": "0x", "removed": False}


class MarketStreamTest(unittest.TestCase):
    def test_checkpoint_resumes_inside_block_then_reconciles_fork(self):
        from network_checkpoint import NetworkCheckpoint

        first, second = header(100, 0, 0), header(101, 0, 0)
        node = FakeNode([first])
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / "cursor.sqlite"
            writer = NetworkCheckpoint(path)
            stream = BlockStream([node], MARKET, ZERO, read_snapshot=snapshot)
            writer.commit(stream, [(["INIT"], wire_event(stream.initial))])
            node.blocks[101] = second
            node.logs[second["hash"]] = [log(second, 8), log(second, 7)]
            event = stream.next()
            self.assertEqual(event.index, 8)
            writer.commit(stream, [(["NEXT"], wire_event(event))])
            writer.close()

            reader = NetworkCheckpoint(path)
            try:
                restored = BlockStream([node], MARKET, ZERO, read_snapshot=snapshot, checkpoint=reader)
                self.assertEqual(restored.next().index, 7)
                self.assertEqual(restored.next().kind, "end_block")
                node.blocks[101] = header(101, 1, 0)
                fork = restored.next()
                self.assertEqual((fork.kind, fork.ancestor), ("reorg", first["hash"]))
                self.assertEqual(restored.next().header.hash, node.blocks[101]["hash"])
            finally:
                reader.close()

    def test_redemption_reads_header_and_quote_at_one_hash(self):
        from market_stream import ReadOnlyRpc
        from protocol_quotes import quote_leg, MARKET as archive_market
        from protocol_snapshot import Rpc
        block = header(100, 0, 0)

        def respond(method, params):
            if method == "eth_getBlockByHash":
                self.assertEqual(params, [block["hash"], False])
                return block
            self.assertEqual(method, "eth_call")
            self.assertEqual(params[1], {"blockHash": block["hash"], "requireCanonical": True})
            value = 100 if params[0]["data"][:10] == "0xe184c9be" else 877
            return f"0x{value:064x}"

        with patch.object(Rpc, "read", side_effect=respond):
            rpc = ReadOnlyRpc("https://example.invalid")
            amount = quote_leg(rpc, block["hash"], archive_market, "redeem_pt", 900)
            self.assertEqual(amount["amount_out"], "877")

    def test_preserves_order_of_rpc_logs_and_ignores_duplicate_and_unrelated_morpho(self):
        first, second = header(100, 0, 0), header(101, 0, 0)
        node = FakeNode([first])
        stream = BlockStream([node], MARKET, ZERO, read_snapshot=snapshot)
        self.assertEqual(stream.initial.header.number, 100)
        node.blocks[101] = second
        node.logs[second["hash"]] = [log(second, 8), log(second, 7), log(second, 8),
                                     log(second, 9, MORPHO)]
        order = [(event.kind, event.index) for event in (stream.next(), stream.next(), stream.next())]
        self.assertEqual(order, [("log", 8), ("log", 7), ("end_block", None)])
        self.assertTrue(set(node.methods) <= {"eth_chainId", "eth_getBlockByNumber", "eth_getLogs"})

    def test_recovers_every_block_after_disconnect_and_marks_current_head(self):
        first = header(100, 0, 0)
        node = FakeNode([first])
        stream = BlockStream([node], MARKET, ZERO, read_snapshot=snapshot)
        node.error = True
        failure = stream.next()
        self.assertEqual((failure.kind, failure.issue, failure.header.number),
                         ("interrupted", "disconnected", 100))
        node.error = False
        for number in (101, 102, 103):
            node.blocks[number] = header(number, 0, 0)
        received = [stream.next() for _ in range(4)]
        self.assertEqual([(event.kind, event.header.number) for event in received],
                         [("end_block", 101), ("end_block", 102), ("end_block", 103),
                          ("recovered", 103)])

    def test_finds_reorg_ancestor_and_replays_new_branch(self):
        first, old = header(100, 0, 0), header(101, 1, 0)
        node = FakeNode([first])
        stream = BlockStream([node], MARKET, ZERO, read_snapshot=snapshot)
        node.blocks[101] = old
        self.assertEqual(stream.next().header.hash, old["hash"])

        replacement, tip = header(101, 2, 0), header(102, 2, 2)
        node.blocks.update({101: replacement, 102: tip})
        fork = stream.next()
        self.assertEqual((fork.kind, fork.ancestor), ("reorg", first["hash"]))
        self.assertEqual(stream.next().header.hash, replacement["hash"])
        self.assertEqual(stream.next().header.hash, tip["hash"])
        self.assertEqual(stream.next().kind, "recovered")

    def test_switches_from_failed_primary_to_reserve(self):
        first = header(100, 0, 0)
        primary, reserve = FakeNode([first]), FakeNode([first])
        stream = BlockStream([primary, reserve], MARKET, ZERO, read_snapshot=snapshot)
        primary.error = True
        reserve.blocks[101] = header(101, 0, 0)
        self.assertEqual(stream.next().issue, "disconnected")
        self.assertEqual(stream.next().header.number, 101)
        self.assertEqual(stream.next().kind, "recovered")

    def test_history_pins_baseline_and_keeps_canonical_hashes(self):
        class RateNode(FakeNode):
            def read(self, method, params):
                if method == "eth_call":
                    self.market_state_pin = params[1]
                    return "0x" + "0" * (8 * 64) + f"{55:064x}"
                if method == "eth_getLogs":
                    assert params[0]["address"] == PENDLE
                    assert params[0]["topics"] == [UPDATE_IMPLIED_RATE]
                    return list(self.trades)
                return super().read(method, params)

        blocks = [header(number, 0, 0) for number in range(1, 5)]
        node = RateNode(blocks)
        node.trades = []
        for number, index, rate in ((4, 8, 58), (3, 7, 57)):
            b = node.blocks[number]
            row = log(b, index)
            row["topics"] = [UPDATE_IMPLIED_RATE, f"0x{int(b['timestamp'], 16):064x}"]
            row["data"] = f"0x{rate:064x}"
            node.trades.append(row)
        stream = BlockStream([node], MARKET, ZERO, read_snapshot=snapshot)

        self.assertEqual(stream.implied_rates(blocks[-1]["hash"], 24), [
            (1024, "55", blocks[1]["hash"]), (1036, "57", blocks[2]["hash"]),
            (1048, "58", blocks[3]["hash"])])
        saved = node.trades
        node.trades = []
        checked = []
        def index_has_rates(market, first, last):
            checked.append((market, first, last))
            return True
        stream.index_has_rates = index_has_rates
        with self.assertRaisesRegex(ValueError, "пустое окно.*Blockscout"):
            stream.implied_rates(blocks[-1]["hash"], 24)
        self.assertEqual(checked, [(PENDLE, 3, 4)])
        stream.index_has_rates = lambda market, first, last: False
        self.assertEqual(len(stream.implied_rates(blocks[-1]["hash"], 24)), 1)
        node.trades = saved
        self.assertEqual(node.market_state_pin, {"blockHash": blocks[1]["hash"],
                                                 "requireCanonical": True})
        node.trades[1]["blockHash"] = blocks[0]["hash"]
        with self.assertRaisesRegex(ValueError, "каноническому блоку"):
            stream.implied_rates(blocks[-1]["hash"], 24)

    def test_wire_retains_raw_twap_observations_from_public_fixture(self):
        path = Path(__file__).resolve().parents[1] / "data/protocol_morpho/oracle-v1.jsonl"
        exact = json.loads(path.read_text(encoding="utf-8").splitlines()[0])
        first = header(exact["block_number"], 0, 0)
        stream = BlockStream([FakeNode([first])], MARKET, ZERO, read_snapshot=snapshot)
        stream.initial.observation.update(
            twap_cumulative_before=exact["cumulative_before"],
            twap_cumulative_now=exact["cumulative_now"],
            twap_sy_index=exact["sy_index"],
            twap_py_index=exact["py_index_stored"],
            twap_index_cached=0,
            twap_scale=exact["scale"],
        )
        values = wire_event(stream.initial)
        self.assertEqual(values[42:46], [exact[k] for k in (
            "cumulative_before", "cumulative_now", "sy_index", "py_index_stored")])
        self.assertEqual(values[47], exact["scale"])

    def test_recording_accepts_only_committed_records_and_verifies_digest(self):
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / "delivery.jsonl"
            with Recorder(path) as writer:
                writer.stage(["INIT"], ["START", MARKET])
                writer.accept()
                writer.stage(["NEXT"], ["EVENT", "100", "8"])
                writer.stage(["QUOTE", "100"], ["QUOTE", "200"])
                writer.accept()
                writer.stage(["NEXT"], ["EVENT", "100", "7"])

            replay = Replay(path)
            self.assertEqual(replay.respond(["INIT"]), ["START", MARKET])
            self.assertEqual(replay.respond(["NEXT"]), ["EVENT", "100", "8"])
            self.assertEqual(replay.respond(["QUOTE", "100"]), ["QUOTE", "200"])
            self.assertEqual(replay.respond(["NEXT"]), ["EOF"])
            lines = path.read_text(encoding="utf-8").splitlines(keepends=True)
            record = json.loads(lines[1])
            record[1][0] = "BROKEN"
            lines[1] = json.dumps(record) + "\n"
            path.write_text("".join(lines), encoding="utf-8")
            with self.assertRaisesRegex(ValueError, "SHA-256"):
                Replay(path)


if __name__ == "__main__":
    unittest.main()
