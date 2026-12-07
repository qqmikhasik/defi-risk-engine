#!/usr/bin/env python3
"""FR-MODE-02, FR-RISK-11/15. Независимая сверка реальной записи paper для PT/USDC."""
import argparse
from concurrent.futures import ThreadPoolExecutor
import gzip
import hashlib
import json
import os
import sys
import subprocess
import tempfile
from pathlib import Path

from protocol_snapshot import MORPHO, Rpc
from protocol_oracle_history import calldata, words
from protocol_meta import ACTIVE_MARKET, MARKET_ID, ROOT, ETH_USD, USDC_USD, SUSDE
from protocol_quotes import ROUTER, UNIV2

WAD = 10**18


def read_journal(path):
    with gzip.open(path, "rt", encoding="utf-8") as source:
        head, *events = (json.loads(line) for line in source)
    return head, events


def fetch_sample(rpc, entry):
    block, collateral = entry
    number, digest = block
    pin = {"blockHash": digest, "requireCanonical": True}
    header = rpc.read("eth_getBlockByNumber", [hex(number), True])
    if int(header["number"], 16) != number or header["hash"] != digest:
        raise ValueError(f"Канонический хеш не совпал на {number}")

    def call(target, selector, args, count):
        return words(rpc.read("eth_call", [{"to": target, "data": calldata(selector, *args)}, pin]), count)

    mid = int(MARKET_ID, 16)
    params = call(MORPHO, "2c3c9157", [mid], 5)
    state = call(MORPHO, "5c60e39a", [mid], 6)
    oracle = f"0x{params[2]:040x}"
    irm = f"0x{params[3]:040x}"
    if oracle != ROOT:
        raise ValueError("У рынка изменился корень оракула")
    rate, = call(irm, "8c00bf6b", params + state, 1)
    price, = call(oracle, "a035b1fe", [], 1)
    sell = call(ROUTER, "31562d05", [int(ACTIVE_MARKET, 16), collateral, int(SUSDE, 16)], 5)
    base, usdc, _ = call(UNIV2, "0902f1ac", [], 3)
    prices = sorted(int(tx["gasPrice"], 16) for tx in header["transactions"])
    eth_feed = call(ETH_USD, "feaf968c", [], 5)
    stable_feed = call(USDC_USD, "feaf968c", [], 5)
    return dict(number=number, hash=digest, timestamp=int(header["timestamp"], 16),
                assets=state[2], shares=state[3], updated=state[4], rate=rate, price=price,
                collateral=collateral, pt_to_base=sell[0], base_reserve=base, usdc_reserve=usdc,
                gas_price=prices[len(prices)//2], eth_usd=eth_feed[1], usdc_usd=stable_feed[1])


def collect(recording, rpc_url):
    records = [json.loads(line) for line in recording.read_bytes().splitlines()]
    headers = []
    collateral = {}
    for item in records:
        if not isinstance(item, list):
            continue
        req, reply = item
        if reply[:2] == ["EVENT", "end_block"] and reply[6] == "none":
            headers.append((int(reply[2]), reply[3]))
        if req[0] == "QUOTE" and req[2] == "pt_to_base":
            collateral.setdefault(req[1], int(req[3]))
    sample = [(head, collateral[head[1]]) for head in headers if head[1] in collateral][:10]
    if len(sample) != 10:
        raise ValueError("В записи менее десяти блоков с котировками выхода")
    with ThreadPoolExecutor(max_workers=2) as pool:
        return list(pool.map(lambda item: fetch_sample(Rpc(rpc_url), item), sample))


def verify(paper, replay, reference, recording, *, archived_paper=False):
    lines = recording.read_bytes().splitlines(keepends=True)
    if json.loads(lines[-1]) != {"sha256": hashlib.sha256(b"".join(lines[:-1])).hexdigest()}:
        raise ValueError("Неверная контрольная сумма записи RPC")
    head, events = read_journal(paper)
    repeat, second = read_journal(replay)
    if archived_paper:
        compare_original(events, second)
    else:
        assert second == events
    assert head["initial_position"] == repeat["initial_position"]
    assert head["opening_costs"] == repeat["opening_costs"]
    blocks = [e for e in events if e["kind"] == "end_block"]
    chain = [head["start_block"]] + [e["block"] for e in blocks]
    for prev, curr in zip(chain, chain[1:]):
        assert curr["parent_hash"] == prev["hash"] and curr["number"] == prev["number"] + 1
    assert chain[-1]["timestamp"] - chain[0]["timestamp"] >= 900
    assert head["initial_position"]["open"] and all(e["position"]["open"] for e in events)
    by_hash = {e["block"]["hash"]: e for e in blocks}
    assert len(reference) == len({r["hash"] for r in reference}) == 10
    # Независимый целочисленный расчёт процентов Morpho за 16 часов в WAD.
    max_rate = 4 * (2 * WAD // (365 * 86400))
    first_term = max_rate * (16 * 3600)
    second_term = first_term * first_term // (2 * WAD)
    third_term = second_term * first_term // (3 * WAD)
    expected_upper = 0.915 * 0.95 * WAD / (WAD + first_term + second_term + third_term)
    decisions = [e["decision"] for e in events if e["decision"]]
    assert len(decisions) == 61
    assert all(abs(d["upper_ltv"] - expected_upper) < 1e-12 for d in decisions)
    for r in reference:
        e = by_hash[r["hash"]]
        position, decision = e["position"], e["decision"]
        assert r["number"] == e["block"]["number"] and r["timestamp"] == e["block"]["timestamp"]
        assert int(e["observed_oracle_price"]) == r["price"]
        x = r["rate"] * (r["timestamp"] - r["updated"])
        sq = x*x//(2*WAD)
        grown = r["assets"] + r["assets"] * (x + sq + sq*x//(3*WAD)) // WAD
        debt = -(-(int(position["borrow_shares"]) * (grown+1)) // (r["shares"]+10**6))
        assert debt == int(position["debt_usdc"]) and int(position["collateral_pt"]) == r["collateral"]
        swap = 997 * r["pt_to_base"]
        proceeds = swap * r["usdc_reserve"] // (1000 * r["base_reserve"] + swap)
        # Историческая калибровка gasUsed; обе котировки уже включают сборы пулов.
        num = 990824 * r["gas_price"] * r["eth_usd"] * 10**6
        den = WAD * r["usdc_usd"]
        gas = -(-num // den)
        assert int(e["exit_quote"]["base_amount"]) == r["pt_to_base"]
        assert int(e["exit_quote"]["usdc_amount"]) == proceeds
        assert int(decision["early_exit_usdc"]) == int(position["cash_usdc"]) + proceeds - debt - gas
    print(f'{len(blocks)} последовательных блоков, {chain[-1]["timestamp"]-chain[0]["timestamp"]} с, '
          f'10/10 цен, долгов и стоимостей выхода; {len(events)} событий совпали при повторе.')


def captured_source():
    """Повтор HTTP-наблюдений через тот же диалог paper-режима, без внешней сети."""
    from market_stream import Replay, records_from_stdin, reply_to_stdout
    capture = Replay(Path(os.environ["DRE_ACCEPTANCE_RECORDING"]))
    for request in records_from_stdin():
        reply_to_stdout(capture.respond(["INIT"] if request[0] == "INIT" else request))


def compare_original(original, current):
    """Разрешены только введённые после сеанса пояснения и нулевая стоимость hold."""
    assert len(original) == len(current)
    for left, right in zip(original, current):
        right = dict(right)
        if "risk_basis" not in left:
            right.pop("risk_basis", None)
        if left["decision"] and left["decision"]["action"] == "hold":
            before = dict(left["decision"])
            after = dict(right["decision"])
            if before["estimated_costs"] != after["estimated_costs"]:
                assert all(int(v) == 0 for v in after["estimated_costs"].values())
                before.pop("estimated_costs")
                after.pop("estimated_costs")
            left = {**left, "decision": before}
            right["decision"] = after
        assert left == right, (left["sequence"], [k for k in left if left[k] != right.get(k)])


def verify_archived_binary(binary, recording, reference, journal, fixture_binary=None):
    """Штатный CLI повторяет сохранённую доставку в пустом каталоге."""
    with tempfile.TemporaryDirectory() as work:
        directory = Path(work)
        replay = directory / "replay.jsonl.gz"
        config = directory / "run.conf"
        config.write_text(f"mode=backtest\nmarket={MARKET_ID}\ncapital=100\ntarget=0.5\ndepeg=0.05\n"
                          f"recording={recording.resolve()}\njournal={replay}\n", encoding="utf-8")
        subprocess.run([str(binary.resolve()), "--config", str(config)], cwd=work, check=True,
                       stdout=subprocess.DEVNULL)
        values = [json.loads(line) for line in reference.read_bytes().splitlines()]
        if fixture_binary is None:
            verify(journal, replay, values, recording, archived_paper=True)
            return
        paper_copy = directory / "paper-copy.jsonl.gz"
        config.write_text(f"mode=paper-trading\nmarket={MARKET_ID}\ncapital=100\ntarget=0.5\ndepeg=0.05\n"
                          f"rpc=http://captured.invalid\njournal={paper_copy}\n", encoding="utf-8")
        env = {**os.environ, "DRE_FIXTURE_SOURCE": str(Path(__file__).resolve()),
               "DRE_FIXTURE_FLAG": "--captured-source", "DRE_ACCEPTANCE_RECORDING": str(recording.resolve())}
        subprocess.run([str(fixture_binary.resolve()), "--config", str(config)], cwd=work, check=True,
                       stdout=subprocess.DEVNULL, env=env)
        compare_original(read_journal(journal)[1], read_journal(paper_copy)[1])
        verify(paper_copy, replay, values, recording)


if __name__ == "__main__":
    if sys.argv[1:] == ["--captured-source"]:
        captured_source()
        sys.exit(0)
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("recording", type=Path)
    parser.add_argument("--rpc", help="Второй провайдер для нового чтения десяти блоков")
    parser.add_argument("--reference", type=Path, help="Фиксированные значения независимого узла")
    parser.add_argument("--paper", type=Path)
    parser.add_argument("--replay", type=Path)
    parser.add_argument("--binary", type=Path)
    parser.add_argument("--fixture-binary", type=Path, help="Дополнительная сверка paper с тестовым источником")
    opts = parser.parse_args()
    if opts.rpc:
        for row in collect(opts.recording, opts.rpc):
            print(json.dumps(row, separators=(",", ":"), sort_keys=True))
    elif opts.binary and opts.reference and opts.paper:
        verify_archived_binary(opts.binary, opts.recording, opts.reference, opts.paper, opts.fixture_binary)
    elif opts.reference and opts.paper and opts.replay:
        values = [json.loads(line) for line in opts.reference.read_bytes().splitlines()]
        verify(opts.paper, opts.replay, values, opts.recording)
    else:
        parser.error("Укажите --rpc или --reference, --paper, --replay")
