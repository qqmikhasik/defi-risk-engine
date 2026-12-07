"""FR-RISK-01/02/04. История PendlePriceCapAdapter резерва Aave PT-sUSDe-31JUL2025."""
import argparse
import json
from urllib.parse import urlsplit
from aave_source import JULY_ADAPTER as ADAPTER, SUSDE_JULY as PT, PROVIDER, WAD, linear_price, read_position
from protocol_snapshot import Rpc, address, hex_input
from protocol_oracle_history import calldata, words

ORACLE = "0x54586be62e3c3580375ae3723c145253060ca0c2"
STABLE = "0xc26d4a1c46d884cff6de9800b6ae7a8cf48b4ff8"
PROXY = "0x3e7d1eab13ad0104d2750b8863b489d65364e32d"
AGGREGATOR = "0x0d5f4aadf3fde31bbb55db5f42c080f18ad54df5"
START = 22_900_000
STEP = 2000


def read_block(rpc, reference, block):
    """Восстанавливает цепочку по её связям и отдельно читает цену через второй узел."""
    header = rpc.read("eth_getBlockByNumber", [hex(block), False])
    if int(header["number"], 16) != block:
        raise ValueError("Получен другой блок")
    pin = dict(blockHash=hex_input(header["hash"], 32), requireCanonical=True)
    token = int(PT, 16)
    calls = (
        (PROVIDER, "fca513a8", ()), (ORACLE, "92bf2be0", (token,)),  # getPriceOracle, getSourceOfAsset
        (ADAPTER, "4ebdc284", ()), (STABLE, "4ebdc284", ()),         # ASSET_TO_USD_AGGREGATOR
        (PROXY, "245a7bfc", ()), (ADAPTER, "df904837", ()),          # aggregator, PENDLE_PRINCIPAL_TOKEN
        (ADAPTER, "c1cd409d", ()), (ADAPTER, "8e12c0cd", ()),        # discountRatePerYear, MATURITY
        (ADAPTER, "ee01e5e7", ()), (STABLE, "50d25bcd", ()),         # PERCENTAGE_FACTOR, latestAnswer
        (ADAPTER, "50d25bcd", ()), (ORACLE, "b3596f07", (token,)),   # latestAnswer, getAssetPrice
        (PROXY, "feaf968c", ()), (PT, "e184c9be", ()),               # latestRoundData, expiry
    )
    queries = [("eth_call", [dict(to=contract, data=calldata(selector, *args)), pin])
               for contract, selector, args in calls]
    values = []
    for start in range(0, len(queries), 5):
        values.extend(rpc.batch(queries[start:start + 5]))
    chain = [address(words(raw, 1)[0]) for raw in values[:6]]
    if chain != [ORACLE, ADAPTER, STABLE, PROXY, AGGREGATOR, PT]:
        raise ValueError(f"Изменился состав цепочки Aave на блоке {block}: {chain}")
    rate, maturity, scale, base_price, actual, pool_price = (words(raw, 1)[0] for raw in values[6:12])
    timestamp = int(header["timestamp"], 16)
    chainlink = words(values[12], 5)[1]
    if (scale != WAD or maturity != words(values[13], 1)[0] or base_price > chainlink
            or linear_price(base_price, rate, maturity, timestamp) != actual or actual != pool_price):
        raise ValueError(f"Цена или параметры расходятся с контрактом Aave на блоке {block}")
    check = reference.read("eth_call", [dict(to=ORACLE, data=calldata("b3596f07", token)), pin])
    reference_price, = words(check, 1)
    if reference_price != actual:
        raise ValueError(f"Независимый узел вернул другую цену на блоке {block}")
    return dict(block=block, hash=pin["blockHash"], timestamp=timestamp, rate_wad=str(rate),
                maturity=maturity, stable_price=base_price, chainlink_price=chainlink,
                adapter_price=actual, pool_price=pool_price, reference_price=reference_price,
                price_oracle=chain[0], adapter=chain[1], stable=chain[2], chainlink_proxy=chain[3],
                chainlink_aggregator=chain[4], pt=chain[5])


def capture_source(rpc, height, pt=PT, account="0x" + "f0" * 20):
    """Сохраняет исходные запросы и ответы рабочего источника Aave для одного блока."""
    raw = []

    class Record:
        def read(self, method, params):
            result = rpc.read(method, params)
            raw.append([method, params, result])
            return result

    header = rpc.read("eth_getBlockByNumber", [hex(height), False])
    header = {k: header[k] for k in ("number", "hash", "parentHash", "timestamp")}
    if int(header["number"], 16) != height:
        raise ValueError("Неверная высота блока источника")
    read_position(Record(), header, pt, account)
    return dict(header=header, pt=pt, account=account, responses=raw)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--rpc", required=True)
    parser.add_argument("--reference-rpc")
    parser.add_argument("--block", type=int, action="append")
    parser.add_argument("--capture-source", type=int)
    parser.add_argument("--pt", default=PT, help="Резерв PT для --capture-source")
    parser.add_argument("--account", default="0x" + "f0" * 20, help="Счёт на блоке --capture-source")
    args = parser.parse_args()
    if args.capture_source is not None:
        snapshot = capture_source(Rpc(args.rpc), args.capture_source, args.pt, args.account)
        print(json.dumps(snapshot, sort_keys=True, separators=(",", ":")))
        raise SystemExit(0)
    if not args.reference_rpc or urlsplit(args.reference_rpc).hostname == urlsplit(args.rpc).hostname:
        parser.error("Для сверки цены нужен независимый архив")
    rpc, reference = Rpc(args.rpc), Rpc(args.reference_rpc)
    if any(int(node.read("eth_chainId", []), 16) != 1 for node in (rpc, reference)):
        parser.error("Для проверки требуется Ethereum mainnet")
    for height in args.block or range(START, START + 100 * STEP, STEP):
        row = read_block(rpc, reference, height)
        row["reference_node"] = urlsplit(args.reference_rpc).hostname
        print(json.dumps(row, sort_keys=True, separators=(",", ":")), flush=True)
