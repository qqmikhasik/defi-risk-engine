#!/usr/bin/env python3
"""Независимый расчёт FR-OUT-04 по сохранённому gzip JSON Lines."""

import argparse
from decimal import Decimal
import gzip
import json
import math
from pathlib import Path


COST_FIELDS = ("protocol_fee_usdc", "gas_usdc", "slippage_usdc")
CAPITAL_IGNORED = {"duplicate", "rolled_back", "stream_ended"}
TRADES = {"executed", "redemption"}
REBALANCES = {"increase_leverage", "reduce_leverage"}
SECONDS_PER_YEAR = 365 * 24 * 60 * 60


def parse_journal(path):
    with gzip.open(path, "rt", encoding="utf-8", newline="") as stream:
        header = json.loads(next(stream))
        if header["type"] != "header" or header["schema_version"] != 1:
            raise ValueError("Неподдерживаемая схема журнала")
        events = [json.loads(line) for line in stream]
    if any(event["type"] != "event" for event in events):
        raise ValueError("Найдена запись неожиданного вида")
    return header, events


def position_equity(position, oracle_value):
    if oracle_value is None and int(position["collateral_pt"]):
        return None
    return int(position["cash_usdc"]) + int(oracle_value or "0") - int(position["debt_usdc"])


def annual_return(capital, final_equity, elapsed):
    if capital <= 0 or final_equity is None or final_equity < 0 or elapsed <= 0:
        return None
    try:
        annual = math.pow(final_equity / capital, SECONDS_PER_YEAR / elapsed) - 1
    except OverflowError:
        return None
    return annual if math.isfinite(annual) else None


def checked_fallback(block, exchange, quote):
    oracle_prior = int(exchange["prior_oracle_amount_out"])
    pool_prior = int(exchange["prior_pool_amount_out"])
    oracle_current = int(exchange["oracle_amount_out"])
    numerator = max(oracle_prior - pool_prior, 0)
    if oracle_prior <= 0 or exchange["prior_block"]["number"] >= block["number"]:
        raise ValueError("Для скидки требуется пригодная более ранняя котировка")
    if int(exchange["discount_numerator"]) != numerator:
        raise ValueError("Недобор к оракулу не совпадает с котировкой пула")
    if int(exchange["discount_denominator"]) != oracle_prior:
        raise ValueError("База скидки не совпадает с историческим оракулом")
    if int(exchange["amount_out"]) != oracle_current * (oracle_prior - numerator) // oracle_prior:
        raise ValueError("Выход с учётом скидки не совпадает с журналом")
    return {"block": block, "exchange": exchange, "usdc_amount": quote["usdc_amount"]}


def calculate_report(header, events):
    invalidated = {sequence for event in events for sequence in event["invalidated"]}
    capital = int(header["settings"]["capital_usdc"])
    start_time = header["start_block"]["timestamp"]
    marks = []
    first_equity = position_equity(header["initial_position"],
                                   header["initial_oracle_collateral_usdc"])
    if first_equity is not None:
        marks.append((start_time, first_equity))

    costs = {name: int(header["opening_costs"][name]) for name in COST_FIELDS}
    rebalances = 0
    liquidations = 0
    fallbacks = []
    for event in events:
        if event["sequence"] in invalidated:
            continue

        block = event["block"]
        if event["status"] not in CAPITAL_IGNORED and event["kind"] != "interrupted":
            observed = position_equity(event["position"], event["oracle_collateral_usdc"])
            if observed is not None:
                marks.append((block["timestamp"], observed))

        for operation in event["operations"]:
            if operation["kind"] == "liquidation":
                liquidations += 1
            if operation["kind"] not in TRADES:
                continue
            if operation["order"] and operation["order"]["action"] in REBALANCES:
                rebalances += 1
            for name in costs:
                costs[name] += int(operation["costs"][name])
            if operation["quote"]:
                for exchange in operation["quote"]["fallbacks"]:
                    fallbacks.append(checked_fallback(block, exchange, operation["quote"]))

    max_drawdown = None
    peak = capital
    for _, marked_equity in marks:
        peak = max(peak, marked_equity)
        if peak > 0:
            drawdown = Decimal(peak - marked_equity) / Decimal(peak)
            max_drawdown = max(drawdown, max_drawdown or Decimal(0))
    if max_drawdown is None and peak > 0:
        max_drawdown = Decimal(0)

    final_time, final_equity = marks[-1] if marks else (start_time, None)
    return {
        "type": "report",
        "annual_return": annual_return(capital, final_equity, final_time - start_time),
        "max_drawdown": float(max_drawdown) if max_drawdown is not None else None,
        "rebalances": rebalances,
        "liquidations": liquidations,
        "costs": {name: str(value) for name, value in costs.items()},
        "final_equity_usdc": str(final_equity) if final_equity is not None else None,
        "fallbacks": fallbacks,
    }


def verify(expected, actual):
    for field, value in expected.items():
        actual_value = actual.get(field)
        if isinstance(value, float) and isinstance(actual_value, (int, float)):
            matches = math.isclose(value, actual_value, rel_tol=1e-10, abs_tol=1e-12)
        else:
            matches = field in actual and actual_value == value
        if not matches:
            raise ValueError(f"Расхождение поля {field}: журнал даёт {value!r}, отчёт {actual_value!r}")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("journal", type=Path, help="Сжатый журнал .jsonl.gz")
    parser.add_argument("report", type=Path, nargs="?",
                        help="Файл JSON отчёта или вывод программы с отчётом в последней строке")
    args = parser.parse_args()
    header, events = parse_journal(args.journal)
    expected = calculate_report(header, events)
    if args.report:
        lines = args.report.read_text(encoding="utf-8").splitlines()
        verify(expected, json.loads(lines[-1]))
    print(json.dumps(expected, ensure_ascii=False, allow_nan=False, separators=(",", ":")))


if __name__ == "__main__":
    main()
