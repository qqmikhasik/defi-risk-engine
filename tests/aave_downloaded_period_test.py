"""FR-MODE-01/04. Независимый пересчёт операций и риска по фактическому июльскому архиву."""
import argparse
import hashlib
import json
from pathlib import Path
import sqlite3
import zlib

from check_aave_paper_archive import PT
from aave_source import read_position, discount_upper
from aave_paper import execution_quote, USDC, PROVIDER, POOL
from aave_events import market_events
from historical_rpc import ArchivedRpc, compact
from protocol_snapshot import Rpc, address
from protocol_oracle_history import calldata, words
from check_report import calculate_report, parse_journal, verify


def revision7_risk(supply, debt, row):
    collateral_base = supply * row["pt_price"] // row["pt_unit"]
    debt_base = debt * row["usdc_price"] // row["debt_unit"]
    threshold_value = (collateral_base * row["lt_bps"] + 5000) // 10000
    hf = (threshold_value * 10**18 + debt_base // 2) // debt_base
    return collateral_base, debt_base, hf


def check(manifest, log, report, last_block=22824252, account_rpc=None):
    fields = dict(line.split("=", 1) for line in manifest.read_text().splitlines())
    dataset = manifest.parent / fields["file"]
    digest = hashlib.sha256(dataset.read_bytes()).hexdigest()
    assert fields["sha256"] == digest
    rpc = ArchivedRpc()
    with sqlite3.connect(dataset.resolve().as_uri() + "?mode=ro", uri=True) as db:
        meta = dict(db.execute("SELECT key,value FROM metadata"))
        assert meta["chain"] == "1" and meta["complete"] == "1"
        for method, params, size, payload in db.execute("SELECT method,params,size,payload FROM responses"):
            raw = payload if len(payload) == size else zlib.decompress(payload)
            assert len(raw) == size
            rpc_method = "eth_getBlockByHash" if method == "dre_gasBlock" else method
            rpc.extend({compact([rpc_method, json.loads(params)]): json.loads(raw)})
    head, events = parse_journal(log)
    assert head["dataset_sha256"] == digest and head["provenance"] == "fixed_aave_rpc"
    capital = int(head["settings"]["capital_usdc"])
    opening = head["initial_position"]
    supply, debt = int(opening["collateral_pt"]), int(opening["debt_usdc"])
    blocks = [r for r in events if r["kind"] == "end_block"]
    assert [r["block"]["number"] for r in blocks] == list(range(22824251, last_block + 1))
    assert int(meta["first"]) == blocks[0]["block"]["number"]
    assert int(meta["last"]) == blocks[-1]["block"]["number"]
    expected_events = []
    initial_execution = None
    for end in blocks:
        b = end["block"]
        header = rpc.read("eth_getBlockByNumber", [hex(b["number"]), False])
        assert (b["hash"], b["timestamp"], b["parent_hash"]) == (header["hash"], int(header["timestamp"],16), header["parentHash"])
        row = read_position(rpc, header, PT, None)
        trading = row["execution"]
        if initial_execution is None:
            initial_execution = trading
            base, fee1, slip1, *_ = execution_quote(rpc, b["hash"], PT, "usdc_to_base", capital-trading["gas"]+debt)
            purchased, fee2, slip2, *_ = execution_quote(rpc, b["hash"], PT, "base_to_pt", base)
            assert purchased == supply
            assert head["opening_costs"] == dict(gas_usdc=str(trading["gas"]), protocol_fee_usdc=str(fee1+fee2),
                                                  slippage_usdc=str(slip1+slip2))
        else:
            expected_events.extend((b["hash"], x["index"]) for x in market_events(rpc,row,PT,USDC,POOL,PROVIDER))
        expected_events.append((b["hash"], None))
        raw_supply = supply*trading["supply_index"]//initial_execution["supply_index"]
        raw_debt = -(-debt*trading["borrow_index"]//initial_execution["borrow_index"])
        assert (int(end["position"]["collateral_pt"]), int(end["position"]["debt_usdc"])) == (raw_supply, raw_debt)
        assert row["revision"] == 7 and row["implementation"] == "0x9aeb8aaa1ca38634aa8c0c8933e7fb4d61091327"
        collateral_base, debt_base, hf = revision7_risk(raw_supply, raw_debt, row)
        assert abs(end["observed_risk"]["ltv"] - debt_base/collateral_base) < 1e-14
        if b["number"] == 22824251:
            # На том же хеше getUserAccountData подтверждает оба округления до последнего разряда.
            supply_actual, debt_actual = 214555462091712792949877, 187153556664
            reference = (21331246935095, 18713314195403, 1048705054346166920)
            assert revision7_risk(supply_actual, debt_actual, row) == reference
            if account_rpc:
                account = int("efaa0808630692a906309e7bc4361518cc0307db", 16)
                pin = dict(blockHash=header["hash"], requireCanonical=True)
                def view(source, target, selector, arg, size):
                    encoded = source.read("eth_call", [dict(to=target, data=calldata(selector, arg)), pin])
                    return words(encoded, size)
                a_token = address(view(rpc, POOL, "35ea6a75", int(PT,16), 15)[8])
                debt_token = address(view(rpc, POOL, "35ea6a75", int(USDC,16), 15)[10])
                node = Rpc(account_rpc)
                assert view(node, a_token, "70a08231", account, 1)[0] == supply_actual
                assert view(node, debt_token, "70a08231", account, 1)[0] == debt_actual
                values = view(node, POOL, "bf92857c", account, 6)
                assert (values[0],values[1],values[5]) == reference
        assert f"HF_wad={hf} " in end["reason"]
        assert abs(end["observed_risk"]["health_factor"] - hf/10**18) < 1e-14
        bound = discount_upper(row["lt_bps"], row["discount_rate_wad"], 10**16, row["maturity"]-b["timestamp"])
        assert abs(end["decision"]["upper_ltv"]-bound/10**18) < 1e-14
        base = execution_quote(rpc,b["hash"],PT,"pt_to_base",raw_supply)[0]
        sold = execution_quote(rpc,b["hash"],PT,"base_to_usdc",base)[0]
        assert int(end["exit_quote"]["usdc_amount"]) == sold and int(end["exit_quote"]["base_amount"]) == base
        assert end["decision"]["action"] == "hold" and not end["operations"]
    assert [(e["block"]["hash"], e.get("log_index")) for e in events] == expected_events
    actual = json.loads(report.read_text(encoding="utf-8").splitlines()[-1])
    verify(calculate_report(head,events), actual)
    assert int(actual["starting_equity_usdc"]) == capital
    assert actual["period_return"] == (int(actual["final_equity_usdc"])-capital)/capital
    assert (actual["covered_blocks"],actual["decisions"]) == (len(blocks), len(blocks))
    print(f"{len(events)} событий, {len(blocks)} блоков, {len(rpc.responses)} входов Ethereum, итог {actual['final_equity_usdc']}")


if __name__ == "__main__":
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("manifest", type=Path)
    p.add_argument("journal", type=Path)
    p.add_argument("report", type=Path)
    p.add_argument("--last-block", type=int, default=22824252)
    p.add_argument("--verify-account-rpc", help="Сверить пример реального счёта через архивный Ethereum RPC")
    args = p.parse_args()
    check(args.manifest, args.journal, args.report, args.last_block, args.verify_account_rpc)
