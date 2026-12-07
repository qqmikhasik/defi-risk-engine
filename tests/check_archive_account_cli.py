#!/usr/bin/env python3
"""FR-RISK-05/К2, FR-EXEC-03/К1. Публичный счёт в штатном live CLI на архивном wire."""

from fractions import Fraction
import gzip
import hashlib
import json
import math
import os
from pathlib import Path
import shlex
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tools"))
from market_stream import Delivery, Header, records_from_stdin, reply_to_stdout, wire_event
from protocol_history_test import WAD, reference

BLOCKS = list(range(22720446, 22720456))
VERSION = "archive-public-account-v1"
ARCHIVE_RPC = "https://archive-fixture.invalid"
DIGESTS = {
    "snapshots.jsonl": "450b87c35bdf9b09e53b071f324e43e03946cd4703caa5bf9aea6031e419d83d",
    "quotes-v1.jsonl": "d6d5acbc19f15ea199b8fb7c69600e084bb552e685106be8ed213c2a83025b55",
    "oracle-v1.jsonl": "bbbdece3f36723e265551882a286072104b4f484c6fab24e7edf0122a409cde0",
}


def load_archive():
    directory = ROOT / "data/protocol_morpho"
    contents = {}
    combined = hashlib.sha256()
    for name, digest in DIGESTS.items():
        raw = (directory / name).read_bytes()
        assert hashlib.sha256(raw).hexdigest() == digest, name
        combined.update(name.encode("ascii") + b"\0" + raw)
        contents[name] = [json.loads(line) for line in raw.splitlines()]

    snapshots = contents["snapshots.jsonl"]
    assert [data["block_number"] for data in snapshots] == BLOCKS
    assert len({(data["account"], data["market_id"]) for data in snapshots}) == 1
    assert all(right["parent_hash"] == left["block_hash"] for left, right in zip(snapshots, snapshots[1:]))
    routes = {data["block_number"]: data for data in contents["quotes-v1.jsonl"]}
    assert sorted(routes) == BLOCKS
    oracles = {data["block_number"]: data for data in contents["oracle-v1.jsonl"]}
    paired = []
    for data in snapshots:
        number = data["block_number"]
        oracle, route = oracles[number], routes[number]
        sell, swap = route["pt_to_base"], route["base_to_usdc"]
        assert data["block_hash"] == oracle["block_hash"] == sell["block_hash"] == swap["block_hash"]
        assert data["timestamp"] == oracle["timestamp"] and data["oracle_price"] == oracle["price"]
        assert data["expiry"] == oracle["expiry"] and data["twap_seconds"] == oracle["twap_seconds"]
        assert sell["amount_in"] == data["collateral"] and sell["amount_out"] == swap["amount_in"]
        assert sell["token_in"] == data["collateral_token"] and sell["token_out"] == swap["token_in"]
        assert swap["token_out"] == data["loan_token"]
        paired.append((data, oracle, route))
    return paired, combined.hexdigest()


def archive_header(data):
    return Header(data["block_number"], data["block_hash"], data["parent_hash"], data["timestamp"])


def observation(data, oracle):
    return dict(data, twap_cumulative_before=oracle["cumulative_before"],
                twap_cumulative_now=oracle["cumulative_now"],
                twap_sy_index=oracle["sy_index"], twap_py_index=oracle["py_index_stored"],
                twap_index_cached=int(oracle["cache_index"] and oracle["py_last_block"] == oracle["block_number"]),
                twap_scale=oracle["scale"])


def serve_archive():
    paired, digest = load_archive()
    first, first_oracle, _ = paired[0]
    initial = archive_header(first)
    events = [Delivery("interrupted", initial, issue="disconnected"),
              Delivery("recovered", initial, observation=observation(first, first_oracle))]
    for previous, (data, oracle, _) in zip(paired, paired[1:]):
        events.append(Delivery("end_block", archive_header(data), observation=observation(data, oracle),
                               parent_timestamp=previous[0]["timestamp"]))

    replies = {}
    expected_requests = []
    for data, _, route in paired:
        hash_ = data["block_hash"]
        for leg in ("pt_to_base", "base_to_usdc"):
            quote = route[leg]
            request = ("QUOTE", hash_, leg, quote["amount_in"])
            expected_requests.append(request)
            replies[request] = ["QUOTE", quote["amount_out"], "-", "0"]
        # Снимки и котировки архива не включают ряд сделок и расходы для нового прогноза.
        request = ("HISTORY", hash_, str(14 * 86400))
        expected_requests.append(request)
        replies[request] = ["HISTORY", "-"]

    seen = []
    next_event = iter(events)
    for request in records_from_stdin():
        if request == ["META"]:
            reply_to_stdout(["META", VERSION, digest])
        elif request == ["INIT", "live", first["market_id"], first["account"], ARCHIVE_RPC]:
            reply_to_stdout(wire_event(Delivery("start", initial, observation=observation(first, first_oracle))))
        elif request == ["ACCEPT"]:
            reply_to_stdout(["ACCEPTED"])
        elif request == ["NEXT"]:
            event = next(next_event, None)
            if event is None:
                assert seen == expected_requests, (seen, expected_requests)
                reply_to_stdout(["EOF"])
            else:
                reply_to_stdout(wire_event(event))
        else:
            key = tuple(request)
            assert key in replies, request
            seen.append(key)
            reply_to_stdout(replies[key])


