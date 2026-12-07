#!/usr/bin/env python3
"""FR-DATA-01/07, FR-POS-01, FR-RISK-01/03. Читает позицию Morpho на одном блоке Ethereum."""
import argparse
import hashlib
import json
import re
import sys
import urllib.error
import urllib.request

MORPHO = "0xbbbbbbbbbb9cc5e90e3b3af64bdaf62c37eeffcb"
ADAPTIVE_IRM = "0x870ac11d48b15db9a138cf899d20f13f79ba00bc"
ZERO = "0x" + "00" * 20
# Runtime bytecode включает immutable-параметры. Для иной версии тип остаётся unknown.
ORACLE_SHA = "035ac54a5a1dff503069ae83bfdef6e064be8d2354ebcde9ba6f28a4622c130f"
FEED_SHA = "1eb15aae9b1b4f3885ae81ed410c23f04d678cf1dbabadf3d7736f6304206795"


class MarketNotFound(ValueError):
    """Рынок Morpho отсутствует на проверенном блоке (FR-MODE-05/К5)."""


def hex_input(value, size):
    if not isinstance(value, str) or not re.fullmatch(r"0x[0-9a-fA-F]{%d}" % (size * 2), value):
        raise ValueError(f"ожидается hex-строка длиной {size} байт")
    return value.lower()


def address(word):
    if word >= 1 << 160:
        raise ValueError("адрес не умещается в 20 байт")
    return f"0x{word:040x}"


class Rpc:
    """Один запрос чтения. При сбое не возвращает значения последнего успешного чтения."""

    def __init__(self, url):
        self.url = url

    def request(self, payload):
        request = urllib.request.Request(self.url, data=json.dumps(payload).encode(),
                                         headers={"Content-Type": "application/json", "User-Agent": "defi-risk-engine"})
        with urllib.request.urlopen(request, timeout=15) as response:
            return json.load(response)

    @staticmethod
    def result(response, req_id, method):
        if response.get("id") != req_id or response.get("jsonrpc") != "2.0" or response.get("result") is None:
            raise ValueError(f"{method}: {response.get('error', 'неполный ответ узла')}")
        return response["result"]

    def read(self, method, params):
        return self.result(self.request(dict(jsonrpc="2.0", id=1, method=method, params=params)), 1, method)

    def batch(self, calls):
        payload = [dict(jsonrpc="2.0", id=i, method=m, params=p) for i, (m, p) in enumerate(calls, 1)]
        replies = self.request(payload)
        if not isinstance(replies, list) or len(replies) != len(payload):
            raise ValueError("узел вернул неполный пакет ответов")
        indexed = {reply["id"]: reply for reply in replies}
        return [self.result(indexed[item["id"]], item["id"], item["method"]) for item in payload]


def snapshot(rpc, market_id, account, block):
    market_id = hex_input(market_id, 32)
    account = hex_input(account, 20)
    if int(rpc.read("eth_chainId", []), 16) != 1:
        raise ValueError("ожидается Ethereum mainnet")
    block_tag = "latest" if block == "latest" else hex(int(block))
    header = rpc.read("eth_getBlockByNumber", [block_tag, False])
    number, timestamp = (int(header[k], 16) for k in ("number", "timestamp"))
    if block_tag != "latest" and hex(number) != block_tag:
        raise ValueError("узел вернул другой блок")
    block_hash = hex_input(header["hash"], 32)
    # EIP-1898: все значения принадлежат одному каноническому хешу, включая IRM и оракул.
    pinned = dict(blockHash=block_hash, requireCanonical=True)

    def call(to, selector, args=(), words=1):
        data = "0x" + selector + "".join(f"{arg:064x}" for arg in args)
        if len(data) != 10 + 64 * len(args):
            raise ValueError("аргумент ABI выходит за границы 256 бит")
        raw = rpc.read("eth_call", [{"to": to, "data": data}, pinned])
        raw = hex_input(raw, words * 32)[2:]
        return tuple(int(raw[i:i + 64], 16) for i in range(0, len(raw), 64))

    def code_hash(target):
        raw = rpc.read("eth_getCode", [target, pinned])
        if not isinstance(raw, str) or not re.fullmatch(r"0x(?:[0-9a-fA-F]{2})+", raw):
            raise ValueError("узел не вернул код контракта")
        return hashlib.sha256(bytes.fromhex(raw[2:])).hexdigest()

    mid = int(market_id, 16)
    params = call(MORPHO, "2c3c9157", [mid], 5)  # idToMarketParams
    loan, token, oracle, irm = map(address, params[:4])
    if loan == ZERO or token == ZERO or oracle == ZERO:
        raise MarketNotFound(f"рынок {market_id} не найден на блоке {number}")
    state = call(MORPHO, "5c60e39a", [mid], 6)  # market
    _, shares, collateral = call(MORPHO, "93c52062", [mid, int(account, 16)], 3)  # position
    rate = 0 if irm == ZERO else call(irm, "8c00bf6b", params + state)[0]  # borrowRateView
    price, = call(oracle, "a035b1fe")  # price()
    digest = code_hash(oracle)
    out = dict(block_number=number, block_hash=block_hash, parent_hash=hex_input(header["parentHash"], 32),
               timestamp=timestamp, market_id=market_id, account=account, loan_token=loan, collateral_token=token,
               oracle=oracle, irm=irm, oracle_price=str(price), total_borrow_assets=str(state[2]),
               total_borrow_shares=str(state[3]), borrow_shares=str(shares), collateral=str(collateral),
               last_update=state[4], borrow_rate_wad=str(rate), lltv_wad=str(params[4]),
               oracle_type="unknown", oracle_runtime_sha256=digest)
    if digest == ORACLE_SHA:
        feed = address(call(oracle, "f50a4718")[0])
        if code_hash(feed) == FEED_SHA:
            scale, = call(oracle, "ce4b5bbe")
            _, answer, _, updated_at, _ = call(feed, "feaf968c", words=5)
            market = address(call(feed, "80f55605")[0])
            duration, = call(feed, "26d89545")
            expiry, = call(market, "e184c9be")
            if call(feed, "0aa33a24")[0] != 1 or answer >= 1 << 255 or scale * answer != price:
                raise ValueError("несогласованные данные PT_TO_ASSET / MorphoChainlinkOracleV2")
            out.update(oracle_type="pendle_pt_to_asset_twap", pendle_market=market, twap_seconds=duration,
                       expiry=expiry, base_feed=feed, base_feed_answer=str(answer),
                       feed_updated_at=updated_at, oracle_scale_factor=str(scale))
    return out


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--rpc", required=True, help="URL RPC Ethereum")
    parser.add_argument("--market", required=True, help="id рынка Morpho (bytes32)")
    parser.add_argument("--account", required=True, help="публичный адрес заёмщика")
    parser.add_argument("--block", required=True, action="append", help="номер блока (десятичный) или latest")
    args = parser.parse_args()
    try:
        for block in args.block:
            print(json.dumps(snapshot(Rpc(args.rpc), args.market, args.account, block),
                             separators=(",", ":"), sort_keys=True), flush=True)
    except (ValueError, KeyError, TypeError, OSError, TimeoutError, urllib.error.URLError) as error:
        print(f"Ошибка чтения позиции: {error}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
