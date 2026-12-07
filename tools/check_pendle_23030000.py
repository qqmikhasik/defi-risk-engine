"""FR-DATA-04/К1: восстановить TWAP по Swap после последнего блока файла К3.

Из корня репозитория в Linux после сборки protocol_probe:
python3 /path/to/check_pendle_23030000.py --repo . --probe build/tests/protocol_probe \
    --rpc https://ARCHIVE_A --rpc https://ARCHIVE_B > pendle-23030000.json
В stdout попадают только проверенные события и результат, адреса RPC не сохраняются.
"""
import argparse
import csv
import hashlib
import json
from pathlib import Path
import subprocess
import sys
import time
from urllib.error import HTTPError
from urllib.parse import urlsplit


MARKET = "0x4339ffe2b7592dc783ed13cce310531ab366deac"
ORACLE = "0x1376913337cec523b4ddead8a60edb1fa43ff1e3"
SWAP = "0x829000a5bc6a12d46e30cdcecd7c56b1efd88f6d7d059da6734a04f3764557c4"
UPDATE = "0x5c0e21d57bb4cf91d8fe238d6f92e2685a695371b19209afcce6217b478f83e1"
START = 23028135
START_HASH = "0xe59d6f16d5f5c8ed60115e1fed565583ef66c0dcc19dbcf0562d3ddb70824703"
END = 23030000
END_HASH = "0x288d83f907facae9c554bf52a3ece658e8a9f73576a60dd7ab31661e352270c4"
CSV_HASH = "6ee50677f4f411592ca91644638150130d3e54bd3aa03c554a21f4594853b59d"
ORACLES_HASH = "bbbdece3f36723e265551882a286072104b4f484c6fab24e7edf0122a409cde0"


def check(ok, message):
    if not ok:
        raise ValueError(message)


def verified_text(path, digest):
    raw = path.read_bytes()
    check(hashlib.sha256(raw).hexdigest() == digest, f"Контрольная сумма {path.name}")
    return raw.decode("utf-8")


def read_chain(node, chunk, price_node=None):
    def header(number):
        block = node.read("eth_getBlockByNumber", [hex(number), False])
        check(int(block["number"], 16) == number, "Неверная высота заголовка")
        return block["hash"].lower(), int(block["timestamp"], 16)

    check(int(node.read("eth_chainId", []), 16) == 1, "Требуется Ethereum mainnet")
    check(header(START)[0] == START_HASH and header(END)[0] == END_HASH,
          "Диапазон не соответствует закреплённой цепочке")
    result = []
    range_logs = []
    seen = set()
    for first in range(START + 1, END + 1, chunk):
        last = min(END, first + chunk - 1)
        logs = node.read("eth_getLogs", [{
            "fromBlock": hex(first), "toBlock": hex(last), "address": MARKET,
            "topics": [[SWAP, UPDATE]],
        }])
        check(isinstance(logs, list), "Нет списка логов")
        check(all(first <= int(log["blockNumber"], 16) <= last for log in logs), "Лог вне окна")
        range_logs.extend(logs)
    heights = sorted({int(log["blockNumber"], 16) for log in range_logs})
    headers = {}
    for i in range(0, len(heights), 6):
        group = heights[i:i + 6]
        replies = node.batch([("eth_getBlockByNumber", [hex(n), False]) for n in group])
        for n, reply in zip(group, replies, strict=True):
            check(int(reply["number"], 16) == n, "Неверная высота заголовка")
            headers[n] = reply["hash"].lower(), int(reply["timestamp"], 16)
    for log in range_logs:
        number = int(log["blockNumber"], 16)
        index = int(log["logIndex"], 16)
        topic = log["topics"][0].lower()
        check((number, index) not in seen, "Лог вне окна или дубль")
        check(not log.get("removed", False) and log["address"].lower() == MARKET
              and topic in (UPDATE, SWAP), "Лог не соответствует фильтру")
        block_hash, timestamp = headers[number]
        check(block_hash == log["blockHash"].lower(), "Хеш события отличается от заголовка")
        rate = None
        if topic == UPDATE:
            check(len(log["topics"]) == 2 and int(log["topics"][1], 16) == timestamp
                  and len(log["data"]) == 66, "Неверная ABI-запись ставки")
            rate = int(log["data"], 16)
        else:
            check(len(log["topics"]) == 3 and len(log["data"]) == 258, "Неверная ABI-запись Swap")
        seen.add((number, index))
        result.append((number, index, block_hash, log["transactionHash"].lower(), timestamp, topic, rate))
    price_node = price_node or node
    check(int(price_node.read("eth_chainId", []), 16) == 1, "Неверная сеть для цены")
    price = price_node.read("eth_call", [{"to": ORACLE, "data": "0xa035b1fe"},
                                    {"blockHash": END_HASH, "requireCanonical": True}])
    check(len(price) == 66 and header(END)[0] == END_HASH, "Неверный ответ price() или смена ветви")
    return sorted(result), int(price, 16)


