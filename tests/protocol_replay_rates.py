"""Проверка FR-DATA-04 независимым интегрированием lastLnImpliedRate из публичных Swap."""
import bisect
import csv
import json
import hashlib
import subprocess
from pathlib import Path
import sys

trades_file, prices_file, supplement_file, probe = map(Path, sys.argv[1:])
with trades_file.open(encoding="utf-8-sig", newline="") as source:
    trades = list(csv.DictReader(source))
with prices_file.open(encoding="utf-8") as source:
    prices = [json.loads(line) for line in source]

times = [int(t["timestamp"]) for t in trades]
rates = [int(t["last_ln_implied_rate_wad"]) for t in trades]
# Дополнение сохраняет исходный CSV К3 неизменным.
supplement_bytes = supplement_file.read_bytes()
if hashlib.sha256(supplement_bytes).hexdigest() != "0cee379a78b34866cdebb9d3453ab9f4075140897b97f2d4975ff1b4939e4123":
    raise ValueError("Неверная контрольная сумма дополнения истории")
extra = json.loads(supplement_bytes)
if extra["baseline"] != trades[-1] or int(trades[-1]["block"]) + 1 != extra["first_block"]:
    raise ValueError("Дополнение начинается с другого блока")
times.extend(t["timestamp"] for t in extra["trades"])
rates.extend(int(t["last_ln_implied_rate_wad"]) for t in extra["trades"])
if times != sorted(times):
    raise ValueError("Нарушен порядок ставок")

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
    if begin < times[0] or point["block_number"] > extra["block"]:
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
    cached = int(point["cache_index"] and point["py_last_block"] == point["block_number"])
    args = (0, integral, point["twap_seconds"], end, point["expiry"],
            point["sy_index"], point["py_index_stored"], cached, point["scale"])
    price = int(subprocess.check_output([str(probe), "oracle", *map(str, args)], text=True))
    if price != int(point["price"]):
        raise ValueError(f"Цена по сделкам расходится на блоке {point['block_number']}")
    covered += 1
if (len(trades), covered, matured, outside) != (9226, 84, 16, []):
    raise ValueError("Изменилось покрытие опубликованного набора PT-sUSDe")
print(f"swaps={len(trades)}, reconstructed={covered}, after_expiry={matured}, beyond_history={outside}")
