"""FR-POS-04/05, FR-EXEC-03. Публичные входы виртуальной петли Aave Ethereum."""
from fractions import Fraction
from functools import lru_cache
import math
import statistics
import sys

from aave_source import POOL, PROVIDER, SUSDE_FEB, USDC
from protocol_oracle_history import MARKET, PT, SY, words
from protocol_quotes import (BALANCER, EARLY_MARKET, ROUTER, SUSDE, TOKENS, UNIV2, call_at,
                             deployed_pools, embedded_costs, quote_with_oracle, susde_usdc_price)
from protocol_snapshot import address

GAS_TX = "0x892efc8cc7912d8b1c9a578a7b5df8524251e1ccf51eb6959486f57b2aaa5806"
GAS_BLOCK = "0x3e7400db8f73cfa443e9a49fce8b22098a071ad11560533786f8349cd6add604"
ETH_USD = "0x5f4ec3df9cbd43714fe2740f5e3616155c5b8419"
USDC_USD = "0x8fffffd4afb6115b954bd326cbe7b4ba576818f6"
WAD, UNIT = 10**18, 10**6
LEGS = ("pt_to_base", "base_to_usdc", "usdc_to_base", "base_to_pt", "redeem_pt")
SUPPLY = "0x2b627736bca15cd5381dcf80b0bf11fd197d01a037c52b927a881a10fb73ba61"
BORROW = "0xb3d084820fb1a9decffb176436bd02558d15fac9b0ddfed8c465bc7359d7dce0"
FLASH = "0xefefaba5e921573100900a3ad9cf29f222d995fb3b6045797eaea7521bd8d6f0"
SWAP = "0x829000a5bc6a12d46e30cdcecd7c56b1efd88f6d7d059da6734a04f3764557c4"
ROUTES = {PT: (MARKET, SY, 8),
          SUSDE_FEB: (EARLY_MARKET, "0x50cbf8837791ab3d8dcfb3ce3d1b0d128e1105d4", 31)}
FEB_GAS_TX = "0xe8fb85266289e78d64b86fd869adfa41e7042fbabaff98bf4f361d748e9304be"
FEB_GAS_BLOCK = "0x1dc703227c3c34c6459877b4deb501fb7780ec177153344e131ba4d50b5cacaa"
OPENINGS = {PT: (GAS_TX, GAS_BLOCK, (325, 335, 341, 347)),
            SUSDE_FEB: (FEB_GAS_TX, FEB_GAS_BLOCK, (846, 859, 865, 871))}


def market_category(rpc, block, pt, collateral, debt):
    if pt not in ROUTES:
        raise ValueError(f"Для PT {pt} нет проверенного маршрута исполнения Aave")
    if not all(row[0] & (1 << 56) and not row[0] & (1 << 60) for row in (collateral, debt)):
        raise ValueError("Один из резервов Aave не активен или приостановлен")
    category = ROUTES[pt][2]
    ct, = call_at(rpc, block, POOL, "b0771dba", [category], 1)
    dt, = call_at(rpc, block, POOL, "903a2c71", [category], 1)
    if not (ct & (1 << collateral[7]) and dt & (1 << debt[7])):
        raise ValueError("Пара PT/USDC не входит в проверенную категорию eMode Aave")
    return category


@lru_cache(maxsize=4)
def gas_reference(rpc, pt):
    tx, block, (swap, supply, borrow, flash) = OPENINGS[pt]
    receipt = rpc.read("eth_getTransactionReceipt", [tx])
    if (receipt["transactionHash"].lower() != tx or receipt["blockHash"].lower() != block or
            int(receipt["status"], 16) != 1):
        raise ValueError("Не подтверждён receipt атомарного открытия Aave")
    logs = {int(log["logIndex"], 16): log for log in receipt["logs"]}
    account = None
    for index, contract, topic, asset in ((swap, ROUTES[pt][0], SWAP, None), (supply, POOL, SUPPLY, pt),
                                          (borrow, POOL, BORROW, USDC), (flash, POOL, FLASH, USDC)):
        log = logs[index]
        if (log["address"].lower() != contract or log["topics"][0].lower() != topic or
                log["blockHash"].lower() != block or log.get("removed")):
            raise ValueError("Подмена рынка или события исторического открытия")
        if asset is not None:
            pos = 2 if topic == FLASH else 1
            if address(int(log["topics"][pos], 16)) != asset:
                raise ValueError("Актив события не совпадает с парой PT/USDC")
        if topic == SUPPLY:
            account = log["topics"][2]
        if topic == BORROW and log["topics"][2] != account:
            raise ValueError("Долг и залог принадлежат разным счетам")
    initiator, flash_amount, mode, premium = words(logs[flash]["data"], 4)
    if words(logs[borrow]["data"], 4)[1] != flash_amount or mode or premium:
        raise ValueError("Сумма или комиссия flash loan не соответствует открытию")
    head = rpc.read("eth_getBlockByHash", [block, False])
    if head["hash"].lower() != block:
        raise ValueError("Не подтверждён блок образца газа Aave")
    prior = call_at(rpc, head["parentHash"], POOL, "bf92857c", [int(account, 16)], 6)
    if prior[0] or prior[1]:
        raise ValueError("У счёта уже был долг или залог перед историческим открытием")
    return int(receipt["blockNumber"], 16), int(receipt["gasUsed"], 16), int(receipt["effectiveGasPrice"], 16), initiator


