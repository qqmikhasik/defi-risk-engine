"""FR-EXEC-03. Котировки поддерживаемых рынков PT-sUSDe через sUSDe и USDC."""
from fractions import Fraction
from functools import lru_cache
from protocol_oracle_history import MARKET, PT, YT, calldata, words
from protocol_snapshot import address, hex_input

SUSDE = "0x9d39a5de30e57443bff2a8307a4256c8797a3497"
ACTIVE_MARKET = "0x643c3a3ba7af0151ad7e1ab5873a32aa197fd0a2"
ACTIVE_PT = "0x425c0ba61271e6b7a538a4c34a77ed825a81017c"
ACTIVE_YT = "0x44be6a203783175561a5606c00cf2d4a4a95bf1f"
EARLY_MARKET = "0xed81f8ba2941c3979de2265c295748a6b6956567"
TOKENS = {MARKET: (PT, YT), ACTIVE_MARKET: (ACTIVE_PT, ACTIVE_YT),
          EARLY_MARKET: ("0xe8483517077afa11a9b07f849cee2552f040d7b2", "0xe36c6c271779c080ba2e68e1e68410291a1b3f7a")}
USDC = "0xa0b86991c6218b36c1d19d4a2e9eb0ce3606eb48"
ROUTER = "0x263833d47ea3fa4a30f269323aba6a107f9eb14c"
VAULT = "0xba12222222228d8ba445958a75a0704d566bf2c8"
BAL_QUERIES = "0xe39b5e3b6d74016b2f6a9673d7d7493b6df549d5"
UNI_QUOTER = "0x61ffe014ba17989e743c5f6cb21bf9697530b21e"
BALANCER = "0xb819feef8f0fcdc268afe14162983a69f6bf179e"
POOL_ID = int(BALANCER + "000000000000000000000689", 16)
CURVE = "0x9c7809c813bcc67e288c56d5ce5e0225996bfcd2"
UNIV3 = "0x4e0f19d310c31be732bae1a53b465087fdbdeab8"  # комиссия пула 500/10^6
UNIV2 = "0x2289f64e11a3c6a3e23d5f0c705bb0bb7661278a"


def call_at(rpc, block_hash, target, selector, args, count):
    req = {"to": target, "data": calldata(selector, *args)}
    pin = {"blockHash": hex_input(block_hash, 32), "requireCanonical": True}
    return words(rpc.read("eth_call", [req, pin]), count)


STABLE_POOLS = (CURVE, UNIV3, UNIV2, BALANCER)


@lru_cache(maxsize=128)
def deployed_pools(rpc, block_hash, pools):
    """Возвращает только адреса с байткодом; ошибка RPC не подтверждает отсутствие."""
    pin = dict(blockHash=hex_input(block_hash, 32), requireCanonical=True)
    deployed = []
    for pool in pools:
        code = rpc.read("eth_getCode", [pool, pin])
        if not isinstance(code, str) or not code.startswith("0x"):
            raise ValueError(f"Некорректный ответ eth_getCode для {pool}")
        if code != "0x":
            if not bytes.fromhex(code[2:]):
                raise ValueError(f"Некорректный байткод {pool}")
            deployed.append(pool)
    return tuple(deployed)


def stable_reserves(rpc, block_hash, pools):
    pin = dict(blockHash=hex_input(block_hash, 32), requireCanonical=True)
    requests = {
        CURVE: [(CURVE, "4903b0d1", [0]), (CURVE, "4903b0d1", [1])],
        UNIV3: [(USDC, "70a08231", [int(UNIV3, 16)]), (SUSDE, "70a08231", [int(UNIV3, 16)])],
        UNIV2: [(UNIV2, "0902f1ac", [])],
        BALANCER: [(VAULT, "f94d4668", [POOL_ID])],
    }
    calls = [("eth_call", [dict(to=a, data=calldata(sig, *args)), pin])
             for pool in pools for a, sig, args in requests[pool]]
    answers = iter(rpc.batch(calls))
    amounts = {}
    for pool in pools:
        if pool in (CURVE, UNIV3):
            amounts[pool] = (words(next(answers), 1)[0], words(next(answers), 1)[0])
        elif pool == UNIV2:
            base, usdc, _ = words(next(answers), 3)
            amounts[pool] = (usdc, base)
        else:
            balances = words(next(answers), 11)
            if (balances[0:2] != [96, 224] or balances[3] != 3 or balances[7] != 3 or
                    balances[4:7] != [int(SUSDE, 16), int(USDC, 16), int(BALANCER, 16)]):
                raise ValueError("неожиданный состав Balancer pool")
            amounts[pool] = (balances[9], balances[8])
    return amounts


