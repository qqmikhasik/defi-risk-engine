#!/usr/bin/env python3
"""FR-RISK-13. Штатный CLI сравнивает обе цены и действующий фид с архивом PT-reUSD."""
import gzip
import hashlib
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile

from check_archive_account_cli import archive_header, fixture_environment
from morpho_fixture import fixture_binary
from market_stream import Delivery, records_from_stdin, reply_to_stdout, wire_event

DATA = Path(__file__).resolve().parents[1] / "data/protocol_morpho/hybrid-v2.jsonl"
ARCHIVE_SHA = "27fb321f9db8e22ddcbd04321d11fd8818a07cb4cd035f7c888a2d4f4f02e819"


def snapshots():
    raw = DATA.read_bytes()
    assert hashlib.sha256(raw).hexdigest() == ARCHIVE_SHA
    rows = [json.loads(line) for line in raw.splitlines()]
    other = DATA.with_name("hybrid-reference-v2.jsonl").read_bytes()
    assert hashlib.sha256(other).hexdigest() == "26786308281a578c206fad8f5a55f8f097d350e210152134d3983431b4f38d30"
    reference = [json.loads(line) for line in other.splitlines()]
    assert len(reference) == len(rows)
    expected_chain = dict(oracle="0x217d6ddcdb95112c51657f6270e8c079cfdb51f0",
                          base_feed="0x77ee147391eac11c92817e771860ff4aad265d89",
                          twap_feed="0x570ea68f11e63a9108514eb73dc4f88232c9e7f6",
                          pendle_market="0x13285bcbc27f92b47b4edb99d744c07b48c977c0",
                          linear_feed="0x7cfd3ed001d9d65d4022db4e15c6101db2bbc994",
                          linear_oracle="0x8e42d93eac7dfef8d061dd18a2acfc839e724309")
    for row, ref in zip(rows, reference, strict=True):
        assert all(row[name] == address for name, address in expected_chain.items())
        assert (row["block_number"], row["block_hash"], row["oracle"], row["oracle_price"], row["active_feed"]) == (
            ref["block"], ref["hash"], ref["oracle"], ref["price"], ref["active_feed"])
    return rows


def serve():
    row = snapshots()[int(os.environ["DRE_HYBRID_INDEX"])]
    mode = os.environ["DRE_HYBRID_CASE"]
    h = archive_header(row)
    if mode == "mismatch":
        row["oracle_price"] = str(int(row["oracle_price"]) + 1)
    if mode == "wrong_active":
        row["hybrid_active"] = "linear" if row["hybrid_active"] == "twap" else "twap"
    if mode == "linear":
        # Контрольный сценарий второго фида с большим дисконтом при тех же наблюдениях TWAP.
        rate = 250_000_000_000_000_000
        linear = 10**18 - rate * (row["expiry"] - h.timestamp) // (365 * 86400)
        assert linear < int(row["hybrid_twap"])
        row.update(hybrid_discount=str(rate), hybrid_linear=str(linear), hybrid_active="linear",
                   oracle_price=str(linear * int(row["twap_scale"])))
    if mode != "archive":
        # Позиция, история и расходы синтетические; снимок оракула берётся из архива.
        row.update(collateral=str(2000 * 10**6), gas_usdc="0", protocol_fee_usdc="0", slippage_usdc="0",
                   rebalance_cost_usdc="1000000000", redemption_num="1", redemption_den="1",
                   log_implied_rate_wad="60000000000000000")
    events = iter([Delivery("interrupted", h, issue="disconnected"), Delivery("recovered", h, observation=row)])
    for request in records_from_stdin():
        op = request[0]
        if op == "META":
            response = ["META", "archive-ojo-pt-reusd-v2", ARCHIVE_SHA]
        elif op == "INIT":
            response = wire_event(Delivery("start", h, observation=row))
        elif op == "ACCEPT":
            response = ["ACCEPTED"]
        elif op == "NEXT":
            event = next(events, None)
            response = wire_event(event) if event else ["EOF"]
        elif op == "HISTORY" and mode in ("forecast", "linear"):
            response = ["HISTORY", f"{h.timestamp - 14 * 86400}:60000000000000000:{h.hash}"]
        elif op == "HISTORY" and mode in ("short_horizon", "long_horizon"):
            # Постоянная частота сделок и чередование ставок заранее задают входы сетевого прогноза.
            response = ["HISTORY", *[f"{h.timestamp - (336-i)*3600}:{(6 + i%3*8)*10**16}:{h.hash}"
                                     for i in range(337)]]
        elif op == "QUOTE" and mode != "archive":
            response = ["QUOTE", request[3], "-", "0"]
        else:
            raise AssertionError(request)
        reply_to_stdout(response)


