#!/usr/bin/env python3
"""FR-RISK-02/04: наблюдения и цена оракула исторического рынка PT-sUSDe-31JUL2025."""
import argparse
import hashlib
import json
import sys
import time

from protocol_snapshot import FEED_SHA, ORACLE_SHA, Rpc, hex_input

MARKET = "0x4339ffe2b7592dc783ed13cce310531ab366deac"
SY = "0xf541aa4d6f29ec2423a0d306dbc677021a02dbc0"
PT = "0x3b3fb9c57858ef816833dc91565efcd85d96f634"
YT = "0xb7e51d15161c49c823f3951d579ded61cd27272b"
FEED = "0x559d4ab011541a3cc0ca893bfcfa1df40c6531d7"
ORACLE = "0x1376913337cec523b4ddead8a60edb1fa43ff1e3"


def calldata(selector, *args):
    if any(n < 0 or n >= 1 << 256 for n in args):
        raise ValueError("аргумент ABI вне диапазона uint256")
    return "0x" + selector + "".join(f"{n:064x}" for n in args)


def words(raw, count):
    data = hex_input(raw, count * 32)[2:]
    return [int(data[i:i+64], 16) for i in range(0, len(data), 64)]


def observations(rpc, header):
    number = int(header["number"], 16)
    block_hash = hex_input(header["hash"], 32)
    pin = dict(blockHash=block_hash, requireCanonical=True)
    calls = [(MARKET, "883bdbfd", [32, 2, 900, 0]),  # observe([900, 0])
             (MARKET, "2c8ce6bc", []), (MARKET, "e184c9be", []),  # readTokens, expiry
             (SY, "3ba0b9a9", []), (YT, "d2a3584e", []),  # exchangeRate, pyIndexStored
             (YT, "516399df", []), (YT, "60e0a9e1", []),  # cache flag / lastUpdatedBlock
             (FEED, "26d89545", []), (FEED, "80f55605", []),  # twapDuration, market
             (ORACLE, "ce4b5bbe", []), (ORACLE, "a035b1fe", [])]  # SCALE_FACTOR, price()
    requests = [("eth_call", [{"to": addr, "data": calldata(sig, *args)}, pin])
                for addr, sig, args in calls]
    requests += [("eth_getCode", [addr, pin]) for addr in (ORACLE, FEED)]
    result = []
    for start in range(0, len(requests), 4):
        for attempt in range(4):
            try:
                result.extend(rpc.batch(requests[start:start + 4]))
                break
            except (ValueError, OSError) as exc:
                if attempt == 3 or not any(x in str(exc).lower() for x in ("429", "rate limit", "503", "502", "timed out")):
                    raise
                time.sleep(2 ** (attempt + 1))
    for raw, sha in zip(result[-2:], (ORACLE_SHA, FEED_SHA)):
        if hashlib.sha256(bytes.fromhex(raw[2:])).hexdigest() != sha:
            raise ValueError(f"неподдерживаемый код цепочки оракула на блоке {number}")
    offset, size, before, now = words(result[0], 4)
    if (offset, size) != (32, 2) or now < before:
        raise ValueError("неверный ответ Pendle.observe")
    if words(result[1], 3) != [int(addr, 16) for addr in (SY, PT, YT)]:
        raise ValueError("неизвестный состав Pendle market")
    expiry, sy, stored, cache, last_block, duration, market, scale, price = (
        words(raw, 1)[0] for raw in result[2:-2])
    if market != int(MARKET, 16) or duration != 900 or cache not in (0, 1):
        raise ValueError("неподдерживаемая конфигурация TWAP")
    return dict(block_number=number, block_hash=block_hash, timestamp=int(header["timestamp"], 16),
                expiry=expiry, cumulative_before=str(before), cumulative_now=str(now),
                twap_seconds=duration, sy_index=str(sy), py_index_stored=str(stored), cache_index=cache,
                py_last_block=last_block, scale=str(scale), price=str(price))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--rpc", required=True)
    parser.add_argument("--block", action="append", type=int, required=True)
    args = parser.parse_args()
    rpc = Rpc(args.rpc)
    if int(rpc.read("eth_chainId", []), 16) != 1:
        raise ValueError("ожидается Ethereum mainnet")
    for block in args.block:
        header = rpc.read("eth_getBlockByNumber", [hex(block), False])
        if int(header["number"], 16) != block:
            raise ValueError("узел вернул другой блок")
        row = observations(rpc, header)
        print(json.dumps(row, sort_keys=True, separators=(",", ":")), flush=True)


if __name__ == "__main__":
    try:
        main()
    except (ValueError, KeyError, TypeError, OSError) as exc:
        sys.exit(str(exc))
