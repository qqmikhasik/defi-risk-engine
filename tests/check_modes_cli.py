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

from check_network_cli import EthereumFixture, MARKET, header, observation
from market_stream import Delivery, reply_to_stdout, records_from_stdin, wire_event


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
            if mode == "live":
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
                   ("epsilon", "0", "диапазон"), ("epsilon", "1", "диапазон"),
                   ("interval_minutes", "0", "диапазоне"),
                   ("interval_minutes", "1.5", "целое"),
                   ("interval_minutes", "4294967296", "диапазоне")]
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
    from aave_cli_test import create_fixture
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
            check_unknown_markets(binary, examples, directory)
            check_recommendations(binary, directory, environment)
