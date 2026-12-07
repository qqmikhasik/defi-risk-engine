#!/usr/bin/env python3
"""FR-MODE-05 и FR-EXEC-04. Настройки и рекомендации через штатный --config."""

import gzip
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import threading

from aave_cli_test import create_fixture
from check_network_cli import EthereumFixture, MARKET, header, observation, record_scenario
from market_stream import Delivery, Recorder, reply_to_stdout, records_from_stdin, wire_event


ACCOUNT = "0x" + "15" * 20
UNKNOWN_MARKET = "0x" + "63" * 32
LINEAR_MARKET = "synthetic-morpho-linear"
PT_UNIT = 10**18
USDC_UNIT = 10**6
PT_TO_USDC_ORACLE = 10**24


def live_observation(block, debt):
    snapshot = observation(block)
    snapshot.update(collateral=str(PT_UNIT), borrow_shares=str(debt * USDC_UNIT),
                    total_borrow_assets="999999999999", total_borrow_shares="999999999999000000",
                    log_implied_rate_wad="100000000000000000", redemption_num="2",
                    oracle_price=str(PT_TO_USDC_ORACLE), base_price=str(PT_TO_USDC_ORACLE))
    return snapshot


def twap_snapshot(block, oracle):
    """Единичная цена, постоянная ставка и индексы для проверки настроек через wire."""
    row = observation(block)
    row.update(oracle_type=oracle, twap_seconds=900, twap_cumulative_before=0,
               twap_cumulative_now=0, twap_sy_index=PT_UNIT, twap_py_index=PT_UNIT,
               twap_index_cached=0, twap_scale=PT_UNIT)
    if oracle == "meta_pendle_twap":
        row.update(reserve_price=PT_UNIT**2, meta_backup_numerator=PT_UNIT,
                   meta_backup_denominator=1, meta_active="primary", meta_primary="primary")
    if oracle == "ojo_pt_feed":
        row.update(hybrid_twap=PT_UNIT, hybrid_linear=PT_UNIT, hybrid_discount=0,
                   hybrid_twap_at=block.timestamp, hybrid_linear_at=block.timestamp, hybrid_active="twap")
    return row


def serve_synthetic_transport():
    """Подменяет чтение сети на границе wire, сохраняя CLI и риск-движок C++."""
    mode = None
    rounds = iter(())
    current = None
    for request in records_from_stdin():
        action = request[0]
        if action == "META":
            reply_to_stdout(["META", "-", "-"])
        elif action == "INIT":
            _, mode, market, _, *_ = request
            if market != MARKET:
                raise ValueError("Неизвестный рынок синтетического теста")
            initial = header(100)
            if oracle := os.environ.get("DRE_TEST_TWAP_ORACLE"):
                snapshot = twap_snapshot(initial, oracle)
            elif mode == "live":
                snapshot = live_observation(initial, 500_000)
                if os.environ.get("DRE_TEST_WIRE_SCENARIO") == "recommendations":
                    rounds = iter(((101, 500_000), (102, 750_000), (103, 250_000), (104, 0)))
            else:
                snapshot = observation(initial)
            reply_to_stdout(wire_event(Delivery("start", initial, observation=snapshot)))
        elif action == "ACCEPT":
            reply_to_stdout(["ACCEPTED"])
        elif action == "NEXT":
            current = next(rounds, None)
            if current is None:
                reply_to_stdout(["EOF"])
            else:
                number, debt = current
                block = header(number)
                reply_to_stdout(wire_event(Delivery("end_block", block,
                                                   observation=live_observation(block, debt))))
        elif action == "QUOTE":
            _, _, leg, amount = request
            volume = int(amount)
            output = volume
            if mode == "live" and leg == "base_to_usdc":
                output = 2 * volume // (PT_UNIT // USDC_UNIT)
                if current and current[0] == 104 and volume == 2 * PT_UNIT:
                    output = USDC_UNIT
            reply_to_stdout(["QUOTE", str(output), "-", "0"])
        else:
            raise ValueError(f"Неожиданный запрос теста: {request[0]}")


