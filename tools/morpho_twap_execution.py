"""FR-POS-05, FR-EXEC-02/03. Входы виртуального открытия PT-sUSDe на рынках TWAP Morpho."""
from archive_opening import BLOCK, TX
from protocol_meta import ETH_USD, USDC_USD, OPENING_UNITS, WAD, feed_price
from protocol_oracle_history import MARKET, SY
from protocol_quotes import EARLY_MARKET, SUSDE, TOKENS, USDC, call_at
from protocol_snapshot import address, hex_input

SY_TOKENS = {MARKET: SY, EARLY_MARKET: "0x50cbf8837791ab3d8dcfb3ce3d1b0d128e1105d4"}
GAS_HEIGHT = 22_516_665


def execution_inputs(rpc, out):
    """Использует объём газа публичного открытия и фактическую цену газа на высоте оценки."""
    if out["block_number"] < GAS_HEIGHT:
        raise ValueError("На этой высоте образец газового бюджета Morpho ещё недоступен")
    if int(out["available_borrow_assets"]) < 0:
        raise ValueError("Долг Morpho превышает общие активы рынка")
    market, block = out["pendle_market"], out["block_hash"]
    pt, yt = TOKENS[market]
    sy = SY_TOKENS[market]
    if (out["collateral_token"] != pt or out["loan_token"] != USDC or
            list(map(address, call_at(rpc, block, market, "2c8ce6bc", [], 3))) != [sy, pt, yt]):
        raise ValueError("Активы не соответствуют проверенному маршруту PT-sUSDe/USDC")
    if out["block_number"] == GAS_HEIGHT and block != BLOCK:
        raise ValueError("Хеш блока образца газа Morpho не совпадает")
    full = rpc.read("eth_getBlockByHash", [block, True])
    if hex_input(full["hash"], 32) != block:
        raise ValueError("Ответ о цене газа относится к другому блоку")
    if block == BLOCK:
        gas_price, = [int(tx["gasPrice"], 16) for tx in full["transactions"] if tx["hash"].lower() == TX]
    else:
        prices = sorted(int(tx["gasPrice"], 16) for tx in full["transactions"])
        if not prices:
            raise ValueError("Нет цен газа исполненных транзакций блока")
        gas_price = prices[len(prices) // 2]
    rates = []
    for feed in (ETH_USD, USDC_USD):
        data = call_at(rpc, block, feed, "feaf968c", [], 5)
        if data[4] < data[0] or call_at(rpc, block, feed, "313ce567", [], 1) != [8]:
            raise ValueError("Не подтверждён раунд Chainlink для перевода газа в USDC")
        rates.append(feed_price(data, out["timestamp"]))
    gas = -(-(OPENING_UNITS * gas_price * rates[0] * 10**6) // (WAD * rates[1]))
    redeem, = call_at(rpc, block, sy, "cbe52ae3", [int(SUSDE, 16), WAD], 1)
    if redeem != WAD:
        raise ValueError("Действующий SY не конвертируется в sUSDe один к одному")
    py, current = int(out["twap_py_index"]), int(out["twap_sy_index"])
    index = py if out["twap_index_cached"] else max(py, current)
    if min(py, current, gas) <= 0:
        raise ValueError("Неположительный индекс погашения или оценка газа")
    return dict(gas_usdc=str(gas), protocol_fee_usdc="0", slippage_usdc="0",
                rebalance_cost_usdc=str(gas), redemption_num=str(redeem),
                redemption_den=str(index), morpho_gas_sample=True)
