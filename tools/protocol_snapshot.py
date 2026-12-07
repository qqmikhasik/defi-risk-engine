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
OJO_ROOT_SHA = "d8f938bc77cef82ceef2ddca973c1e650479463c4296274f9f914dee56387001"


class MarketNotFound(ValueError):
    """Рынок Morpho отсутствует на проверенном блоке (FR-MODE-05/К5)."""


class UnsupportedOracle(RuntimeError):
    """Известно, что активная цепочка оракула не позволяет рассчитать прогноз (FR-RISK-03)."""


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


def ojo_inputs(out, call, code_hash):
    """FR-RISK-13. Состав Ojo и входы обеих формул на том же каноническом блоке."""
    oracle = out["oracle"]
    feed = address(call(oracle, "f50a4718")[0])  # BASE_FEED_1
    # У этой сборки MorphoChainlinkOracleV2 остальные три фида и оба vault нулевые.
    # Хеш клона EIP-1167 одновременно фиксирует адрес его реализации OjoPTFeed.
    if (code_hash(feed) != "77af73f06ef283696a0eacf8691276af25bbf800b66f6668a89ef3d53cefc0c3"
            or code_hash("0x5aab95e3c6f9ba0ccfa0a17c2c7235633c7c6585")
            != "df3b4bf3a5402f0358a74bb0cc9c4a5516d297c6726ffc48f795ec435c502d77"):
        return
    twap = address(call(feed, "d84bd024")[0])  # FEED_1
    adapter = address(call(feed, "41299f94")[0])  # FEED_2
    if (code_hash(twap) != "82f62b3baa0eaa6b2d008859cb048f4b151a70318cc1dfca9790555803dba131"
            or code_hash(adapter) != "b7a8a3dbd413d23e488c3fd8ba9c3d0fc06c3f5068997b27003f9e4bd958f638"):
        return
    inner = address(call(adapter, "ea56d3db")[0])  # innerOracle
    if code_hash(inner) != "b5703c036ff592635a2d0089f73a34fd9618a81b84dcdeadd44df706ba6e1340":
        return
    market = address(call(twap, "80f55605")[0])
    sy, pt, yt = map(address, call(market, "2c8ce6bc", words=3))
    expiry, = call(inner, "204f83f9")
    if (pt != out["collateral_token"] or address(call(inner, "d94073d4")[0]) != pt
            or call(market, "e184c9be")[0] != expiry or call(twap, "0aa33a24")[0] != 1):
        raise ValueError("Разные PT или сроки погашения в компонентах Ojo")
    window, = call(twap, "26d89545")
    offset, count, before, now = call(market, "883bdbfd", (32, 2, window, 0), words=4)
    if not window or (offset, count) != (32, 2) or before > now:
        raise ValueError("Непригодные наблюдения Pendle в цепочке Ojo")
    _, twap_answer, _, t1, _ = call(twap, "feaf968c", words=5)
    _, linear_answer, _, t2, _ = call(adapter, "feaf968c", words=5)
    active = address(call(feed, "72b14462")[0])  # getActiveOracle
    scale, = call(oracle, "ce4b5bbe")
    discount, = call(inner, "598e5451")
    timestamp = out["timestamp"]
    threshold, = call(feed, "7215b0bf")
    if threshold != 86400 or any(t > timestamp or (t and timestamp - t > threshold) for t in (t1, t2)):
        raise ValueError("Устаревший фид Ojo или неизвестный предел давности")
    if (not 0 < min(twap_answer, linear_answer) <= max(twap_answer, linear_answer) < 2**64
            or linear_answer != 10**18 - discount * max(0, expiry - timestamp) // (365 * 86400)
            or active != (twap if twap_answer <= linear_answer else adapter)
            or int(out["oracle_price"]) != min(twap_answer, linear_answer) * scale):
        raise ValueError("Компоненты Ojo расходятся с price() или getActiveOracle()")
    sy_index, = call(sy, "3ba0b9a9")
    py_index, = call(yt, "d2a3584e")
    cached, = call(yt, "516399df")
    last_block, = call(yt, "60e0a9e1")
    out.update(oracle_type="ojo_pt_feed", pendle_market=market, expiry=expiry, base_feed=feed,
               twap_feed=twap, linear_feed=adapter, linear_oracle=inner, active_feed=active,
               hybrid_twap=str(twap_answer), hybrid_linear=str(linear_answer),
               hybrid_twap_at=t1, hybrid_linear_at=t2, hybrid_discount=str(discount),
               hybrid_active="twap" if active == twap else "linear", twap_seconds=window,
               twap_cumulative_before=str(before), twap_cumulative_now=str(now), twap_sy_index=str(sy_index),
               twap_py_index=str(py_index), twap_index_cached=int(bool(cached) and last_block == out["block_number"]),
               twap_scale=str(scale), feed_updated_at=t1 if active == twap else t2)