def transport_environment(directory):
    directory.mkdir()
    launch = directory / "python3"
    launch.write_text('#!/bin/sh\nexec "$DRE_TEST_REAL_PYTHON" -B "$DRE_TEST_WIRE_READER" --fixture\n',
                      encoding="ascii")
    launch.chmod(0o755)
    return {**os.environ, "PATH": str(directory) + os.pathsep + os.environ["PATH"],
            "DRE_TEST_REAL_PYTHON": sys.executable,
            "DRE_TEST_WIRE_READER": str(Path(__file__).resolve()),
            "DRE_TEST_WIRE_SCENARIO": "defaults"}


def run_config(binary, directory, fields, environment=None):
    config = directory / "settings.conf"
    config.write_text("".join(f"{key}={value}\n" for key, value in fields.items()), encoding="utf-8")
    return subprocess.run([binary, "--config", str(config)], cwd=directory, env=environment,
                          capture_output=True, encoding="utf-8", timeout=30)


def base_settings(examples):
    return {
        "backtest": {"mode": "backtest", "market": LINEAR_MARKET, "capital": "1000",
                     "dataset": examples / "control-v1.manifest", "depeg": ".05"},
        "paper-trading": {"mode": "paper-trading", "market": MARKET, "capital": "1000",
                          "rpc": "https://example.invalid", "depeg": ".05"},
        "live": {"mode": "live", "market": MARKET, "account": ACCOUNT,
                 "rpc": "https://example.invalid", "depeg": ".05"},
    }


def expect_error(result, *terms):
    assert result.returncode != 0, result.stdout
    for term in terms:
        assert term.lower() in result.stderr.lower(), (term, result.stderr)


def check_settings(binary, examples, directory, environment):
    for mode, settings in base_settings(examples).items():
        run_dir = directory / mode
        run_dir.mkdir()
        for name in settings:
            incomplete = {key: value for key, value in settings.items() if key != name}
            expect_error(run_config(binary, run_dir, incomplete, environment), name, "обязател")
        expect_error(run_config(binary, run_dir, {**settings, "unknown_field": "1"}, environment),
                     "unknown_field", "неизвестный")
        expect_error(run_config(binary, run_dir, {**settings, "private_key": "placeholder"}, environment),
                     "private_key", "неизвестный")

        expect_error(run_config(binary, run_dir, {**settings, "market": f"{settings['market']},{MARKET}"},
                                environment), "market", "один рынок")
        numeric = [("target", "1", "диапазон"), ("depeg", "-0.1", "диапазон"),
                   ("epsilon", "0", "(0,1)"), ("epsilon", "1", "(0,1)"),
                   ("epsilon", "-0.1", "(0,1)"), ("target", "1e999", "[0,1)"),
                   ("depeg", "nan", "[0,1)"), ("interval_minutes", "inf", "[1,4294967295]"),
                   ("interval_minutes", "0", "диапазоне"),
                   ("interval_minutes", "1.5", "целое"),
                   ("interval_minutes", "4294967296", "диапазоне"),
                   ("twap_horizon_seconds", "0", "диапазоне"), ("twap_horizon_seconds", "2.5", "целое"),
                   ("twap_paths", "0", "диапазоне"), ("twap_paths", str(2**64), "диапазоне"),
                   ("twap_seed", "-1", "диапазоне"), ("twap_seed", str(2**64), "диапазоне")]
        if mode != "live":
            numeric += [("capital", "-1", "положительное"), ("capital", "0", "> 0"),
                        ("capital", "1.0000001", "до 6"), ("capital", "1"+"0"*80, "диапазон")]
        for parameter, invalid, reason in numeric:
            expect_error(run_config(binary, run_dir, {**settings, parameter: invalid}, environment),
                         parameter, reason)
        if mode == "live":
            expect_error(run_config(binary, run_dir, {**settings, "account": "0x0"}, environment),
                         "account", "адрес Ethereum")

        result = run_config(binary, run_dir, settings, environment)
        assert result.returncode == 0, (mode, result.stdout, result.stderr)
        table = [line.split()[0] for line in result.stdout.splitlines() if line.startswith("depeg=")]
        assert table == ["depeg=0.01", "depeg=0.02", "depeg=0.05", "depeg=0.1"], (mode, table)
        with gzip.open(run_dir / "decisions.jsonl.gz", "rt", encoding="utf-8") as journal:
            header_record = json.loads(next(journal))
        assert header_record["settings"] == {
            "mode": mode, "market": settings["market"], "account": settings.get("account"),
            "capital_usdc": "0" if mode == "live" else "1000000000",
            "target_ltv": 0.8, "epsilon": 0.0001, "depeg": 0.05, "interval_minutes": 10,
        }


