"""FR-POS-05/К2, FR-EXEC-02/К1. Публичные чтения архивного открытия и увеличения плеча."""
import argparse
import json

from protocol_oracle_history import observations, MARKET, ORACLE
from protocol_quotes import BALANCER, ROUTER, SUSDE, call_at, quote_leg
from protocol_snapshot import MORPHO, Rpc, snapshot

TX = "0x2c8dacd99129738f820f25fc41fcc5ca20cc5b927d73e1798723bbad6c5fe097"
BLOCK = "0x0241bc08752ac730ba88009fe81aea9b3f1f14bd4a37cdca93f440aa61f76abc"
MARKET_ID = "0xbc552f0b14dd6f8e60b760a534ac1d8613d3539153b4d9675d697e048f2edc7e"
ACCOUNT = "0x21f1359b6dd3392d3dc567d005d83b6d017cc60d"
REBALANCE_TX = "0x1a2dce0aabc8822a5ced035eb3c2956d639dfc1288b7e45e555fcc56c3a86811"
REBALANCE_BLOCK = "0x34682522fb171c7f0a3c7480ce46c9a8ca742ce6c5e38097d2727b720c44a4bd"
REBALANCE_ACCOUNT = "0xc295007e361c22b989f709274a0ff3680bef0833"
ETH_USD = "0x5f4ec3df9cbd43714fe2740f5e3616155c5b8419"
USDC_USD = "0x8fffffd4afb6115b954bd326cbe7b4ba576818f6"
UNIT, WAD = 10**6, 10**18
CAPITAL = 10000 * UNIT
TARGET = .6


def fetch(rpc, rebalance=False):
    tx, block, account = (REBALANCE_TX, REBALANCE_BLOCK, REBALANCE_ACCOUNT) if rebalance else (TX, BLOCK, ACCOUNT)
    receipt = rpc.read("eth_getTransactionReceipt", [tx])
    header = rpc.read("eth_getBlockByHash", [block, False])
    if receipt["blockHash"] != block or header["hash"] != block or int(receipt["status"], 16) != 1:
        raise ValueError("Хеш или состояние архивной транзакции не совпадает")
    number = int(header["number"], 16)
    position = snapshot(rpc, MARKET_ID, account, number)
    if position["block_hash"] != block or position["oracle"] != ORACLE:
        raise ValueError("Снимок позиции принадлежит другому блоку или оракулу")
    prior = call_at(rpc, header["parentHash"], MORPHO, "93c52062", [int(MARKET_ID, 16), int(account, 16)], 3)
    if not rebalance and any(prior):
        raise ValueError("У владельца уже была позиция перед открытием")
    if rebalance and not (prior[1] and prior[2]):
        raise ValueError("До увеличения плеча нужны долг и залог")
    twap = observations(rpc, header)
    logs = {int(row["logIndex"], 16): row for row in receipt["logs"]}
    indices = (969, 996, 1000, 1005) if rebalance else (37, 43, 45, 50, 52, 62, 63, 65, 67, 71, 74)
    evidence_logs = {i: {k: logs[i][k] for k in ("address", "topics", "data")} for i in indices}
    gas_used = int(receipt["gasUsed"], 16)
    gas_price = int(receipt["effectiveGasPrice"], 16)
    feeds = {}
    for asset, contract in (("eth", ETH_USD), ("usdc", USDC_USD)):
        feeds[asset] = call_at(rpc, block, contract, "feaf968c", [], 5)
        if call_at(rpc, block, contract, "313ce567", [], 1) != [8]:
            raise ValueError("Ожидался фид с восемью десятичными знаками")
    gas_num = gas_used * gas_price * feeds["eth"][1] * UNIT
    gas_den = WAD * feeds["usdc"][1]
    gas_usdc = (gas_num + gas_den - 1) // gas_den

    def stable(direction, volume):
        result = quote_leg(rpc, block, MARKET, direction, volume)
        if result["pool"] != BALANCER:
            raise ValueError("На этом блоке ожидался двухсторонний лидер Balancer")
        return int(result["amount_out"])

    def pendle(volume):
        # netPtOut, netSyMinted, netSyFee, priceImpact, exchangeRateAfter
        return call_at(rpc, block, ROUTER, "26e44ccf", [int(MARKET, 16), int(SUSDE, 16), volume], 5)

    fee_wad, = call_at(rpc, block, BALANCER, "55c67628", [], 1)
    inputs = dict(block=block, tx=tx, prior_position=prior, snapshot=position, twap=twap,
                  gas_used=gas_used, gas_price_wei=gas_price, feeds=feeds, receipt_logs=evidence_logs,
                  balancer_fee_wad=fee_wad, base_for_one_usdc=stable("usdc_to_base", UNIT),
                  usdc_for_one_base=stable("base_to_usdc", WAD), pendle_for_one_base=pendle(WAD))
    def purchase(usdc):
        base = stable("usdc_to_base", usdc)
        return dict(usdc_in=usdc, base_out=base, pendle=pendle(base))

    if rebalance:
        parent = rpc.read("eth_getBlockByHash", [header["parentHash"], False])
        grandparent = rpc.read("eth_getBlockByHash", [parent["parentHash"], False])
        inputs["ancestors"] = [{k: item[k] for k in ("number", "hash", "parentHash", "timestamp")}
                               for item in (grandparent, parent)]
        borrow = int(logs[1005]["data"][66:130], 16)
        if borrow != 70 * UNIT:
            raise ValueError("Не подтверждён объём увеличения долга в выбранном Borrow")
        inputs["rebalance_quotes"] = [purchase(borrow - gas_usdc)]
        return inputs
    quotes = []
    net = CAPITAL - gas_usdc
    debt = int(net * TARGET / (1 - TARGET))
    for _ in range(32):
        usdc = net + debt
        trade = purchase(usdc)
        quotes.append(trade)
        value = trade["pendle"][0] * int(position["oracle_price"]) // 10**36
        if abs(debt / value - TARGET) <= .001:
            break
        debt = int(value * TARGET)
    else:
        raise ValueError("Целевой LTV не достигнут")
    inputs["opening_quotes"] = quotes
    return inputs


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--rpc", required=True)
    parser.add_argument("--rebalance", action="store_true")
    args = parser.parse_args()
    print(json.dumps(fetch(Rpc(args.rpc), args.rebalance), sort_keys=True, indent=2))