def verify(binary):
    rows = snapshots()
    # В каждый интервал первых 12 точек добавлены восемь внутренних высот.
    blocks = [25_400_000 + 100_000 * i + j * 100_000 // 9 for i in range(11) for j in range(9)]
    assert [r["block_number"] for r in rows] == [*blocks, 26_500_000]
    with tempfile.TemporaryDirectory() as scratch:
        directory = Path(scratch)
        environment = fixture_environment(__file__)
        cases = [(i, "archive") for i in range(len(rows))]
        cases.extend((0, mode) for mode in ("forecast", "linear", "mismatch", "wrong_active",
                                                "short_horizon", "long_horizon"))
        forecast_limits = {}
        for i, mode in cases:
            row = rows[i]
            config = directory / "run.conf"
            journal = directory / f"{mode}-{i}.gz"
            config.write_text(f"mode=live\nmarket={row['market_id']}\naccount={row['account']}\n"
                              f"rpc=https://archive.invalid\njournal={journal}\n", encoding="utf-8")
            if mode in ("short_horizon", "long_horizon"):
                horizon = 60 if mode == "short_horizon" else 10800
                with config.open("a", encoding="utf-8") as settings:
                    settings.write(f"twap_horizon_seconds={horizon}\ntwap_paths=127\ntwap_seed=5\n")
            result = subprocess.run([fixture_binary(binary), "--config", str(config)], cwd=directory,
                                    env={**environment, "DRE_HYBRID_INDEX": str(i), "DRE_HYBRID_CASE": mode},
                                    encoding="utf-8", capture_output=True, timeout=20)
            assert result.returncode == 0, (result.stdout, result.stderr)
            with gzip.open(journal, "rt", encoding="utf-8") as f:
                _, _, event = [json.loads(line) for line in f]
            risk = event["observed_risk"]
            if mode in ("mismatch", "wrong_active"):
                assert "oracle_component" not in risk and risk["upper_ltv"] is None
                assert event["status"] == "paused" and event["decision"] is None
                assert "Формула price() Morpho не подтверждена" in event["reason"]
                continue
            twap, linear = int(row["hybrid_twap"]), int(row["hybrid_linear"])
            if mode == "linear":
                linear = 10**18 - 250_000_000_000_000_000 * (row["expiry"] - row["timestamp"]) // (365 * 86400)
            assert int(event["observed_oracle_price"]) == min(twap, linear) * int(row["twap_scale"])
            chosen = "TWAP Pendle" if twap <= linear else "Линейный дисконт"
            assert risk["oracle_component"] == chosen, (row["block_number"], risk)
            assert f"использует {chosen}" in result.stdout
            if mode == "archive":
                assert row["active_feed"] == (row["twap_feed"] if twap <= linear else row["linear_feed"])
            if mode in ("short_horizon", "long_horizon"):
                forecast_limits[mode] = risk["upper_ltv"]
            if mode in ("forecast", "linear"):
                assert risk["liquidation_probability"] == 0 and 0 < risk["upper_ltv"] < 1, risk
                assert event["decision"] is not None, event
        assert 0 < forecast_limits["long_horizon"] < forecast_limits["short_horizon"] < 1, forecast_limits
    print(f"{len(rows)} архивных цен и активных фидов Ojo, прогноз на контрольной позиции, отказ при расхождении")


if __name__ == "__main__":
    if sys.argv[1:] == ["--fixture"]:
        serve()
    else:
        verify(str(Path(sys.argv[1]).resolve()))
