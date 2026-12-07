"""FR-RISK-07/К3. Воспроизведение CSV сделок PT-sUSDe-5FEB2026 по публичным логам Ethereum."""
import argparse
import concurrent.futures
import csv
import hashlib
import io
import json
from pathlib import Path
import time
import urllib.request

MARKET = "0xed81f8ba2941c3979de2265c295748a6b6956567"
UPDATE = "0x5c0e21d57bb4cf91d8fe238d6f92e2685a695371b19209afcce6217b478f83e1"
SWAP = "0x829000a5bc6a12d46e30cdcecd7c56b1efd88f6d7d059da6734a04f3764557c4"
FIRST, LAST = 23_980_000, 24_386_914
FIELDS = ("block", "swap_log_index", "rate_log_index", "timestamp", "last_ln_implied_rate_wad", "block_hash")


def request(url, method, params):
    body = json.dumps(dict(jsonrpc="2.0", id=1, method=method, params=params)).encode()
    for attempt in range(4):
        try:
            req = urllib.request.Request(url, data=body, headers={"Content-Type": "application/json",
                                                                 "User-Agent": "defi-risk-engine-k3"})
            with urllib.request.urlopen(req, timeout=25) as response:
                reply = json.load(response)
            if "result" not in reply:
                raise ValueError(f"{method}: {reply.get('error')}")
            return reply["result"]
        except (OSError, ValueError):
            if attempt == 3:
                raise
            time.sleep(2**attempt)


def read_range(url, start, end, separate):
    rows = []
    queries = [[UPDATE], [SWAP]] if separate else [[[UPDATE, SWAP]]]
    for topics in queries:
        batch = request(url, "eth_getLogs", [dict(address=MARKET, fromBlock=hex(start),
                                                  toBlock=hex(end), topics=topics)])
        if len(batch) >= 1000:
            if start == end:
                raise ValueError("Один блок достиг границы выдачи")
            mid = (start + end)//2
            return read_range(url, start, mid, separate) + read_range(url, mid+1, end, separate)
        for log in batch:
            height = int(log["blockNumber"], 16)
            if (log["address"].lower() != MARKET or log.get("removed") or not start <= height <= end or
                    log["topics"][0].lower() not in (UPDATE, SWAP)):
                raise ValueError("Событие за пределами запроса")
            rows.append((height, int(log["logIndex"], 16), log["blockHash"].lower(),
                         log["transactionHash"].lower(), [x.lower() for x in log["topics"]], log["data"].lower()))
    return sorted(rows)


def capture(primary, control):
    urls = (primary, control)
    if primary == control or any(int(request(url, "eth_chainId", []), 16) != 1 for url in urls):
        raise ValueError("Нужны два независимых узла Ethereum mainnet")
    def header(n):
        def read(url):
            h = request(url, "eth_getBlockByNumber", [hex(n), False])
            return dict(number=int(h["number"], 16), hash=h["hash"], timestamp=int(h["timestamp"], 16))
        a, b = map(read, urls)
        if a != b or a["number"] != n:
            raise ValueError("Разные заголовки Ethereum")
        return a
    bounds = [header(FIRST), header(LAST), header(LAST+1)]
    if not bounds[1]["timestamp"] < 1770249600 <= bounds[2]["timestamp"]:
        raise ValueError("Последний блок не подтверждает покрытие до погашения PT")
    def verified(start):
        end = min(start+4999, LAST)
        rows = read_range(primary, start, end, False)
        other = read_range(control, start, end, True)
        if rows != other:
            raise ValueError(f"Два узла вернули разные логи в {start}..{end}")
        return rows
    logs = []
    with concurrent.futures.ThreadPoolExecutor(max_workers=3) as executor:
        for i, batch in enumerate(executor.map(verified, range(FIRST, LAST+1, 5000))):
            logs.extend(batch)
            if i % 10 == 0:
                print(f"Проверено окон: {i+1}, событий: {len(logs)}", flush=True)
    if len({(n, i) for n, i, *_ in logs}) != len(logs):
        raise ValueError("Повтор индекса лога")
    buffer = io.StringIO(newline="")
    writer = csv.writer(buffer, lineterminator="\n")
    writer.writerow(FIELDS)
    previous = None
    swaps = 0
    for block, index, block_hash, tx, topics, data in logs:
        if topics[0] == UPDATE:
            if len(topics) != 2 or len(data) != 66:
                raise ValueError("Неполный UpdateImpliedRate")
            previous = (block, block_hash, tx, index, int(topics[1], 16), int(data, 16))
        else:
            if not previous or previous[:3] != (block, block_hash, tx) or previous[3] >= index:
                raise ValueError("У Swap нет соответствующего UpdateImpliedRate")
            writer.writerow([block, index, *previous[3:], block_hash])
            swaps += 1
            previous = None
    encoded = buffer.getvalue().encode()
    return encoded, dict(market=MARKET, endpoints=urls, first=bounds[0], last=bounds[1], after=bounds[2],
                         events=len(logs), swaps=swaps, sha256=hashlib.sha256(encoded).hexdigest())


if __name__ == "__main__":
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("csv", type=Path)
    p.add_argument("--primary", default="https://mainnet.gateway.tenderly.co")
    p.add_argument("--control", default="https://rpc.mevblocker.io")
    args = p.parse_args()
    raw, meta = capture(args.primary, args.control)
    with args.csv.open("xb") as f:
        f.write(raw)
    print(json.dumps(meta, sort_keys=True))
