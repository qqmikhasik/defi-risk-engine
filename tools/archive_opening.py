"""FR-POS-05/К2. Повторяет публичные чтения одного архивного открытия PT-sUSDe."""
import argparse
import json

from protocol_oracle_history import observations, MARKET, ORACLE
from protocol_quotes import BALANCER, ROUTER, SUSDE, call_at, quote_leg
from protocol_snapshot import MORPHO, Rpc, snapshot

TX = "0x2c8dacd99129738f820f25fc41fcc5ca20cc5b927d73e1798723bbad6c5fe097"
BLOCK = "0x0241bc08752ac730ba88009fe81aea9b3f1f14bd4a37cdca93f440aa61f76abc"
MARKET_ID = "0xbc552f0b14dd6f8e60b760a534ac1d8613d3539153b4d9675d697e048f2edc7e"
ACCOUNT = "0x21f1359b6dd3392d3dc567d005d83b6d017cc60d"
ETH_USD = "0x5f4ec3df9cbd43714fe2740f5e3616155c5b8419"
USDC_USD = "0x8fffffd4afb6115b954bd326cbe7b4ba576818f6"
UNIT, WAD = 10**6, 10**18
CAPITAL = 10000 * UNIT
TARGET = .6


def fetch(rpc):
    receipt = rpc.read("eth_getTransactionReceipt", [TX])
    header = rpc.read("eth_getBlockByHash", [BLOCK, False])
    if receipt["blockHash"] != BLOCK or header["hash"] != BLOCK or int(receipt["status"], 16) != 1:
        raise ValueError("Хеш или состояние архивной транзакции не совпадает")
    number = int(header["number"], 16)
    position = snapshot(rpc, MARKET_ID, ACCOUNT, number)
    if position["block_hash"] != BLOCK or position["oracle"] != ORACLE:
        raise ValueError("Снимок позиции принадлежит другому блоку или оракулу")
    prior = call_at(rpc, header["parentHash"], MORPHO, "93c52062", [int(MARKET_ID, 16), int(ACCOUNT, 16)], 3)
    if any(prior):
        raise ValueError("У владельца уже была позиция перед открытием")
    twap = observations(rpc, header)
    logs = {int(row["logIndex"], 16): row for row in receipt["logs"]}
    evidence_logs = {i: {k: logs[i][k] for k in ("address", "topics", "data")}
                     for i in (37, 43, 45, 50, 52, 62, 63, 65, 67, 71, 74)}
    gas_used = int(receipt["gasUsed"], 16)
    gas_price = int(receipt["effectiveGasPrice"], 16)
    feeds = {}
    for asset, contract in (("eth", ETH_USD), ("usdc", USDC_USD)):
        feeds[asset] = call_at(rpc, BLOCK, contract, "feaf968c", [], 5)
        if call_at(rpc, BLOCK, contract, "313ce567", [], 1) != [8]:
            raise ValueError("Ожидался фид с восемью десятичными знаками")
    gas_num = gas_used * gas_price * feeds["eth"][1] * UNIT
    gas_den = WAD * feeds["usdc"][1]
    gas_usdc = (gas_num + gas_den - 1) // gas_den

    def stable(direction, volume):
        result = quote_leg(rpc, BLOCK, MARKET, direction, volume)
        if result["pool"] != BALANCER:
            raise ValueError("На этом блоке ожидался двухсторонний лидер Balancer")
        return int(result["amount_out"])

    def pendle(volume):
        # netPtOut, netSyMinted, netSyFee, priceImpact, exchangeRateAfter
        return call_at(rpc, BLOCK, ROUTER, "26e44ccf", [int(MARKET, 16), int(SUSDE, 16), volume], 5)

    fee_wad, = call_at(rpc, BLOCK, BALANCER, "55c67628", [], 1)
    quotes = []
    net = CAPITAL - gas_usdc
    debt = int(net * TARGET / (1 - TARGET))
    for _ in range(32):
        usdc = net + debt
        base = stable("usdc_to_base", usdc)
        quote = pendle(base)
        quotes.append(dict(usdc_in=usdc, base_out=base, pendle=quote))
        value = quote[0] * int(position["oracle_price"]) // 10**36
        if abs(debt / value - TARGET) <= .001:
            break
        debt = int(value * TARGET)
    else:
        raise ValueError("Целевой LTV не достигнут")
    return dict(block=BLOCK, tx=TX, prior_position=prior, snapshot=position, twap=twap,
                gas_used=gas_used, gas_price_wei=gas_price, feeds=feeds, receipt_logs=evidence_logs,
                balancer_fee_wad=fee_wad, base_for_one_usdc=stable("usdc_to_base", UNIT),
                usdc_for_one_base=stable("base_to_usdc", WAD), pendle_for_one_base=pendle(WAD),
                opening_quotes=quotes)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--rpc", required=True)
    print(json.dumps(fetch(Rpc(parser.parse_args().rpc)), sort_keys=True, indent=2))
