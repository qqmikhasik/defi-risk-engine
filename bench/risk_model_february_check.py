"""FR-RISK-07/К3. Независимый подсчёт максимумов TWAP и частот превышения на февральском PT."""
import argparse
from bisect import bisect_right
import csv
from datetime import datetime, timezone
from decimal import Decimal
import hashlib
import json
from math import comb
from pathlib import Path


def check(trades_path, forecasts_path):
    source_sha = hashlib.sha256(trades_path.read_bytes()).hexdigest()
    if source_sha != "c821f6cc9f76dcaa3b3d8bab5c2341dbe644426805e7954c2f1288fb918f71a5":
        raise ValueError(f"Контрольная сумма публичного ряда сделок не совпадает: {source_sha}")
    with trades_path.open(encoding="utf-8", newline="") as stream:
        trades = list(csv.DictReader(stream))
    ts = [int(r["timestamp"]) for r in trades]
    rates = [int(r["last_ln_implied_rate_wad"]) for r in trades]
    assert ts == sorted(ts)
    area = [0]
    for i in range(1, len(ts)):
        area.append(area[-1] + rates[i-1]*(ts[i]-ts[i-1]))

    def integral(t):
        idx = bisect_right(ts, t)-1
        if idx < 0:
            raise ValueError("Нет ставки до начала окна")
        return area[idx] + rates[idx]*(t-ts[idx])

    def maximum(start):
        end = start+10800
        knots = {start, end}
        for t in ts[bisect_right(ts, start-900):bisect_right(ts, end)]:
            if t >= start:
                knots.add(t)
            if t+900 <= end:
                knots.add(t+900)
        return max(integral(t)-integral(t-900) for t in knots)/(900*10**18)

    with forecasts_path.open(encoding="utf-8", newline="") as stream:
        forecasts = list(csv.DictReader(stream))
    origins = [int(r["origin_utc"]) for r in forecasts]
    begin = int(datetime(2026, 1, 10, tzinfo=timezone.utc).timestamp())
    end = int(datetime(2026, 2, 5, tzinfo=timezone.utc).timestamp())
    assert origins == list(range(begin, end, 10800))
    observed = [maximum(t) for t in origins]
    n = len(observed)
    result = {}
    for key, threshold in (("q99", Decimal("0.01")), ("q999", Decimal("0.001"))):
        pred = [float(r[key]) for r in forecasts]
        errors = [a-b for a, b in zip(observed, pred)]
        k = sum(e > 0 for e in errors)
        def mass(j):
            return Decimal(comb(n, j)) * threshold**j * (1-threshold)**(n-j)
        left = sum(mass(j) for j in range(k+1))
        right = sum(mass(j) for j in range(k, n+1))
        p = min(1, 2*min(left, right))
        probability = float(threshold)
        result[key] = dict(exceedances=k, expected=float(n*threshold), samples=n,
                           empirical_coverage=(n-k)/n, two_sided_p=float(p),
                           quantile_loss=sum((1-probability)*e if e>=0 else -probability*e for e in errors)/n,
                           brier=sum((int(e>0)-probability)**2 for e in errors)/n,
                           within_roundoff=sum(abs(e) <= 1e-14 for e in errors),
                           exceedances_over_1e_14=sum(e > 1e-14 for e in errors),
                           compatible=bool(p>=Decimal("0.05")))
    for name, f in (("trades_sha256", trades_path), ("forecasts_sha256", forecasts_path)):
        result[name] = hashlib.sha256(f.read_bytes()).hexdigest()
    print(json.dumps(result, indent=2))
    return all(result[key]["compatible"] for key in ("q99", "q999"))


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("trades", type=Path)
    parser.add_argument("forecasts", type=Path)
    args = parser.parse_args()
    raise SystemExit(0 if check(args.trades, args.forecasts) else 1)