def check_other_defaults(binary, directory, environment):
    block = header(100)
    pt, aave_input = create_fixture(directory)
    for oracle in ("aave", "pendle_pt_to_asset_twap", "meta_pendle_twap", "ojo_pt_feed"):
        market = "aave-v3:" + pt if oracle == "aave" else MARKET
        recording = directory / (oracle + ".jsonl")
        if oracle != "aave":
            with Recorder(recording) as stream:
                stream.stage(["INIT"], wire_event(Delivery("start", block, observation=twap_snapshot(block, oracle))))
                for leg in ("usdc_to_base", "base_to_pt"):
                    stream.stage(["QUOTE", block.hash, leg, "5000000"], ["QUOTE", "5000000", "-", "0"])
                stream.accept()
        for mode in ("backtest", "paper-trading", "live"):
            run_dir = directory / (oracle + "-" + mode)
            run_dir.mkdir()
            fields = {"mode": mode, "market": market}
            fields.update({"account": ACCOUNT} if mode == "live" else {"capital": "1"})
            if mode != "backtest":
                fields["rpc"] = "https://example.invalid"
            if oracle == "aave":
                fields["dataset" if mode == "backtest" else "recording"] = aave_input
            elif mode == "backtest":
                fields["recording"] = recording
            wire = {**environment, "DRE_TEST_TWAP_ORACLE": oracle} if mode != "backtest" and oracle != "aave" else None
            required = ("mode", "market", "account" if mode == "live" else "capital")
            for key in required:
                incomplete = fields.copy()
                del incomplete[key]
                expect_error(run_config(binary, run_dir, incomplete, wire), key, "обязател")
            for key, invalid, limit in (("target", "1", "[0,1)"), ("epsilon", "-1", "(0,1)"),
                                        ("interval_minutes", "0", "[1,4294967295]")):
                expect_error(run_config(binary, run_dir, {**fields, key: invalid}, wire), key, limit)
            result = run_config(binary, run_dir, fields, wire)
            assert result.returncode == 0, (oracle, mode, result.stderr)
            with gzip.open(run_dir / "decisions.jsonl.gz", "rt", encoding="utf-8") as journal:
                actual = json.loads(next(journal))["settings"]
            expected = dict(mode=mode, market=market, account=fields.get("account"), depeg=None,
                            capital_usdc="0" if mode == "live" else "1000000", target_ltv=.8,
                            interval_minutes=10, epsilon=.0001)
            if oracle != "aave":
                expected.update(twap_horizon_seconds=10800, twap_paths=200000, twap_seed=0, calibration_days=14)
            assert actual == expected, (oracle, mode, actual)
            if oracle != "aave":
                custom = dict(twap_horizon_seconds=7200, twap_paths=17, twap_seed=2**64-1)
                result = run_config(binary, run_dir, {**fields, **custom}, wire)
                assert result.returncode == 0, (oracle, mode, result.stderr)
                with gzip.open(run_dir / "decisions.jsonl.gz", "rt", encoding="utf-8") as journal:
                    assert json.loads(next(journal))["settings"] == {**expected, **custom}


class MissingMarketNode(EthereumFixture):
    def response(self, method, params):
        if method == "eth_getStorageAt":
            self.methods.append(method)
            return "0x" + "0" * 64
        if method == "eth_blockNumber":
            self.methods.append(method)
            return "0x64"
        if method == "eth_call" and params[0]["data"][:10] in ("0x0148170e","0x35ea6a75"):
            self.methods.append(method)
            return "0x"+"0"*(64 if params[0]["data"][:10]=="0x0148170e" else 15*64)
        if method == "eth_call" and params[0]["data"].startswith("0x2c3c9157"):
            self.methods.append(method)
            return "0x" + "0" * 320
        return super().response(method, params)


