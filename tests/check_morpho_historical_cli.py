"""FR-MODE-01, FR-POS-05 и FR-RISK-04. Два рынка, котировки и отчёт штатного backtest."""
import gzip
import json
import math
from fractions import Fraction
from pathlib import Path
import sqlite3
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tools"))
from check_historical_cli import debt_expected
from check_report import calculate_report, parse_journal, verify
from archive_opening import ETH_USD, USDC_USD
from historical_rpc import ArchivedRpc
from morpho_historical_dataset import EARLY, GAS_HEIGHT, MARKETS, UNIT, build

EXPECTED = {
    GAS_HEIGHT: ("25258567062764986445719", "14911574737", "327894034768", "2450361", "56013272", "7843423"),
    EARLY: ("99824373034117473926", "99954", "193173", "146915", "304697", "387155"),
}


def archived_gas_cost(rpc, sample, block):
    """Стоимость газа по квитанции образца, транзакциям и двум USD-фидам на хеше блока."""
    block_hash = block["hash"]
    full = rpc.read("eth_getBlockByHash", [block_hash, True])
    assert full["hash"] == block_hash and int(full["number"], 16) == block["number"]
    if block_hash == sample["block"]:
        gas_price, = [int(tx["gasPrice"], 16) for tx in full["transactions"] if tx["hash"] == sample["tx"]]
        assert gas_price == sample["gas_price_wei"]
    else:
        prices = sorted(int(tx["gasPrice"], 16) for tx in full["transactions"])
        gas_price = prices[len(prices) // 2]

    at_block = {"blockHash": block_hash, "requireCanonical": True}
    prices_usd = []
    for feed in (ETH_USD, USDC_USD):
        decimals = rpc.read("eth_call", [{"to": feed, "data": "0x313ce567"}, at_block])
        round_data = rpc.read("eth_call", [{"to": feed, "data": "0xfeaf968c"}, at_block])
        answer = int.from_bytes(bytes.fromhex(round_data[66:130]), byteorder="big", signed=True)
        assert answer > 0
        prices_usd.append(Fraction(answer, 10 ** int(decimals, 16)))
    eth_cost = Fraction(sample["gas_used"] * gas_price, 10**18)
    return math.ceil(eth_cost * prices_usd[0] / prices_usd[1] * UNIT)


def check(binary, height):
    with tempfile.TemporaryDirectory() as temp:
        work = Path(temp)
        manifest = build(work, height)
        data = ROOT / "data/protocol_morpho"
        sample = json.loads((data / "opening-22516665.json").read_bytes())
        rpc = ArchivedRpc()
        for prefix in ("paper", "backtest"):
            rpc.extend(json.loads(gzip.decompress((data / f"{prefix}-rpc-{height}.json.gz").read_bytes())))
        config, journal = work/"run.conf", work/"history.gz"
        market, capital, target = MARKETS[height]
        config.write_text(f"mode=backtest\nmarket={market}\ndataset={manifest.name}\n"
                          f"capital={capital//UNIT}\ntarget={target}\njournal={journal.name}\n", encoding="utf-8")
        previous = None
        for _ in range(2):
            output = subprocess.run([binary, "--config", config], cwd=work, capture_output=True, text=True, timeout=60)
            assert output.returncode == 0, (output.stdout, output.stderr)
            head, events = parse_journal(journal)
            assert head["settings"]["mode"] == "backtest" and head["provenance"] == "historical_morpho_twap"
            pt, debt, liquidity, gas, fee, slip = EXPECTED[height]
            assert head["initial_position"]["collateral_pt"] == pt and head["initial_position"]["debt_usdc"] == debt
            assert head["available_borrow_usdc"] == liquidity
            assert all(value in head["opening_gas_basis"] for value in
                       (sample["tx"], str(sample["gas_used"]), "ETH/USD", "USDC/USD"))
            assert "K_reb" in head["rebalance_cost_basis"]
            assert head["opening_costs"] == dict(gas_usdc=gas, protocol_fee_usdc=fee, slippage_usdc=slip)
            blocks = [row for row in events if row["kind"] == "end_block"]
            assert [row["block"]["number"] for row in blocks] == list(range(height,height+3)), events
            assert events[0] == blocks[0]
            with sqlite3.connect(manifest.with_suffix(".sqlite")) as db:
                db.row_factory = sqlite3.Row
                states = list(db.execute("SELECT b.number,b.hash,b.timestamp,m.*,o.gas,o.rebalance_cost,"
                                         "o.pt_yield,o.borrow_apr FROM blocks b "
                                         "JOIN morpho_borrow_state m ON b.hash=m.hash "
                                         "JOIN observations o ON b.hash=o.hash ORDER BY b.number"))
            for block, state in zip(blocks, states, strict=True):
                position = block["position"]
                assert state["hash"] == block["block"]["hash"]
                assert int(position["debt_usdc"]) == debt_expected(state, int(position["borrow_shares"]))
                decision = block["decision"]
                assert decision and decision["liquidation_probability"] is not None, block
                assert block["exit_quote"] and decision["hold_to_maturity_usdc"] is not None, block
                gas_cost = archived_gas_cost(rpc, sample, block["block"])
                assert int(state["rebalance_cost"]) == int(state["gas"]) == gas_cost, state["number"]
                if state["number"] == height:
                    assert int(head["opening_costs"]["gas_usdc"]) == gas_cost
                equity = int(block["oracle_collateral_usdc"]) + int(position["cash_usdc"]) - int(position["debt_usdc"])
                spread = state["pt_yield"] - state["borrow_apr"]
                lower = 0.0
                if equity > 0 and spread > 0:
                    lower = max(0., target - gas_cost * (1 - target)**2 / (equity * spread * .25))
                assert math.isclose(decision["lower_ltv"], lower, rel_tol=1e-12, abs_tol=1e-15), state["number"]
                assert decision["action"] == "hold" and not block["operations"], state["number"]
            report = json.loads(output.stdout.splitlines()[-1])
            verify(calculate_report(head,events),report)
            assert report["costs"] == head["opening_costs"]
            current = (gzip.decompress(journal.read_bytes()),report)
            if previous is not None:
                assert current == previous
            previous = current
        print(json.dumps(dict(start=height,sha256=head["dataset_sha256"],events=len(events),
                              rebalance_cost_usdc_raw=[int(s["rebalance_cost"]) for s in states],
                              lower_ltv=[r["decision"]["lower_ltv"] for r in blocks],
                              decisions=[r["decision"]["action"] for r in blocks],report=report)))
        config.write_text("\n".join(line for line in config.read_text().splitlines()
                                    if not line.startswith("target=")) + "\n")
        default = subprocess.run([binary, "--config", config], cwd=work, capture_output=True, text=True, timeout=60)
        if height == EARLY:
            assert default.returncode and "ликвидность" in default.stderr, default.stderr
        else:
            assert default.returncode == 0, (default.stdout, default.stderr)
            default_head, default_events = parse_journal(journal)
            assert float(default_head["settings"]["target_ltv"]) == .8
            assert default_head["initial_position"] != head["initial_position"]
            assert all(e["decision"] and e["exit_quote"] for e in default_events if e["kind"] == "end_block")
            verify(calculate_report(default_head, default_events), json.loads(default.stdout.splitlines()[-1]))


if __name__ == "__main__":
    for sample in ((int(sys.argv[2]),) if len(sys.argv) > 2 else MARKETS):
        check(Path(sys.argv[1]).resolve(), sample)
