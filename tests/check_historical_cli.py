"""FR-MODE-01, FR-POS-01, FR-OUT-03. Обычный CLI на десяти блоках Ethereum."""
import gzip
import json
from pathlib import Path
import shutil
import sqlite3
import subprocess
import sys
import tempfile

WAD = 10**18
SCALE = 10**36


def debt_expected(snapshot, position_shares):
    assets = int(snapshot["total_borrow_assets"])
    market_shares = int(snapshot["total_borrow_shares"])
    elapsed = snapshot["timestamp"] - snapshot["last_update"]
    rate_time = int(snapshot["borrow_rate_wad"]) * elapsed
    square = rate_time**2 // (2 * WAD)
    total = assets + assets * (rate_time + square + square * rate_time // (3 * WAD)) // WAD
    return -(-(position_shares * (total + 1)) // (market_shares + 10**6))


def check(binary, root):
    source = root / "data/protocol_morpho/snapshots.jsonl"
    snapshots = [json.loads(line) for line in source.read_text(encoding="utf-8").splitlines()]
    with tempfile.TemporaryDirectory() as scratch:
        dest = Path(scratch)
        subprocess.run([sys.executable, "-B", str(root / "tools/historical_dataset.py"), str(dest)],
                       check=True, capture_output=True, text=True, timeout=30)
        shutil.copyfile(root / "examples/historical-morpho.conf", dest / "historical-morpho.conf")
        with sqlite3.connect(dest / "historical-morpho-v1.sqlite") as db:
            first_rate, last_block, trade_count = db.execute(
                "SELECT min(timestamp),max(number),count(*) FROM rate_trades").fetchone()
        assert first_rate <= snapshots[0]["timestamp"] - 14 * 86400
        assert last_block <= snapshots[-1]["block_number"]
        assert trade_count == 1655

        def replay():
            proc = subprocess.run([str(binary), "--config", "historical-morpho.conf"], cwd=dest,
                                  capture_output=True, text=True, timeout=30)
            assert proc.returncode == 0, (proc.stdout, proc.stderr)
            assert "синтетические" in proc.stdout
            report = dest / "historical-report.txt"
            report.write_text(proc.stdout, encoding="utf-8")
            journal_path = dest / "historical-decisions.jsonl.gz"
            checked = subprocess.run([sys.executable, "-B", str(root / "tools/check_report.py"),
                                      str(journal_path), str(report)], capture_output=True, text=True, timeout=10)
            assert checked.returncode == 0, (checked.stdout, checked.stderr)
            return gzip.decompress(journal_path.read_bytes())

        journal = replay()
        header, *events = [json.loads(line) for line in journal.splitlines()]
        for row in events:
            if row["decision"]:
                decision = row["decision"]
                basis = row["risk_basis"]
                assert decision["reason"] and basis["source"] == "decision"
                assert basis["block"] == row["block"] and basis["action"] == decision["action"]
                for key in ("ltv", "lower_ltv", "upper_ltv", "liquidation_probability"):
                    assert isinstance(basis[key], (int, float)) and basis[key] == decision[key], (key, basis)
                assert basis["estimated_costs"] == decision["estimated_costs"]
                assert all(int(amount) >= 0 for amount in basis["estimated_costs"].values())
            elif row["reason"]:
                assert row["risk_basis"]["limits"]
        manifest = dict(line.split("=", 1) for line in (dest / "historical-morpho-v1.manifest").read_text().splitlines())
        assert header["network"] == "ethereum" and header["dataset_version"] == manifest["version"]
        assert header["dataset_sha256"] == manifest["sha256"]
        assert header["settings"]["twap_horizon_seconds"] == 10800
        assert header["settings"]["twap_paths"] == 200000 and header["settings"]["twap_seed"] == 0
        assert header["settings"]["calibration_days"] == 14
        assert header["provenance"] == "historical_simulated_execution"
        assert len(events) == len(snapshots) == 10
        initial = header["initial_position"]
        assert int(initial["borrow_shares"]) > 0
        assert int(initial["debt_usdc"]) == debt_expected(snapshots[0], int(initial["borrow_shares"]))
        for event, snapshot in zip(events, snapshots):
            assert event["kind"] == "end_block" and event["status"] == "applied", event
            assert event["block"]["number"] == snapshot["block_number"]
            assert event["block"]["hash"] == snapshot["block_hash"]
            assert int(event["observed_oracle_price"]) == int(snapshot["oracle_price"])
            position = event["position"]
            assert int(position["debt_usdc"]) == debt_expected(snapshot, int(position["borrow_shares"]))
            assert int(event["oracle_collateral_usdc"]) == (
                int(position["collateral_pt"]) * int(snapshot["oracle_price"]) // SCALE)
            assert event["decision"] is not None and event["exit_quote"] is not None, event
            assert event["decision"]["liquidation_probability"] is not None
            assert event["decision"]["health_factor"] is not None
        assert int(events[-1]["position"]["debt_usdc"]) > int(events[0]["position"]["debt_usdc"])
        assert replay() == journal

        config = dest / "defaults.conf"
        config.write_text(f"mode=backtest\nmarket={snapshots[0]['market_id']}\ncapital=1000\n"
                          "dataset=historical-morpho-v1.manifest\n", encoding="utf-8")
        proc = subprocess.run([str(binary), "--config", str(config)], cwd=dest,
                              capture_output=True, text=True, timeout=30)
        assert proc.returncode == 0, proc.stderr
        with gzip.open(dest / "decisions.jsonl.gz", "rt", encoding="utf-8") as log:
            defaults = json.loads(next(log))["settings"]
        assert defaults == {**header["settings"], "target_ltv": .8}
        assert defaults["epsilon"] == .0001 and defaults["depeg"] is None and defaults["interval_minutes"] == 10

        required = config.read_text(encoding="utf-8")
        def upper_limits(horizon, paths, seed):
            config.write_text(required + f"twap_horizon_seconds={horizon}\ntwap_paths={paths}\ntwap_seed={seed}\n",
                              encoding="utf-8")
            subprocess.run([str(binary), "--config", str(config)], cwd=dest,
                           capture_output=True, text=True, timeout=30, check=True)
            with gzip.open(dest / "decisions.jsonl.gz", "rt", encoding="utf-8") as log:
                run, *events = map(json.loads, log)
            settings = run["settings"]
            assert (settings["twap_horizon_seconds"], settings["twap_paths"], settings["twap_seed"]) == (
                horizon, paths, seed)
            return [event["decision"]["upper_ltv"] for event in events if event["decision"]]

        reference = upper_limits(10800, 127, 5)
        assert reference and upper_limits(10800, 127, 5) == reference
        assert upper_limits(1800, 127, 5) != reference
        assert upper_limits(10800, 11, 5) != reference
        assert upper_limits(10800, 127, 7) != reference


if __name__ == "__main__":
    check(Path(sys.argv[1]).resolve(), Path(sys.argv[2]).resolve())