@lru_cache(maxsize=64)
def stable_pool(rpc, block_hash):
    """Выбирает единственного лидера по обоим резервам среди развёрнутых контрактов реестра."""
    try:
        amounts = stable_reserves(rpc, block_hash, STABLE_POOLS)
    except ValueError:
        deployed = deployed_pools(rpc, block_hash, STABLE_POOLS)
        if not deployed or deployed == STABLE_POOLS:
            raise
        amounts = stable_reserves(rpc, block_hash, deployed)
    # Сравниваем одни и те же токены. Для этих блоков лидер превосходит остальные по обоим запасам.
    winners = [pool for pool, (u, s) in amounts.items()
               if u and s and all(u >= a and s >= b for a, b in amounts.values())]
    if len(winners) != 1:
        raise ValueError("среди проверенных пулов нет единственного лидера по обоим токенам")
    return winners[0], amounts


@lru_cache(maxsize=64)
def small_pendle_quote(rpc, block_hash, market, buying):
    """Опорная котировка 10⁻⁶ токена с тем же направлением обмена и хешем."""
    sample = 10**12
    selector = "26e44ccf" if buying else "31562d05"
    args = ([int(market, 16), int(SUSDE, 16), sample] if buying
            else [int(market, 16), sample, int(SUSDE, 16)])
    return call_at(rpc, block_hash, ROUTER, selector, args, 5)


