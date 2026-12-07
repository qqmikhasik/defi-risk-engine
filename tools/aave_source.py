#!/usr/bin/env python3
"""FR-POS-12, FR-DATA-01/07. Состояние одной позиции Ethereum Core в закреплённом блоке."""
import argparse
from contextlib import ExitStack
import hashlib
import http.client
import json
from pathlib import Path
import sqlite3
import sys
import time
import urllib.error

from protocol_snapshot import Rpc, address, hex_input
from protocol_oracle_history import calldata, words
from aave_events import market_events

POOL = "0x87870bca3f3fd6335c3f4ce8392d69350b4fa4e2"
PROVIDER = "0x2f39d218133afab8f2b819b1066c7e434ad94e9e"
USDC = "0xa0b86991c6218b36c1d19d4a2e9eb0ce3606eb48"
IMPL_SLOT = "0x360894a13ba1a3210667c828492db98dca3e2076cc3735a920a3ca505d382bbc"
KNOWN = {11: "0x728a138a4823392c2efa55e028d434f526fe03cf", 12: "0x4295fe69b3e978eb511e4558b4407ad871612fcb"}
WAD = 10**18
BPS = 10000
DISCOUNT_EVENT = "0xe7aeb8a1ea5fad231a3adab20d104ce54d73c54add2b15a9349d60e23ed3b645"
MAX = 2**256 - 1
# Проверенная цепочка PT-sUSDe-31JUL2025 в Ethereum Core (FR-RISK-01/02/04).
SUSDE_JULY = "0x3b3fb9c57858ef816833dc91565efcd85d96f634"
JULY_ADAPTER = "0x759b9b72700a129cd7ad8e53f9c99cb48fd57105"
JULY_ADAPTER_SHA = "ccd4af800ef429eabb1dee15d760baab858d7f9c5fbe25a3e3ccb03f6566e6b9"
SUSDE_FEB = "0xe8483517077afa11a9b07f849cee2552f040d7b2"
FEB_ADAPTER = "0x4e89f87f24c13819bbddb56f99b38746c91677d8"
VERIFIED_PT = {SUSDE_JULY: (JULY_ADAPTER, JULY_ADAPTER_SHA),
               SUSDE_FEB: (FEB_ADAPTER, "e40b644276e08e9a7a37e066d9ee4748b470187a141fbec59de5a2f87614e67b")}


def linear_price(base_price, rate, maturity, timestamp):
    """FR-RISK-02. PendlePriceCapAdapter округляет сам дисконт и затем итоговую цену."""
    if min(rate, maturity, timestamp) < 0:
        raise ValueError("Некорректные параметры PendlePriceCapAdapter")
    discount = rate * max(maturity - timestamp, 0) // (365 * 86400)
    if discount > WAD:
        raise ValueError("Дисконт Aave превышает цену PT")
    return max(base_price, 0) * (WAD - discount) // WAD


