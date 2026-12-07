#!/usr/bin/env python3
"""FR-RISK-01/02/04. Сверка линейного оракула по двум архивным узлам и с C++."""
import argparse
import hashlib
import json
from pathlib import Path
import subprocess
import time

from protocol_meta import BACKUP, BASE_FEED, LINEAR, PRIMARY, QUOTE_FEED, ROOT, WAD, YEAR
from protocol_oracle_history import words
from protocol_snapshot import Rpc, address

HEIGHTS = range(26_573_000, 26_578_000, 50)


def batch(rpc, calls):
    for attempt in range(5):
        try:
            return rpc.batch(calls)
        except (OSError, ValueError):
            if attempt == 4:
                raise
            time.sleep(1 + attempt)


def collect(first, second):
    for start in range(0, len(HEIGHTS), 5):
        heights = HEIGHTS[start:start+5]
        headers = batch(first, [("eth_getBlockByNumber", [hex(n), False]) for n in heights])
        direct = []
        for n, h in zip(heights, headers):
            if int(h["number"], 16) != n:
                raise ValueError("Узел вернул заголовок другой высоты")
            pin = dict(blockHash=h["hash"], requireCanonical=True)
            targets = [(ROOT, "2289445e"), (LINEAR, "598e5451"), (LINEAR, "204f83f9"),
                       (LINEAR, "feaf968c"), (BASE_FEED, "feaf968c"), (QUOTE_FEED, "feaf968c")]
            values = batch(first, [("eth_call", [{"to": dest, "data": "0x" + selector}, pin])
                                   for dest, selector in targets])
            active, discount, expiry = [words(v, 1)[0] for v in values[:3]]
            linear, base, quote = [words(v, 5)[1] for v in values[3:]]
            if address(active) not in (PRIMARY, BACKUP):
                raise ValueError("У метаоракула неизученная ветвь")
            direct.append(dict(number=n, hash=h["hash"], timestamp=int(h["timestamp"], 16),
                               active=address(active), discount=discount, expiry=expiry,
                               linear=linear, base=base, quote=quote))
        checks = batch(second, [("eth_call", [{"to": ROOT, "data": "0xa035b1fe"},
                                             dict(blockHash=r["hash"], requireCanonical=True)]) for r in direct])
        for row, result in zip(direct, checks):
            row["price"], = words(result, 1)
            yield row


def check(rows, probe):
    assert [r["number"] for r in rows] == list(HEIGHTS)
    for r in rows:
        assert WAD - max(0, r["expiry"] - r["timestamp"]) * r["discount"] // YEAR == r["linear"]
        num, den = (10**6, 1) if r["active"] == PRIMARY else (10**10*r["base"], r["quote"])
        assert r["linear"] * num // den == r["price"]
        price = subprocess.check_output([probe, "linear", *map(str, (r["timestamp"], r["expiry"],
                                        r["discount"], num, den))], text=True)
        assert int(price) == r["price"], r["number"]
    print("100/100 хешей: формула C++ и независимый price() совпали точно.")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--rpc", action="append")
    parser.add_argument("--data", type=Path)
    parser.add_argument("--probe")
    args = parser.parse_args()
    if args.rpc and len(args.rpc) == 2 and args.rpc[0] != args.rpc[1]:
        for item in collect(Rpc(args.rpc[0]), Rpc(args.rpc[1])):
            print(json.dumps(item, separators=(",", ":"), sort_keys=True), flush=True)
    elif args.data and args.probe:
        raw = args.data.read_bytes()
        if hashlib.sha256(raw).hexdigest() != "147e889e8e260e5febb19361a8a42ca348abf1edd7c3bf3a5e97ef20b938ee90":
            raise ValueError("Изменился архив linear-meta-v1")
        check([json.loads(s) for s in raw.splitlines()], args.probe)
    else:
        parser.error("Укажите два разных --rpc или файлы --data и --probe")
