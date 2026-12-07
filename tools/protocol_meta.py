"""FR-DATA-07, FR-POS-05, FR-RISK-03/16. MetaOracle и расходы на рынке февраля 2027 г."""
import hashlib

from protocol_oracle_history import calldata, words
from protocol_quotes import ACTIVE_MARKET, ACTIVE_PT, ACTIVE_YT, SUSDE, USDC
from protocol_snapshot import ADAPTIVE_IRM, address, hex_input

WAD = 10**18
YEAR = 365 * 86400
MARKET_ID = "0x00f01e6f516adca8e48311fcbb9e86417ea8b8067d2c584dabb9d10edb220c5d"
ROOT = "0x7281b7d67725a4fa37819915b2accb6438b7c3cc"
ROOT_SHA = "9ffa898fbb7a84bc0753120c6020f933c6ef49e013adc259957a7bb68f159a57"
IMPLEMENTATION = "0x9b4655239e91dc9e1f7599bb88fba41b4542de5b"
PRIMARY = "0x65ab0b4b8b741a30bd193c3909f9c9d85056a0a2"
BACKUP = "0x37d542df8c1ec0a32867f2046696e41dc4748104"
LINEAR = "0x9f1b325d13bb04ecb9fa53dfc48363ec69186bd7"
BASE_FEED = "0xa569d910839ae8865da8f8e70fffb0cba869f961"
QUOTE_FEED = "0xc3866d726c204c0836e0677a31973c649888973d"
SY = "0xbf98480425a29197e5d99d003017f63a1e595d02"
ETH_USD = "0x5f4ec3df9cbd43714fe2740f5e3616155c5b8419"
USDC_USD = "0x8fffffd4afb6115b954bd326cbe7b4ba576818f6"
# gasUsed из receipt 0x2c8dacd99129738f820f25fc41fcc5ca20cc5b927d73e1798723bbad6c5fe097.
# Открытие PT-sUSDe через Morpho FlashLoan и два обмена. Оценка для виртуальной сделки.
OPENING_UNITS = 990824
CODE = {
    IMPLEMENTATION: "d5b92a0b106843eef7726366e29eea307782ad533c12910cab32105c965c5e17",
    PRIMARY: "fe1a718fc20abec1b1e3dc25247022de657a7559a8ab39302a954fec05db9528",
    BACKUP: "ffbedb8999e00d8dae66afeaffb6ebca40d7b52c2bc88669eee54d765f947eaf",
    LINEAR: "bb4f637676809a73afa14b3096a21bda1b35d0970155d24000d14590dc99b0fe",
    ADAPTIVE_IRM: "bf55155ac66f5485cbebe3a3739b3928aef70955256a22fed95802541e72d7ea",
}


def feed_price(row, stamp):
    _, answer, _, updated, _ = row
    if not (0 < answer < 2**255 and 0 < updated <= stamp):
        raise ValueError("Фид вернул некорректную цену или время")
    return answer


