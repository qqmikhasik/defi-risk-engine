"""Проверка FR-DATA-04 независимым интегрированием lastLnImpliedRate из публичных Swap."""
import bisect
import csv
import json
from pathlib import Path
import sys

trades_file, prices_file = map(Path, sys.argv[1:])
with trades_file.open(encoding="utf-8-sig", newline="") as source:
    trades = list(csv.DictReader(source))
with prices_file.open(encoding="utf-8") as source:
    prices = [json.loads(line) for line in source]

times = [int(t["timestamp"]) for t in trades]
rates = [int(t["last_ln_implied_rate_wad"]) for t in trades]
covered = 0
matured = 0
outside = []
for point in prices:
    end = point["timestamp"]
    begin = end - point["twap_seconds"]
    if end >= point["expiry"]:
        common_index = max(int(point["sy_index"]), int(point["py_index_stored"]))
        if point["cache_index"] and point["py_last_block"] == point["block_number"]:
            common_index = int(point["py_index_stored"])
        expected = 10**18 * min(int(point["sy_index"]), common_index) // common_index * int(point["scale"])
        if expected != int(point["price"]):
            raise ValueError(f"Цена в погашение расходится на блоке {point['block_number']}")
        matured += 1
        continue
    if begin < times[0] or end > times[-1]:
        outside.append(point["block_number"])
        continue
    first = bisect.bisect_right(times, begin)
    stop = bisect.bisect_right(times, end)
    old = rates[first - 1]
    last = begin
    integral = 0
    for index in range(first, stop):
        integral += old * (times[index] - last)
        old, last = rates[index], times[index]
    integral += old * (end - last)
    if integral != int(point["cumulative_now"]) - int(point["cumulative_before"]):
        raise ValueError(f"Кумулятив расходится на блоке {point['block_number']}")
    covered += 1
if (len(trades), covered, matured, outside) != (9226, 83, 16, [23030000]):
    raise ValueError("Изменилось покрытие опубликованного набора PT-sUSDe")
print(f"swaps={len(trades)}, reconstructed={covered}, after_expiry={matured}, beyond_history={outside}")