def up(a, b):
    return -(-a // b)


def read_position(rpc, header, pt, user):
    """Читает фактические балансы и агрегаты пула. Адреса передаются в ABI после проверки."""
    block_hash = hex_input(header["hash"], 32)
    pin = dict(blockHash=block_hash, requireCanonical=True)
    token = int(hex_input(pt, 20), 16)
    account = int(hex_input(user, 20), 16) if user is not None else None
    usdc = int(USDC, 16)

    def call(to, sig, args=(), count=1):
        raw = rpc.read("eth_call", [dict(to=to, data=calldata(sig, *args)), pin])
        return words(raw, count)

    impl = address(int(hex_input(rpc.read("eth_getStorageAt", [POOL, IMPL_SLOT, pin]), 32), 16))
    revision, = call(POOL, "0148170e")
    # LegacyData сохраняет свой ABI. Если незнакомая реализация меняет ответ, данные непригодны.
    coll = call(POOL, "35ea6a75", [token], 15)
    loan = call(POOL, "35ea6a75", [usdc], 15)
    if coll[8] == 0 or loan[10] == 0:
        raise ValueError(f"Рынок aave-v3:{pt} не найден на блоке {int(header['number'],16)}")
    collateral_bit = 1 << (2 * coll[7] + 1)
    debt_bit = 1 << (2 * loan[7])
    if account is None:
        from aave_paper import market_category
        category = market_category(rpc, block_hash, pt, coll, loan)
        config = collateral_bit | debt_bit
    else:
        category, = call(POOL, "eddf1b79", [account])
        config, = call(POOL, "4417a583", [account])
    if config & ~(collateral_bit | debt_bit):
        raise ValueError("помимо выбранной пары в состоянии счёта есть другие активы")
    ltv, lt, bonus = coll[0] & 65535, (coll[0] >> 16) & 65535, (coll[0] >> 32) & 65535
    emode = {}
    if category:
        bitmap, = call(POOL, "b0771dba", [category])
        emode["emode_collateral_bitmap"] = bitmap
        if bitmap & (1 << coll[7]):
            ltv, lt, bonus = call(POOL, "b286f467", [category], 3)
            emode.update(emode_ltv_bps=ltv, emode_lt_bps=lt, emode_bonus_bps=bonus)
    oracle = address(call(PROVIDER, "fca513a8")[0])
    pt_price, = call(oracle, "b3596f07", [token])
    usdc_price, = call(oracle, "b3596f07", [usdc])
    collateral = debt = 0
    if account is not None:
        collateral, = call(address(coll[8]), "70a08231", [account])
        debt, = call(address(loan[10]), "70a08231", [account])
        account_data = call(POOL, "bf92857c", [account], 6)
    source = address(call(oracle, "92bf2be0", [token])[0])
    expected = VERIFIED_PT.get(address(token))
    if expected and source != expected[0]:
        raise ValueError(f"Неизвестный оракул Aave для PT {pt}: {source}")
    timestamp = int(header["timestamp"], 16)
    optional = (dict(account_hf=account_data[5], account_lt=account_data[3],
                     account_collateral=account_data[0], account_debt=account_data[1])
                if account is not None else {})
    # У произвольного источника может не быть ABI линейного адаптера.
    probe = rpc.read("eth_getCode", [source, pin])
    if probe != "0x" and all(selector in probe.lower() for selector in ("df904837", "ee01e5e7", "c1cd409d")):
        principal, = call(source, "df904837")
        scale, = call(source, "ee01e5e7")
        if principal == token and scale == WAD:
            rate, = call(source, "c1cd409d")
            maturity, = call(source, "8e12c0cd")
            events = rpc.read("eth_getLogs", [{"blockHash": block_hash, "address": source, "topics": [DISCOUNT_EVENT]}])
            for event in events:
                if (event["blockHash"].lower() != block_hash or event["address"].lower() != source or
                        event.get("removed") or event["topics"] != [DISCOUNT_EVENT]):
                    raise ValueError("лог изменения ставки не принадлежит адаптеру или блоку")
                words(event["data"], 2)
            optional.update(discount_rate_wad=rate, maturity=maturity, discount_updates=len(events))
    if expected:
        if "discount_rate_wad" not in optional or hashlib.sha256(bytes.fromhex(probe[2:])).hexdigest() != expected[1]:
            raise ValueError(f"Неизвестная реализация оракула PT {pt}")
        stable = address(call(source, "4ebdc284")[0])  # ASSET_TO_USD_AGGREGATOR
        proxy = address(call(stable, "4ebdc284")[0])  # PriceCapAdapterStable → Chainlink
        aggregator = address(call(proxy, "245a7bfc")[0])
        from chainlink_age import stale_round
        optional["stale_oracle_feed"] = stale_round(rpc, block_hash, timestamp, proxy, aggregator=aggregator)
        base_price, = call(stable, "50d25bcd")
        adapter_price, = call(source, "50d25bcd")
        if (base_price >= 2**255 or adapter_price != pt_price or
                linear_price(base_price, rate, maturity, timestamp) != pt_price):
            raise ValueError("Цена по формуле PendlePriceCapAdapter отличается от оракула Aave")
        optional.update(price_oracle=oracle, adapter=source, stable=stable, chainlink_proxy=proxy,
                        chainlink_aggregator=aggregator, stable_price=base_price)
    supported_live = (account is not None and (collateral or debt) and source == JULY_ADAPTER and
                      optional["maturity"] > timestamp)
    if account is None or supported_live:
        from aave_paper import execution_inputs
        execution = execution_inputs(rpc, header, pt, loan[4], optional.get("maturity"))
        frozen = bool((coll[0] | loan[0]) & (1 << 57))
        execution["opening_ltv_bps"] = ltv if not frozen and loan[0] & (1 << 58) else 0
        optional["execution"] = execution
    return dict(**optional, **emode, event_sources=[oracle, source, address(coll[8]), address(loan[10])],
                number=int(header["number"], 16), hash=block_hash, parent=hex_input(header["parentHash"], 32),
                timestamp=timestamp, implementation=impl, revision=revision,
                liquidity_index_ray=coll[1], variable_borrow_index_ray=loan[3], emode_category=category,
                collateral=collateral, debt=debt, pt_price=pt_price, usdc_price=usdc_price,
                pt_unit=10**((coll[0] >> 48) & 255), debt_unit=10**((loan[0] >> 48) & 255),
                lt_bps=lt if config & collateral_bit else 0, bonus_bps=bonus)


def value(row):
    return (row["collateral"] * row["pt_price"] // row["pt_unit"],
            up(row["debt"] * row["usdc_price"], row["debt_unit"]))


def health(row, mode):
    coll, debt = value(row)
    if mode == "live":
        return row["account_hf"], row["account_lt"], row["account_collateral"], row["account_debt"]
    lt = row["lt_bps"]
    return (MAX if not debt else (coll * lt * WAD + debt // 2) // debt // BPS), lt, coll, debt


def max_liquidation(row, hf, collateral_value, debt_value):
    """Объёмы события для известного пула и единственной пары; все величины целые."""
    debt, collateral = row["debt"], row["collateral"]
    price, unit = row["pt_price"], row["pt_unit"]
    usdc, du, bonus = row["usdc_price"], row["debt_unit"], row["bonus_bps"]
    limit = debt
    if hf > 95 * WAD // 100 and min(collateral_value, debt_value) >= 2000 * 10**8:
        half = (debt_value * 5000 + 5000) // BPS
        if debt_value > half:
            limit = min(debt, half * du // usdc)

    def amounts(amount):
        seized = ((usdc * amount * unit) // (price * du)) * bonus // BPS
        if seized > collateral:
            return up((price * collateral * du // (usdc * unit)) * BPS, bonus), collateral
        return amount, seized

    def legal(amount):
        repaid, seized = amounts(amount)
        return (repaid == debt or seized == collateral or
                (up((debt - repaid) * usdc, du) >= 1000 * 10**8 and
                 (collateral - seized) * price // unit >= 1000 * 10**8))

    if not legal(limit):
        low, high = 0, limit
        while low < high:
            mid = (low + high + 1) // 2
            if legal(mid):
                low = mid
            else:
                high = mid - 1
        limit = low
    return amounts(limit)


def evaluate(row, mode):
    if mode not in ("live", "paper-trading", "backtest"):
        raise ValueError("неизвестный режим Aave")
    if min(row["pt_price"], row["usdc_price"], row["pt_unit"], row["debt_unit"]) <= 0:
        raise ValueError("нет цены одного из активов Aave")
    if min(row["debt"], row["collateral"]) < 0 or not 0 <= row["lt_bps"] <= BPS:
        raise ValueError("недопустимые балансы или порог Aave")
    hf, lt, collateral_value, debt_value = health(row, mode)
    known = KNOWN.get(row["revision"]) == row["implementation"]
    repaid = seized = 0
    action = "none"
    if row["debt"] and hf < WAD:
        if mode == "live":
            action = "warn"
        elif not known:
            action, repaid, seized = "assumed_full", row["debt"], row["collateral"]
        else:
            repaid, seized = max_liquidation(row, hf, collateral_value, debt_value)
            action = "full" if repaid == row["debt"] or seized == row["collateral"] else "partial"
    return hf, lt, collateral_value, debt_value, int(known), action, repaid, seized


def discount_upper(lt_bps, rate_wad, step_wad, seconds):
    """FR-RISK-18: L_U по текущей ставке и одному повышению, в WAD."""
    if not 0 <= lt_bps <= BPS or min(rate_wad, step_wad, seconds) < 0:
        raise ValueError("недопустимый сценарий дисконта Aave")
    base = 31536000 * WAD - rate_wad * seconds
    if base <= 0:
        raise ValueError("цена адаптера до изменения неположительна")
    return lt_bps * WAD * max(0, base - step_wad * seconds) // (BPS * base)


def trading_fields(row, synthetic):
    market = row.get("execution")
    if market is None:
        return ["-"]
    names = ("borrow_index", "supply_index", "borrow_apr", "pt_yield", "rebalance_cost",
             "protocol_fee", "gas", "slippage", "redemption_num", "redemption_den")
    fields = ["-" if k == "pt_yield" and market[k] is None else market[k] for k in names]
    legs = ("pt_to_base", "base_to_usdc", "usdc_to_base", "base_to_pt", "redeem_pt")
    quotes = market["quotes"]
    if len(quotes) > 1024:
        raise ValueError("слишком много котировок Aave в блоке")
    if "opening_ltv_bps" in market:
        fields.extend(("LTV", market["opening_ltv_bps"]))
    fields.append(len(quotes))
    for q in quotes:
        rate = q["kind"] == "synthetic_rate"
        missing = q["kind"] == "pool_missing"
        oracle = q.get("oracle_amount_out")
        amount = q.get("amount_out")
        if ((rate and not synthetic) or q["kind"] not in ("exact", "synthetic_rate", "pool_missing")
                or q["amount_in"] <= 0 or (amount is None) != missing or
                (amount is not None and amount < 0) or (oracle is not None and (oracle <= 0 or rate))):
            raise ValueError("непригодная котировка Aave")
        kind = 3 if missing else 2 if oracle is not None else int(rate)
        fields.extend((legs.index(q["leg"]), kind, q["amount_in"], amount or 0))
        if kind >= 2:
            fields.append(oracle if oracle is not None else "-")
    return fields


def print_row(row, mode, synthetic=False):
    if mode == "live":
        result = evaluate(row, mode)
        collateral, debt = row["collateral"], row["debt"]
    else:
        # Балансы виртуальной позиции принадлежат исполнителю. Для её открытия
        # и переоценки на этом блоке достаточно данных резерва и рынка.
        known = int(KNOWN.get(row["revision"]) == row["implementation"])
        result = (0, row["lt_bps"], 0, 0, known, "none", 0, 0)
        collateral = debt = 0
    fields = [row["number"], hex_input(row["hash"], 32), hex_input(row["parent"], 32), row["timestamp"],
              hex_input(row["implementation"], 20), row["revision"], collateral, debt, *result]
    rate = row.get("discount_rate_wad")
    bound = discount_upper(result[1], rate, WAD // 100, max(0, row["maturity"] - row["timestamp"])) if rate is not None else "-"
    fields.extend([rate if rate is not None else "-", bound, row.get("discount_updates", 0)])
    fields.extend(row[k] for k in ("pt_price", "usdc_price", "pt_unit", "debt_unit", "bonus_bps"))
    fields.append(row.get("maturity", 0))
    fields.extend(trading_fields(row, synthetic))
    if row.get("stale_oracle_feed"):
        fields.append("STALE_FEED")
    if row.get("logs"):
        fields.extend(("LOGS", len(row["logs"])))
        for log in row["logs"]:
            fields.extend((int(log["index"]), hex_input(log["address"], 20),
                           "-" if log["topic"] == "-" else hex_input(log["topic"], 32)))
    print(*fields, sep="\t", flush=True)


class AaveNode(Rpc):
    @staticmethod
    def result(response, req_id, method):
        error = response.get("error", {})
        message = str(error.get("message", "")).lower()
        if error.get("code") in (-32005, 429, 502, 503, 504) or any(
                word in message for word in ("header not found", "not canonical", "rate limit", "timeout")):
            raise ConnectionError(f"{method}: {message}")
        return Rpc.result(response, req_id, method)

    def request(self, payload):
        try:
            return super().request(payload)
        except urllib.error.HTTPError as exc:
            if exc.code in (408, 429) or exc.code >= 500:
                raise
            raise ValueError(f"Узел отказал в чтении Aave, HTTP {exc.code}") from exc


class AaveRpc:
    """FR-DATA-08. Переключает чтение на доступный узел той же сети Ethereum."""

    def __init__(self, urls):
        addresses = [url.strip() for url in urls.split(",")]
        if not all(addresses):
            raise ValueError("Пустой адрес RPC Aave")
        self.nodes = [AaveNode(url) for url in addresses]
        self.current = 0
        self.chains = {}

    def _read(self, method, *args):
        for offset in range(len(self.nodes)):
            index = (self.current + offset) % len(self.nodes)
            node = self.nodes[index]
            try:
                if index not in self.chains:
                    self.chains[index] = int(node.read("eth_chainId", []), 16)
                if self.chains[index] != 1:
                    continue
                if method == "read" and args == ("eth_chainId", []):
                    result = "0x1"
                else:
                    result = getattr(node, method)(*args)
            except (OSError, http.client.IncompleteRead):
                continue
            if self.current != index:
                print(f"Чтение Aave продолжено через узел RPC №{index + 1}", file=sys.stderr, flush=True)
            self.current = index
            return result
        if len(self.chains) == len(self.nodes) and 1 not in self.chains.values():
            raise ValueError("Среди узлов Aave нет Ethereum Core")
        raise ConnectionError("Нет доступного узла Aave в сети Ethereum")

    def read(self, method, params):
        return self._read("read", method, params)

    def batch(self, calls):
        return self._read("batch", calls)


def stream(rpc, pt, account, pause=time.sleep, headers=None, interrupted=False):
    """Читает следующее состояние только после успешного чтения всех полей текущего."""
    headers = {} if headers is None else headers
    while True:
        try:
            height = int(rpc.read("eth_blockNumber", []), 16)
            tip = next(reversed(headers), None)
            number = height if tip is None else min(tip + 1, height)
            header = rpc.read("eth_getBlockByNumber", [hex(number), False])
            if int(header["number"], 16) != number:
                raise ValueError("узел вернул другой блок")
            block_hash = hex_input(header["hash"], 32)
            if tip is not None and (number <= tip or header["parentHash"].lower() != headers[tip]):
                if number <= tip and headers.get(number) == block_hash:
                    if number == tip and interrupted:
                        yield ("RECOVERED", tip, headers[tip])
                        interrupted = False
                    pause(1)
                    continue
                ancestor = min(tip, number - 1)
                while ancestor in headers:
                    canonical = rpc.read("eth_getBlockByNumber", [hex(ancestor), False])
                    if int(canonical["number"], 16) == ancestor and canonical["hash"].lower() == headers[ancestor]:
                        break
                    ancestor -= 1
                if ancestor not in headers:
                    raise ValueError("реорганизация глубже исходного снимка Aave")
                yield ("REORG", ancestor, headers[ancestor])
                for orphan in range(ancestor + 1, tip + 1):
                    del headers[orphan]
                interrupted = True
                continue
            row = read_position(rpc, header, pt, account)
            row["logs"] = market_events(rpc, row, pt, USDC, POOL, PROVIDER)
            yield row
            headers[number] = block_hash
        except (OSError, http.client.IncompleteRead):
            if not interrupted and headers:
                tip = next(reversed(headers))
                yield ("INTERRUPTED", tip, headers[tip])
            print("Связь с узлом Aave прервана, повтор чтения", file=sys.stderr, flush=True)
            interrupted = True
            pause(1)


def network_rows(rpc, pt, account, checkpoint):
    """Восстанавливает принятые блоки и продолжает чтение с канонического предка."""
    headers = {}
    interrupted = False
    while checkpoint and checkpoint.replaying:
        row = checkpoint.recorded(["NEXT"])
        checkpoint.accepted_replay()
        if isinstance(row, dict):
            headers[row["number"]] = row["hash"]
        else:
            kind, number, block_hash = row
            if headers.get(number) != block_hash:
                raise ValueError("Сохранённое сообщение Aave не соответствует цепочке")
            if kind == "REORG":
                headers = {n: h for n, h in headers.items() if n <= number}
            interrupted = kind != "RECOVERED"
            row = tuple(row)
        yield row
    fresh = stream(rpc, pt, account, headers=headers, interrupted=interrupted)
    for row in fresh:
        if checkpoint:
            checkpoint.exchange(["NEXT"], lambda: row)
        yield row


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("mode", choices=["backtest", "paper-trading", "live"])
    p.add_argument("pt")
    p.add_argument("source")
    p.add_argument("account")
    p.add_argument("--replay", action="store_true", help="фиксированный SQLite-поток для выбранного режима")
    p.add_argument("--checkpoint", type=Path)
    p.add_argument("--lease-fd", type=int)
    args = p.parse_args()
    pt = hex_input(args.pt, 20)
    if args.mode == "backtest" or args.replay:
        path = Path(args.source).resolve()
        with sqlite3.connect(path.as_uri() + "?mode=ro", uri=True) as db:
            db.execute("BEGIN")
            meta = dict(db.execute("SELECT name,value FROM aave_meta"))
            if meta["chain_id"] != "1" or not meta["version"]:
                raise ValueError("сеть или версия набора Aave не совпадают")
            ordered = db.execute("SELECT 1 FROM sqlite_master WHERE type='table' AND name='aave_events'").fetchone()
            query = ("SELECT sequence,record FROM aave_events ORDER BY sequence" if ordered else
                     "SELECT number,snapshot FROM aave_blocks ORDER BY number")
            if meta["market"] != pt:
                first = db.execute(query).fetchone()
                if not first: raise ValueError("Набор Aave пуст")
                number = json.loads(first[1])["number"]
                raise ValueError(f"Рынок aave-v3:{pt} не найден на блоке {number}")
            digest = hashlib.sha256()
            count = 0
            for key, record in db.execute(query):
                if ordered and key != count+1:
                    raise ValueError("пропуск номера доставки Aave")
                if not ordered and json.loads(record)["number"] != key:
                    raise ValueError("номер блока расходится с ключом набора Aave")
                digest.update((record + "\n").encode())
                count += 1
            if not count or digest.hexdigest() != meta["sha256"]:
                raise ValueError(f"Набор Aave {path.name}, версия {meta['version']}: "
                                 f"ожидается {meta['sha256']}, получен {digest.hexdigest()}")
            provenance = meta.get("provenance", "fixed_aave_snapshot")
            archive = provenance == "fixed_aave_rpc"
            if archive and (args.mode != "backtest" or ordered):
                raise ValueError("Архив RPC Aave требует упорядоченных блоков в режиме backtest")
            if archive:
                first, = db.execute("SELECT min(number) FROM aave_blocks").fetchone()
                schema = meta.get("schema", "1")
                if schema == "1":
                    expected_version = f"aave-rpc-{first}-v1"
                    # Июльский v1 выходил с одним и с двумя блоками под общим номером.
                    if first == 22_470_514 and (pt != "0x3b3fb9c57858ef816833dc91565efcd85d96f634" or
                            digest.hexdigest() not in (
                                "af7af43864c7f10ac5e901c68e0df9918c734efe2c4b6ca12ea4b26312801d32",
                                "16aa5cbc2c99b84b46450b4079d35eebb939c8332908e27bfec2fb44f3636556")):
                        raise ValueError("Содержимое не соответствует архиву Aave версии "
                                         f"{expected_version}. Соберите новую версию из исходных архивов")
                elif schema == "2":
                    expected_version = f"aave-rpc-{first}-{pt}-v2-{digest.hexdigest()}"
                else:
                    raise ValueError(f"Неизвестная схема архива Aave {schema}")
                if meta["version"] != expected_version:
                    raise ValueError(f"Набор Aave требует версию {expected_version}")
            if not archive and provenance not in ("synthetic_aave", "fixed_aave_snapshot"):
                raise ValueError("неизвестное происхождение данных Aave")
            print("META", meta["version"], meta["sha256"], provenance, sep="\t", flush=True)
            if archive:
                from historical_rpc import ArchivedRpc
                from aave_paper import quote_requests
                rpc = ArchivedRpc()
                previous = None
                for number, record in db.execute(query):
                    saved = json.loads(record)
                    rpc.extend(saved["responses"])
                    header = rpc.read("eth_getBlockByNumber", [hex(number), False])
                    if (int(header["number"], 16) != number or header["hash"] != saved["hash"] or
                            (previous and (number != previous[0] + 1 or header["parentHash"] != previous[1]))):
                        raise ValueError(f"Непоследовательные блоки архива Aave на высоте {number}")
                    previous = number, header["hash"]
                    row = read_position(rpc, header, pt, None)
                    row["logs"] = market_events(rpc, row, pt, USDC, POOL, PROVIDER)
                    print_row(row, args.mode)
                    if not quote_requests(rpc, pt, row):
                        return
                return
            for _, record in db.execute(query):
                row = json.loads(record)
                kind = row.get("event", "end_block")
                if ordered and kind in ("interrupted", "reorg", "recovered"):
                    print(kind.upper(), int(row["number"]), hex_input(row["hash"],32), sep="\t", flush=True)
                elif kind == "end_block":
                    print_row(row, args.mode, provenance == "synthetic_aave")
                else:
                    raise ValueError("неизвестный вид события Aave")
        return
    account = hex_input(args.account, 20) if args.mode == "live" else None
    with ExitStack() as resources:
        checkpoint = None
        if args.checkpoint:
            from network_checkpoint import NetworkCheckpoint
            checkpoint = NetworkCheckpoint(args.checkpoint, args.lease_fd)
            resources.callback(checkpoint.close)
            checkpoint.identity(["OPEN", args.mode, pt, account], "aave-v3", None)
        serve_network(AaveRpc(args.source), pt, account, args.mode, checkpoint)


def serve_network(rpc, pt, account, mode, checkpoint):
    while True:
        try:
            chain_id = int(rpc.read("eth_chainId", []), 16)
            break
        except (OSError, http.client.IncompleteRead):
            print("Ожидание связи с узлом Aave до начального снимка", file=sys.stderr, flush=True)
            time.sleep(1)
    if chain_id != 1:
        raise ValueError("ожидается Ethereum Core")
    if mode == "paper-trading" and not (checkpoint and checkpoint.replaying):
        head = rpc.read("eth_getBlockByNumber", ["latest", False])
        pin = dict(blockHash=hex_input(head["hash"], 32), requireCanonical=True)
        number = int(head["number"], 16)
        raw = rpc.read("eth_call", [dict(to=POOL, data=calldata("35ea6a75", int(pt, 16))), pin])
        if not words(raw, 15)[8]:
            raise ValueError(f"Рынок aave-v3:{pt} не найден на блоке {number}")
        expiry, = words(rpc.read("eth_call", [dict(to=pt, data="0xe184c9be"), pin]), 1)
        if expiry <= int(head["timestamp"], 16):
            raise ValueError(f"Открытие Aave: срок погашения PT {expiry} наступил к блоку {number}")
    print("META", "ethereum-mainnet", "-", sep="\t", flush=True)
    for record in network_rows(rpc, pt, account, checkpoint):
        if isinstance(record, tuple):
            print(*record, sep="\t", flush=True)
        else:
            print_row(record, mode)
        if mode == "paper-trading" or checkpoint:
            from aave_paper import quote_requests
            if not quote_requests(rpc, pt, record, checkpoint):
                return


if __name__ == "__main__":
    try:
        main()
    except (ValueError, KeyError, TypeError, sqlite3.Error, OSError) as error:
        sys.exit(f"Ошибка источника Aave: {error}")