def check_unknown_markets(binary, examples, directory):
    settings = base_settings(examples)
    bad_backtest = {**settings.pop("backtest"), "market": "absent-market"}
    expect_error(run_config(binary, directory, bad_backtest), "absent-market", "100", "не найден")
    delivery = directory / "wrong-market.jsonl"
    record_scenario(delivery)
    replay = {**bad_backtest, "market": UNKNOWN_MARKET, "recording": delivery}
    del replay["dataset"]
    expect_error(run_config(binary, directory, replay), UNKNOWN_MARKET, "блоке 100", "не найден")
    _,dataset=create_fixture(directory)
    unknown_aave="aave-v3:0x"+"41"*20
    expect_error(run_config(binary,directory,{"mode":"backtest","capital":"100",
                 "market":unknown_aave,"dataset":dataset}),unknown_aave,"блоке 1","не найден")
    for mode in ("paper-trading", "live"):
        with MissingMarketNode() as node:
            worker = threading.Thread(target=node.serve_forever)
            worker.start()
            try:
                wrong_market = {**settings[mode], "market": UNKNOWN_MARKET,
                                "rpc": f"http://127.0.0.1:{node.server_address[1]}"}
                expect_error(run_config(binary, directory, wrong_market),
                             UNKNOWN_MARKET, "100", "не найден")
                assert "eth_call" in node.methods
                node.head_polls = 0
                expect_error(run_config(binary,directory,{**wrong_market,"market":unknown_aave}),
                             unknown_aave,"блоке 100","не найден")
            finally:
                node.shutdown()
                worker.join()


def check_recommendations(binary, directory, environment):
    override = {**environment, "DRE_TEST_WIRE_SCENARIO": "recommendations"}
    settings = {"mode": "live", "market": MARKET, "account": ACCOUNT,
                "rpc": "https://example.invalid", "depeg": ".1", "target": ".5"}
    result = run_config(binary, directory, settings, override)
    assert result.returncode == 0, (result.stdout, result.stderr)
    with gzip.open(directory / "decisions.jsonl.gz", "rt", encoding="utf-8") as journal:
        _, *events = map(json.loads, journal)
    hold, reduce, increase, close = events
    assert [event["decision"]["action"] for event in events] == [
        "hold", "reduce_leverage", "increase_leverage", "close",
    ]
    assert hold["recommendation"] == "Держать позицию"
    assert all(row["created_order"] is None and row["operations"] == [] for row in events)
    for event, action in ((reduce, "Сократить плечо"), (increase, "Нарастить плечо")):
        amount = int(event["decision"]["debt_amount_usdc"])
        assert amount > 0
        recommendation = event["recommendation"]
        assert action in recommendation and "Morpho" in recommendation
        assert f"{amount} минимальных единиц USDC" in recommendation
        assert recommendation in result.stdout
    assert int(increase["decision"]["debt_amount_usdc"]) == 500_000
    assert close["position"]["debt_usdc"] == "0"
    assert int(close["decision"]["collateral_amount_pt"]) == PT_UNIT
    assert "Закрыть позицию" in close["recommendation"] and "Morpho" in close["recommendation"]
    assert f"{PT_UNIT} минимальных единиц PT" in close["recommendation"]
    assert close["recommendation"] in result.stdout


if __name__ == "__main__":
    if sys.argv[1:] == ["--fixture"]:
        serve_synthetic_transport()
    else:
        with tempfile.TemporaryDirectory() as path:
            directory = Path(path)
            binary, examples = (Path(argument).resolve() for argument in sys.argv[1:])
            environment = transport_environment(directory / "transport")
            check_settings(binary, examples, directory, environment)
            extra = directory / "other-markets"
            extra.mkdir()
            check_other_defaults(binary, extra, environment)
            check_unknown_markets(binary, examples, directory)
            check_recommendations(binary, directory, environment)