def embedded_costs(rpc, block_hash, market, direction, amount, output, sy_fee):
    """Разлагает потери к опорной цене. Обе суммы уже входят в net amount пула."""
    if direction == "redeem_pt":
        return 0, 0
    pool, reserves = stable_pool(rpc, block_hash)
    if pool == BALANCER:
        # Обмен одной единицы содержит собственную комиссию. Разница удельных net-цен
        # измеряет дополнительное влияние объёма, а ставка пула задаёт комиссию отдельно.
        fee_rate, = call_at(rpc, block_hash, BALANCER, "55c67628", [], 1)
        unit, wad = 10**6, 10**18
        def reference(leg, volume):
            return int(quote_leg(rpc, block_hash, market, leg, volume, include_costs=False)["amount_out"])
        base_price = Fraction(reference("base_to_usdc", wad), wad)
        if direction == "usdc_to_base":
            fee = -(-amount * fee_rate // wad)
            impact = amount - Fraction(output * unit, reference(direction, unit))
        elif direction == "base_to_usdc":
            fee = int(-(-amount * fee_rate // wad) * base_price)
            impact = amount * base_price - output
        else:
            fee = int(sy_fee * base_price)
            sample = reference(direction, wad)
            impact = ((amount - Fraction(output * wad, sample)) if direction == "base_to_pt" else
                      (Fraction(amount * sample, wad) - output)) * base_price
        return fee, max(0, int(impact))
    if pool != UNIV2:
        raise ValueError("Для нового пула отсутствует проверенное разложение затрат")
    usdc, base = reserves[pool]
    if direction in ("base_to_usdc", "usdc_to_base"):
        if direction == "base_to_usdc":
            gross = amount * usdc // base
            received = output
        else:
            gross = amount
            received = output * usdc // base
        fee = gross * 3 // 1000
        return fee, max(0, gross - fee - received)
    buying = direction == "base_to_pt"
    spot, sample_sy, sample_fee, _, _ = small_pendle_quote(rpc, block_hash, market, buying)
    # SY-sUSDe выдаёт sUSDe 1:1, что подтверждается через previewRedeem на том же блоке.
    if buying:
        expected_base = output * (sample_sy - sample_fee) // spot
        impact_base = amount - sy_fee - expected_base
    else:
        expected_base = amount * (spot + sample_fee) // 10**12
        impact_base = expected_base - output - sy_fee
    return sy_fee * usdc // base, max(0, impact_base) * usdc // base


def quote_leg(rpc, block_hash, pendle_market, direction, raw_amount, *, include_costs=None):
    """Возвращает точную котировку одного обмена для заданного блока и входного объёма."""
    market = hex_input(pendle_market, 20)
    if market not in TOKENS:
        raise ValueError(f"неподдерживаемый рынок котировок {pendle_market}")
    pt, yt = TOKENS[market]
    block_hash = hex_input(block_hash, 32)
    amount = int(raw_amount)
    if amount <= 0 or amount >= 1 << 256:
        raise ValueError("размер обмена вне диапазона")
    sy_fee = 0
    if direction in ("pt_to_base", "base_to_pt", "redeem_pt"):
        pool = market
        if direction == "pt_to_base":
            src, dst = pt, SUSDE
            output, _, sy_fee, _, _ = call_at(rpc, block_hash, ROUTER, "31562d05", [int(market, 16), amount, int(SUSDE, 16)], 5)
        elif direction == "base_to_pt":
            src, dst = SUSDE, pt
            output, _, sy_fee, _, _ = call_at(rpc, block_hash, ROUTER, "26e44ccf", [int(market, 16), int(SUSDE, 16), amount], 5)
        else:
            header = rpc.read("eth_getBlockByHash", [block_hash, False])
            if not header or hex_input(header["hash"], 32) != block_hash:
                raise ValueError("RPC вернул другой блок для погашения PT")
            expiry, = call_at(rpc, block_hash, market, "e184c9be", [], 1)
            if int(header["timestamp"], 16) < expiry:
                raise ValueError("для отдельного погашения PT срок ещё не наступил")
            src, dst = pt, SUSDE
            output, = call_at(rpc, block_hash, ROUTER, "09fa708a", [int(yt, 16), amount, int(SUSDE, 16)], 1)
    elif direction in ("base_to_usdc", "usdc_to_base"):
        selling = direction == "base_to_usdc"
        src, dst = (SUSDE, USDC) if selling else (USDC, SUSDE)
        pool, reserves = stable_pool(rpc, block_hash)
        if pool == BALANCER:
            # querySwap(SingleSwap, FundManagement); динамические bytes userData пусты.
            args = [160, 0, 0, 0, 0, POOL_ID, 0, int(src, 16), int(dst, 16), amount, 192, 0]
            output, = call_at(rpc, block_hash, BAL_QUERIES, "e969f6b3", args, 1)
        elif pool == UNIV3:
            args = [int(src, 16), int(dst, 16), amount, 500, 0]
            output = call_at(rpc, block_hash, UNI_QUOTER, "c6a5026a", args, 4)[0]
        elif pool == CURVE:
            output, = call_at(rpc, block_hash, CURVE, "5e0d443f", [int(selling), int(not selling), amount], 1)
        else:
            usdc, base = reserves[UNIV2]
            supply, target = (base, usdc) if selling else (usdc, base)
            # UniswapV2Router02.getAmountOut, комиссия 0,3%.
            output, = call_at(rpc, block_hash, "0x7a250d5630b4cf539739df2c5dacb4c659f2488d",
                              "054d50d4", [amount, supply, target], 1)
    else:
        raise ValueError(f"неизвестное направление {direction}")
    result = dict(block_hash=block_hash, pool=pool, token_in=src, token_out=dst,
                  amount_in=str(amount), amount_out=str(output))
    if include_costs or (include_costs is None and market == ACTIVE_MARKET):
        fee, impact = embedded_costs(rpc, block_hash, market, direction, amount, output, sy_fee)
        result.update(pool_fee_usdc=str(fee), slippage_usdc=str(impact))
    return result


@lru_cache(maxsize=256)
def susde_usdc_price(rpc, block_hash):
    """Минимальные единицы USDC за одну минимальную единицу sUSDe по Ethereum Core Aave."""
    provider = "0x2f39d218133afab8f2b819b1066c7e434ad94e9e"
    oracle = address(call_at(rpc, block_hash, provider, "fca513a8", [], 1)[0])
    susde, = call_at(rpc, block_hash, oracle, "b3596f07", [int(SUSDE, 16)], 1)
    usdc, = call_at(rpc, block_hash, oracle, "b3596f07", [int(USDC, 16)], 1)
    if not susde or not usdc:
        raise ValueError("Оракул Aave не подтвердил обе цены sUSDe и USDC")
    # Обе цены выражены в одной валюте. У sUSDe 18 знаков, у USDC 6.
    return Fraction(susde, usdc * 10**12)


def oracle_output(direction, amount, pt_usdc, base_usdc):
    """Пересчитывает заданный вход в минимальные единицы выходного токена без float."""
    legs = {"pt_to_base": (pt_usdc, base_usdc), "base_to_pt": (base_usdc, pt_usdc),
            "base_to_usdc": (base_usdc, 1), "usdc_to_base": (1, base_usdc)}
    if direction not in legs:
        raise ValueError(f"Неизвестное направление {direction}")
    price_in, price_out = legs[direction]
    if price_in is None or price_out is None:
        return None
    if not all(isinstance(price, (int, Fraction)) and price > 0 for price in (price_in, price_out)):
        raise ValueError("Для оракульной оценки требуются точные положительные цены")
    return int(amount * Fraction(price_in) / price_out)


def quote_with_oracle(rpc, block_hash, pendle_market, direction, raw_amount, *, pt_usdc, base_usdc, include_costs=None):
    """Сверяет наличие поддерживаемого пула и сохраняет независимую оценку на том же блоке."""
    market = hex_input(pendle_market, 20)
    block_hash = hex_input(block_hash, 32)
    amount = int(raw_amount)
    if market not in TOKENS or not 0 < amount < 2**256:
        raise ValueError("Неизвестный рынок или недопустимый размер обмена")
    if direction == "redeem_pt":
        return quote_leg(rpc, block_hash, market, direction, amount, include_costs=include_costs)
    oracle = oracle_output(direction, amount, pt_usdc, base_usdc)
    try:
        result = quote_leg(rpc, block_hash, market, direction, amount, include_costs=include_costs)
    except ValueError:
        # Отказ eth_call, нулевой резерв и ничья по ликвидности сами по себе ничего не доказывают.
        # Требуется отдельный положительный ответ Ethereum об отсутствии байткода на каждом
        # адресе проверяемой пары в реестре поддерживаемых маршрутов.
        pools = (market,) if direction in ("pt_to_base", "base_to_pt") else STABLE_POOLS
        if deployed_pools(rpc, block_hash, pools):
            raise
        result = dict(block_hash=block_hash, amount_in=str(amount), pool_missing=True)
    if oracle is not None:
        result["oracle_amount_out"] = str(oracle)
    return result


def main():
    """Повторяет обе котировки на каждый блок набора позиций, без записи в файл."""
    import argparse
    import json
    from protocol_snapshot import Rpc
    parser = argparse.ArgumentParser(description=main.__doc__)
    parser.add_argument("--rpc", required=True)
    parser.add_argument("--amount-pt", type=int, help="Объём PT в минимальных единицах, по умолчанию залог")
    parser.add_argument("snapshots", help="JSONL с публичными состояниями Morpho")
    args = parser.parse_args()
    rpc = Rpc(args.rpc)
    if int(rpc.read("eth_chainId", []), 16) != 1:
        raise ValueError("ожидается Ethereum mainnet")
    with open(args.snapshots, encoding="utf-8") as source:
        for line in source:
            record = json.loads(line)
            position = record.get("snapshot", record)
            tokens = TOKENS.get(position["pendle_market"])
            if not tokens or position["collateral_token"] != tokens[0] or position["loan_token"] != USDC:
                raise ValueError("неподдерживаемая пара токенов")
            block, market = position["block_hash"], position["pendle_market"]
            amount = position["collateral"] if args.amount_pt is None else args.amount_pt
            sell = quote_leg(rpc, block, market, "pt_to_base", amount)
            exchange = quote_leg(rpc, block, market, "base_to_usdc", sell["amount_out"])
            print(json.dumps(dict(block_number=position["block_number"], pt_to_base=sell, base_to_usdc=exchange),
                             sort_keys=True, separators=(",", ":")), flush=True)


if __name__ == "__main__":
    import sys
    try:
        main()
    except (ValueError, KeyError, OSError) as exc:
        sys.exit(str(exc))