def snapshot(rpc, market_id, account, block, *, canonical_header=None):
    market_id = hex_input(market_id, 32)
    account = hex_input(account, 20)
    if canonical_header is None and int(rpc.read("eth_chainId", []), 16) != 1:
        raise ValueError("ожидается Ethereum mainnet")
    block_tag = "latest" if block == "latest" else hex(int(block))
    header = canonical_header or rpc.read("eth_getBlockByNumber", [block_tag, False])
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
    # Независимые чтения состояния и позиции закреплены одним хешем. Один сетевой обмен
    # оставляет достаточно времени обработать текущий блок до следующего.
    from protocol_meta import MARKET_ID as LINEAR_MARKET_ID
    params = call(MORPHO, "2c3c9157", [mid], 5)
    loan, token, oracle, irm = map(address, params[:4])
    if loan == ZERO or token == ZERO or oracle == ZERO:
        raise MarketNotFound(f"рынок {market_id} не найден на блоке {number}")
    if market_id == LINEAR_MARKET_ID:
        from protocol_oracle_history import calldata, words
        market_calls = (("5c60e39a", (mid,), 6), ("93c52062", (mid, int(account, 16)), 3))
        response = rpc.batch([("eth_call", [{"to": MORPHO, "data": calldata(sig, *args)}, pinned])
                              for sig, args, _ in market_calls])
        state, (_, shares, collateral) = [
            tuple(words(raw, size)) for raw, (_, _, size) in zip(response, market_calls)]
        detail = [("eth_call", [{"to": oracle, "data": "0xa035b1fe"}, pinned]),
                  ("eth_getCode", [oracle, pinned])]
        if irm != ZERO:
            detail.append(("eth_call", [{"to": irm, "data": calldata("8c00bf6b", *params, *state)}, pinned]))
        response = rpc.batch(detail)
        price, = words(response[0], 1)
        if not re.fullmatch(r"0x(?:[0-9a-fA-F]{2})+", response[1]):
            raise ValueError("узел не вернул код оракула")
        digest = hashlib.sha256(bytes.fromhex(response[1][2:])).hexdigest()
        rate = words(response[2], 1)[0] if irm != ZERO else 0
    else:
        state = call(MORPHO, "5c60e39a", [mid], 6)
        _, shares, collateral = call(MORPHO, "93c52062", [mid, int(account, 16)], 3)
        rate = 0 if irm == ZERO else call(irm, "8c00bf6b", params + state)[0]
        price, = call(oracle, "a035b1fe")
        digest = code_hash(oracle)
    out = dict(block_number=number, block_hash=block_hash, parent_hash=hex_input(header["parentHash"], 32),
               timestamp=timestamp, market_id=market_id, account=account, loan_token=loan, collateral_token=token,
               oracle=oracle, irm=irm, oracle_price=str(price), total_borrow_assets=str(state[2]),
               available_borrow_assets=str(state[0] - state[2]), total_borrow_shares=str(state[3]), borrow_shares=str(shares), collateral=str(collateral),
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
    if digest == OJO_ROOT_SHA:
        ojo_inputs(out, call, code_hash)
    if market_id == LINEAR_MARKET_ID:
        from protocol_meta import ROOT_SHA, inputs
        if digest == ROOT_SHA:
            out.update(inputs(rpc, out))
    from protocol_meta_2026 import ROOT_SHA as EARLY_META_SHA, read_inputs
    if market_id != LINEAR_MARKET_ID and digest == EARLY_META_SHA:
        read_inputs(out, call, code_hash, rpc)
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
    except (UnsupportedOracle, ValueError, KeyError, TypeError, OSError, TimeoutError, urllib.error.URLError) as error:
        print(f"Ошибка чтения позиции: {error}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