def fixture_environment(directory, fixture_file=__file__):
    lift = directory / "bin"
    lift.mkdir()
    shim = lift / "python3"
    production = shlex.quote(str(ROOT / "tools/market_stream.py"))
    test_file = shlex.quote(str(Path(fixture_file).resolve()))
    python = shlex.quote(sys.executable)
    shim.write_text("#!/bin/sh\n"
                    f'if [ "$#" -eq 2 ] && [ "$1" = "-B" ] && [ "$2" = {production} ]; then\n'
                    f'    exec {python} -B {test_file} --fixture\n'
                    "fi\nexit 124\n", encoding="utf-8")
    shim.chmod(0o700)
    return {**os.environ, "PATH": str(lift) + os.pathsep + os.environ.get("PATH", "")}


def verify(binary, directory):
    paired, digest = load_archive()
    first = paired[0][0]
    config = directory / "archive-live.conf"
    config.write_text(f"mode=live\nmarket={first['market_id']}\naccount={first['account']}\n"
                      f"rpc={ARCHIVE_RPC}\n", encoding="utf-8")
    result = subprocess.run([str(binary), "--config", str(config)], cwd=directory,
                            env=fixture_environment(directory), capture_output=True,
                            encoding="utf-8", timeout=30, check=False)
    assert result.returncode == 0, (result.stdout, result.stderr)
    assert "Фактор риска: implied rate Pendle." in result.stdout.splitlines()
    with gzip.open(directory / "decisions.jsonl.gz", "rt", encoding="utf-8") as journal:
        header, interruption, *events = map(json.loads, journal)
    assert header["settings"]["mode"] == "live" and header["settings"]["account"] == first["account"]
    assert header["dataset_version"] == VERSION and header["dataset_sha256"] == digest
    assert header["start_block"]["hash"] == first["block_hash"]
    assert int(header["initial_position"]["debt_usdc"]) == reference(first)[0]
    assert int(header["initial_position"]["collateral_pt"]) == int(first["collateral"])
    assert all(amount == "0" for amount in header["opening_costs"].values())
    assert interruption["kind"] == "interrupted" and interruption["block"]["hash"] == first["block_hash"]
    assert len(events) == len(paired) == 10
    assert [row["kind"] for row in events] == ["recovered", *(["end_block"] * 9)]

    for event, (data, _, route) in zip(events, paired):
        block = event["block"]
        keys = (("number", "block_number"), ("hash", "block_hash"), ("timestamp", "timestamp"))
        assert all(block[key] == data[source] for key, source in keys), event
        debt, value, _, _ = reference(data)
        assert int(event["observed_oracle_price"]) == int(data["oracle_price"])
        assert int(event["oracle_collateral_usdc"]) == value
        assert int(event["position"]["collateral_pt"]) == int(data["collateral"])
        assert int(event["position"]["debt_usdc"]) == debt
        risk = event["observed_risk"]
        expected_ltv = Fraction(debt, value)
        expected_hf = Fraction(value * int(data["lltv_wad"]), debt * WAD)
        assert math.isclose(risk["ltv"], expected_ltv, rel_tol=1e-12), (block, risk, expected_ltv)
        assert math.isclose(risk["health_factor"], expected_hf, rel_tol=1e-12), (block, risk, expected_hf)
        assert event["exit_quote"] == {
            "base_amount": route["pt_to_base"]["amount_out"],
            "usdc_amount": route["base_to_usdc"]["amount_out"],
            "pt_amount": None, "direction": "sell_pt", "fallbacks": [],
        }, event
        assert event["unavailable_leg"] is None
        assert event["decision"] is None and event["operations"] == [], event
        assert "Нет подтверждённой истории для прогноза TWAP" in event["reason"], event

    print("10/10 архивных LTV и health factor, 20/20 архивных котировок, обе суммы журнала совпали")


if __name__ == "__main__":
    if sys.argv[1:] == ["--fixture"]:
        serve_archive()
    else:
        with tempfile.TemporaryDirectory() as scratch:
            verify(Path(sys.argv[1]).resolve(), Path(scratch))