def swap_rates(logs):
    last_update = {}
    trades = []
    for number, index, block_hash, tx, timestamp, topic, rate in logs:
        if topic == UPDATE:
            last_update[(block_hash, tx)] = (index, rate)
        else:
            update = last_update.pop((block_hash, tx), None)
            check(update is not None and update[0] < index, "Нет обновления перед Swap той же транзакции")
            trades.append(dict(block=number, block_hash=block_hash, transaction_hash=tx,
                               swap_log_index=index, rate_log_index=update[0], timestamp=timestamp,
                               last_ln_implied_rate_wad=str(update[1])))
    return trades


def integrate(rate, trades, start, stop):
    cursor = start
    integral = 0
    for trade in trades:
        timestamp = trade["timestamp"]
        check(timestamp <= stop, "Будущее событие в истории")
        if timestamp > cursor:
            integral += (timestamp - cursor) * rate
            cursor = timestamp
        rate = int(trade["last_ln_implied_rate_wad"])
    return integral + (stop - cursor) * rate


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--repo", type=Path, required=True)
    parser.add_argument("--probe", type=Path, required=True)
    parser.add_argument("--rpc", action="append", required=True)
    parser.add_argument("--chunk", type=int, default=90)
    parser.add_argument("--second-chunk", type=int, help="Размер окна для второго архива")
    parser.add_argument("--second-price-rpc", help="Архив состояния для второго источника логов")
    args = parser.parse_args()
    if (len(args.rpc) != 2 or len({urlsplit(url).hostname for url in args.rpc}) != 2
            or not all(urlsplit(url).scheme == "https" for url in args.rpc) or args.chunk < 1
            or (args.second_chunk is not None and args.second_chunk < 1)):
        parser.error("Нужны два разных HTTPS-узла и положительный размер окна")
    if args.second_price_rpc and (urlsplit(args.second_price_rpc).scheme != "https" or
            urlsplit(args.second_price_rpc).hostname == urlsplit(args.rpc[0]).hostname):
        parser.error("Вторая цена должна быть получена с независимого HTTPS-архива")
    sys.path.insert(0, str(args.repo.resolve() / "tools"))
    from protocol_snapshot import Rpc

    history = verified_text(args.repo / "bench/risk_model_pt_susde_31jul2025.csv", CSV_HASH)
    baseline = list(csv.DictReader(history.splitlines()))[-1]
    oracle_text = verified_text(args.repo / "data/protocol_morpho/oracle-v1.jsonl", ORACLES_HASH)
    target, = [row for row in map(json.loads, oracle_text.splitlines()) if row["block_number"] == END]
    start = target["timestamp"] - target["twap_seconds"]
    check(target["block_hash"] == END_HASH and target["twap_seconds"] == 900
          and int(baseline["block"]) == START and baseline["block_hash"] == START_HASH
          and int(baseline["timestamp"]) <= start, "Исходные данные")
    class ArchiveRpc(Rpc):
        """Повторяет идемпотентное архивное чтение при временном ограничении узла."""

        def request(self, payload):
            for attempt in range(6):
                try:
                    return super().request(payload)
                except HTTPError as error:
                    if error.code not in (429, 502, 503, 504) or attempt == 5:
                        raise
                    delay = error.headers.get("Retry-After", "")
                    time.sleep(max(1, min(60, int(delay))) if delay.isdecimal() else 2 ** attempt)
                except (TimeoutError, ConnectionError):
                    if attempt == 5:
                        raise
                    time.sleep(2 ** attempt)

    first = read_chain(ArchiveRpc(args.rpc[0]), args.chunk)
    price_node = ArchiveRpc(args.second_price_rpc) if args.second_price_rpc else None
    check(first == read_chain(ArchiveRpc(args.rpc[1]), args.second_chunk or args.chunk, price_node), "Два архива разошлись по событиям или цене")
    logs, network_price = first
    trades = swap_rates(logs)
    integral = integrate(int(baseline["last_ln_implied_rate_wad"]), trades, start, target["timestamp"])
    expected = int(target["cumulative_now"]) - int(target["cumulative_before"])
    check(integral == expected, f"Интеграл по событиям {integral}, разность observe {expected}")
    cached = int(target["cache_index"] and target["py_last_block"] == END)
    # Формула зависит от разности накопителей. В C++ передаём именно интеграл по событиям.
    inputs = (0, integral, target["twap_seconds"], target["timestamp"], target["expiry"],
              target["sy_index"], target["py_index_stored"], cached, target["scale"])
    price = int(subprocess.check_output([str(args.probe.resolve()), "oracle", *map(str, inputs)], text=True))
    check(price == network_price == int(target["price"]), "Реконструкция цены разошлась с Morpho.price()")
    print(json.dumps(dict(market=MARKET, first_block=START + 1, block=END, block_hash=END_HASH,
                          baseline=baseline, trades=trades, update_and_swap_logs=len(logs),
                          interval_seconds=target["twap_seconds"], integral_wad_seconds=str(integral),
                          reconstructed_price=str(price), contract_price=str(network_price)), indent=2))


if __name__ == "__main__":
    main()