def execution_inputs(rpc, header, pt, borrow_rate, maturity):
    bh = header["hash"]
    if pt not in ROUTES:
        raise ValueError("Неизвестный маршрут PT Aave")
    market, sy, _ = ROUTES[pt]
    yt = TOKENS[market][1]
    try:
        tokens = call_at(rpc, bh, market, "2c8ce6bc", [], 3)
    except ValueError:
        if deployed_pools(rpc, bh, (market,)):
            raise
        tokens = None
    if tokens is not None:
        if tokens != [int(a, 16) for a in (sy, pt, yt)]:
            raise ValueError("Состав рынка Pendle не подтверждён")
        if call_at(rpc, bh, market, "e184c9be", [], 1)[0] != maturity:
            raise ValueError("Срок PT расходится с линейным адаптером Aave")
    sample_hash = OPENINGS[pt][1]
    number, gas_units, price, initiator = gas_reference(rpc, pt)
    height = int(header["number"], 16)
    if height < number or (height == number and bh != sample_hash):
        raise ValueError("До блока образца нет подтверждённой оценки газа атомарной операции Aave")
    acl = address(call_at(rpc, bh, PROVIDER, "707cd716", [], 1)[0])
    if call_at(rpc, bh, acl, "fa50f297", [initiator], 1) != [1]:
        raise ValueError("Для проверенного маршрута не подтверждена нулевая комиссия flash loan Aave")
    if bh != sample_hash:
        full = rpc.read("eth_getBlockByHash", [bh, True])
        if full["hash"].lower() != bh or not full["transactions"]:
            raise ValueError("Нет цены газа исполненных транзакций текущего блока")
        price = statistics.median_low([int(tx["gasPrice"], 16) for tx in full["transactions"]])
    feeds = []
    for feed in (ETH_USD, USDC_USD):
        round_id, value, _, updated, answered = call_at(rpc, bh, feed, "feaf968c", [], 5)
        if (not 0 < value < 1 << 255 or not 0 < updated <= int(header["timestamp"], 16) or
                answered < round_id or call_at(rpc, bh, feed, "313ce567", [], 1) != [8]):
            raise ValueError("Непригодный раунд цены газа")
        feeds.append(value)
    gas = -(-(gas_units * price * feeds[0] * UNIT) // (WAD * feeds[1]))
    redeem, = call_at(rpc, bh, ROUTER, "09fa708a", [int(yt, 16), WAD, int(SUSDE, 16)], 1)
    pt_yield = None if tokens is None else math.expm1(call_at(rpc, bh, market, "794052f3", [0], 9)[-1]/WAD)
    return dict(borrow_index=call_at(rpc,bh,POOL,"386497fd",[int(USDC,16)],1)[0],
                supply_index=call_at(rpc,bh,POOL,"d15e0053",[int(pt,16)],1)[0],
                borrow_apr=borrow_rate/10**27, pt_yield=pt_yield,
                gas=gas, protocol_fee=0, slippage=0, rebalance_cost=gas,
                redemption_num=redeem, redemption_den=WAD, quotes=[])


@lru_cache(maxsize=64)
def oracle_prices(rpc, block, pt):
    oracle = address(call_at(rpc, block, PROVIDER, "fca513a8", [], 1)[0])
    # Цены AaveOracle выражены в одних базовых единицах; PT и sUSDe имеют по 18 знаков.
    pt_price, usd = (call_at(rpc, block, oracle, "b3596f07", [int(token, 16)], 1)[0] for token in (pt, USDC))
    if min(pt_price, usd) == 0:
        raise ValueError("Цена одного из токенов маршрута в AaveOracle равна нулю")
    return Fraction(pt_price * UNIT, usd * WAD), susde_usdc_price(rpc, block)


@lru_cache(maxsize=512)
def market_quote(rpc, block, pt, leg, amount):
    pt_usdc, base_usdc = oracle_prices(rpc, block, pt)
    return quote_with_oracle(rpc, block, ROUTES[pt][0], leg, amount, pt_usdc=pt_usdc, base_usdc=base_usdc)


def execution_quote(rpc, block, pt, leg, amount):
    if amount <= 0:
        raise ValueError("Ожидается положительный объём сделки Aave")
    market, sy_token, _ = ROUTES[pt]
    quote = market_quote(rpc, block, pt, leg, amount)
    oracle = quote.get("oracle_amount_out") or "-"
    if quote.get("pool_missing"):
        return ["-", 0, 0, oracle, 1]
    result = int(quote["amount_out"])
    if leg == "redeem_pt":
        return result, 0, 0, oracle, 0
    if leg in ("usdc_to_base", "base_to_usdc"):
        if quote["pool"] == UNIV2:
            fee, impact = embedded_costs(rpc, block, market, leg, amount, result, 0)
            return result, fee, impact, oracle, 0
        if quote["pool"] != BALANCER:
            raise ValueError("Нет проверенного расчёта расходов для выбранного пула")
        rate, = call_at(rpc, block, BALANCER, "55c67628", [], 1)
        input_fee = -(-amount * rate // WAD)
        if leg == "usdc_to_base":
            fee = input_fee
            sample = int(market_quote(rpc, block, pt, leg, UNIT)["amount_out"])
            slip = amount - Fraction(result*UNIT, sample)
        else:
            price = Fraction(int(market_quote(rpc, block, pt, leg, WAD)["amount_out"]), WAD)
            fee = int(input_fee * price)
            slip = amount * price - result
    else:
        buying = leg == "base_to_pt"
        sample = int(market_quote(rpc, block, pt, leg, WAD)["amount_out"])
        base_sale = market_quote(rpc, block, pt, "base_to_usdc", WAD)
        base_price = oracle_prices(rpc, block, pt)[1] if base_sale.get("pool_missing") else Fraction(int(base_sale["amount_out"]), WAD)
        args = [int(market,16),int(SUSDE,16),amount] if buying else [int(market,16),amount,int(SUSDE,16)]
        answer = call_at(rpc,block,ROUTER,"26e44ccf" if buying else "31562d05",args,5)
        if answer[0] != result:
            raise ValueError("Котировки Pendle расходятся в одном блоке")
        sy = answer[2]
        # previewRedeem(sUSDe, netSyFee) учитывает единицы SY и базового токена.
        fee_base, = call_at(rpc,block,sy_token,"cbe52ae3",[int(SUSDE,16),sy],1)
        fee = int(fee_base * base_price)
        slip = ((amount-Fraction(result*WAD,sample)) if buying else
                (Fraction(amount*sample,WAD)-result)) * base_price
    return result, fee, max(0,int(slip)), oracle, 0


def quote_requests(rpc, pt, record, checkpoint=None):
    for line in sys.stdin:
        fields = line.rstrip("\n").split("\t")
        if fields == ["NEXT"]:
            return True
        if len(fields) != 4 or fields[0] != "QUOTE" or pt not in ROUTES:
            raise ValueError("Неизвестный запрос к котировкам Aave")
        block_hash = record["hash"] if isinstance(record, dict) else record[2]
        if fields[1] != block_hash:
            raise ValueError("Котировка запрошена вне принятого блока Aave")
        leg = int(fields[2])
        if not 0 <= leg < len(LEGS):
            raise ValueError("Неизвестная нога обмена Aave")
        def quote():
            try:
                return execution_quote(rpc, fields[1], pt, LEGS[leg], int(fields[3]))
            except (ValueError, OSError) as error:
                print(f"Котировка Aave {LEGS[leg]} недоступна ({type(error).__name__})", file=sys.stderr)
                return ["-"]

        output = checkpoint.exchange(fields, quote) if checkpoint else quote()
        print("QUOTE",*output,sep="\t",flush=True)
    return False