def inputs(rpc, out):
    if (out["market_id"], out["collateral_token"], out["loan_token"], out["oracle"], out["irm"]) != (
            MARKET_ID, ACTIVE_PT, USDC, ROOT, ADAPTIVE_IRM):
        return {}
    pin = dict(blockHash=out["block_hash"], requireCanonical=True)
    stamp = out["timestamp"]
    requests = [("eth_getCode", [target, pin]) for target in CODE]
    calls = [
        (ROOT, "bd8f238e", (), 1), (ROOT, "836efd31", (), 1), (ROOT, "2289445e", (), 1),
        (ROOT, "362a07ae", (), 1), (ROOT, "ad891006", (), 1),
        (ROOT, "ccc1b9cd", (), 1), (ROOT, "498e8b6e", (), 1), (ROOT, "f9e34447", (), 1),
        (ROOT, "d83ed440", (), 1),
        (LINEAR, "598e5451", (), 1), (LINEAR, "204f83f9", (), 1), (LINEAR, "d94073d4", (), 1),
        (LINEAR, "feaf968c", (), 5), (BASE_FEED, "feaf968c", (), 5), (QUOTE_FEED, "feaf968c", (), 5),
        (ACTIVE_MARKET, "2c8ce6bc", (), 3), (ACTIVE_MARKET, "e184c9be", (), 1),
        (SY, "3ba0b9a9", (), 1), (ACTIVE_YT, "d2a3584e", (), 1),
        (SY, "cbe52ae3", (int(SUSDE, 16), WAD), 1), (ACTIVE_YT, "516399df", (), 1),
        (ACTIVE_YT, "60e0a9e1", (), 1),
        (ETH_USD, "feaf968c", (), 5), (USDC_USD, "feaf968c", (), 5),
        (ETH_USD, "313ce567", (), 1), (USDC_USD, "313ce567", (), 1),
    ]
    requests.extend(("eth_call", [{"to": target, "data": calldata(selector, *args)}, pin])
                    for target, selector, args, _ in calls)
    try:
        result = rpc.batch(requests)
    except ValueError:
        # Некоторые узлы ограничивают число элементов в одном пакете.
        result = []
        for start in range(0, len(requests), 6):
            result.extend(rpc.batch(requests[start:start + 6]))
    for raw, expected in zip(result, CODE.values()):
        if hashlib.sha256(bytes.fromhex(raw.removeprefix("0x"))).hexdigest() != expected:
            return {}
    decoded = [words(raw, count) for raw, (_, _, _, count) in zip(result[len(CODE):], calls)]
    ((primary,), (backup,), (active,), (pprice,), (bprice,), (challenge,), (challenge_delay,),
     (healing,), (healing_delay,), (discount,), (expiry,), (pt,), linear, base, quote, tokens,
     (pendle_expiry,), (sy_index,), (py_index,), (redeem,), (cached,), (last,), eth, usdc,
     (eth_dec,), (usdc_dec,)) = decoded
    if ([address(primary), address(backup)] != [PRIMARY, BACKUP] or active not in (primary, backup)
            or address(pt) != ACTIVE_PT or list(map(address, tokens)) != [SY, ACTIVE_PT, ACTIVE_YT]
            or expiry != pendle_expiry or redeem != WAD or not sy_index or not py_index):
        raise ValueError("Несогласованные контракты или коэффициенты рынка PT")
    discounted = WAD - max(0, expiry - stamp) * discount // YEAR
    b = feed_price(base, stamp)
    q = feed_price(quote, stamp)
    if (linear[1] != discounted or pprice != discounted * 10**6 or
            bprice != 10**10 * discounted * b // q or
            int(out["oracle_price"]) != (pprice if active == primary else bprice)):
        raise ValueError("Цена MetaOracle расходится с формулой действующей ветви")
    # Текущее значение PY определяется Pendle по признаку кеширования и номеру блока.
    index = py_index if cached and last == out["block_number"] else max(py_index, sy_index)
    values = dict(oracle_type="linear", pendle_market=ACTIVE_MARKET, expiry=expiry,
                  base_price=str(10**24 if active == primary else WAD * 10**10 * b // q),
                  discount_wad=str(discount), redemption_num=str(WAD), redemption_den=str(index),
                  switch_seconds=challenge_delay if active == primary else healing_delay,
                  stress_rate=4 * (2 * WAD // YEAR) / WAD)
    if active == backup:
        values.update(linear_numerator=str(10**10 * b), linear_denominator=str(q))
    if active == backup or challenge:
        from chainlink_age import stale_round
        values["stale_oracle_feed"] = stale_round(rpc, out["block_hash"], stamp, BASE_FEED, base[3])
    end = challenge if active == primary else healing
    if end:
        values.update(switch_at=end, reserve_price=str(bprice if active == primary else pprice))
    block = rpc.read("eth_getBlockByHash", [out["block_hash"], True])
    if hex_input(block["hash"], 32) != out["block_hash"]:
        raise ValueError("Ответ о цене газа относится к другому блоку")
    gas_prices = sorted(int(tx["gasPrice"], 16) for tx in block["transactions"])
    if gas_prices:
        gas_price = gas_prices[len(gas_prices) // 2]
        # Верхняя медиана фактически использованных цен блока и независимые USD-фиды.
        num = OPENING_UNITS * gas_price * feed_price(eth, stamp) * 10**(usdc_dec + 6)
        den = WAD * feed_price(usdc, stamp) * 10**eth_dec
        gas = (num + den - 1) // den
        values.update(gas_usdc=str(gas), protocol_fee_usdc="0", slippage_usdc="0",
                      rebalance_cost_usdc=str(gas))
    return values
