#!/usr/bin/env python3
"""Сетевой источник Ethereum и запись доставки (FR-DATA-01…03/07/08, FR-MODE-02…04/07)."""

import argparse
from collections import deque
from contextlib import ExitStack
import filecmp
import os
import tempfile
from dataclasses import dataclass
from fractions import Fraction
import hashlib
import json
from pathlib import Path
import signal
import sys
import time
import urllib.error
import urllib.parse
import urllib.request

from network_checkpoint import NetworkCheckpoint
from protocol_snapshot import MORPHO, MarketNotFound, Rpc, UnsupportedOracle, ZERO, hex_input, snapshot


READ_METHODS = {
    "eth_chainId", "eth_getBlockByNumber", "eth_getBlockByHash", "eth_getLogs", "eth_call", "eth_getCode",
}
RPC_ERRORS = (OSError, TimeoutError, urllib.error.URLError, ValueError, TypeError, KeyError)
MISSING = "-"
SYNTHETIC_PAPER_SOURCE = "synthetic-paper-fixture-v1"
# IPMarket.readState(address) и IPMarket.UpdateImpliedRate(uint256,uint256).
READ_PENDLE_STATE = "0x794052f3" + "0" * 64
UPDATE_IMPLIED_RATE = "0x5c0e21d57bb4cf91d8fe238d6f92e2685a695371b19209afcce6217b478f83e1"


class ReadOnlyRpc(Rpc):
    def read(self, method, params):
        if method not in READ_METHODS:
            raise ValueError("Метод RPC отсутствует в интерфейсе чтения Ethereum")
        return super().read(method, params)

    def batch(self, calls):
        if any(method not in READ_METHODS for method, _ in calls):
            raise ValueError("Пакет содержит метод вне интерфейса чтения Ethereum")
        return super().batch(calls)


@dataclass(frozen=True)
class Header:
    number: int
    hash: str
    parent: str
    timestamp: int

    @classmethod
    def from_response(cls, result):
        return cls(int(result["number"], 16), hex_input(result["hash"], 32),
                   hex_input(result["parentHash"], 32), int(result["timestamp"], 16))


@dataclass
class Delivery:
    kind: str
    header: Header
    issue: str = "none"
    ancestor: str = ""
    index: int | None = None
    observation: dict | None = None
    parent_timestamp: int | None = None
    log: dict | None = None


class DivergentBranch(ValueError):
    pass


def indexed_rate_events(market, first, last):
    """Независимый индекс Blockscout. Достаточно одного совпадения в окне RPC."""
    params = urllib.parse.urlencode(dict(module="logs", action="getLogs", address=market,
                                         fromBlock=first, toBlock=last, topic0=UPDATE_IMPLIED_RATE))
    request = urllib.request.Request("https://eth.blockscout.com/api?" + params,
                                     headers={"User-Agent": "defi-risk-engine"})
    with urllib.request.urlopen(request, timeout=15) as response:
        answer = json.load(response)
    rows = answer.get("result")
    if answer.get("status") == "0" and answer.get("message", "").lower() == "no logs found" and rows == []:
        return False
    if answer.get("status") != "1" or not isinstance(rows, list):
        raise ValueError("Индексатор Blockscout не подтвердил полноту окна ставок")
    for entry in rows:
        if (entry["address"].lower() == market and first <= int(entry["blockNumber"], 16) <= last
                and entry["topics"][0].lower() == UPDATE_IMPLIED_RATE):
            return True
    if rows:
        raise ValueError("Индексатор вернул события вне окна ставок")
    return False


class BlockStream:
    """Принимает блок целиком после чтения привязанных к хешу логов и снимка."""

    def __init__(self, nodes, market, account, read_snapshot=snapshot, index_has_rates=indexed_rate_events, checkpoint=None, paper_economics=False):
        self.paper_economics = paper_economics
        self.nodes = nodes
        self.market = hex_input(market, 32)
        self.account = hex_input(account, 20)
        self.read_snapshot = read_snapshot
        self.index_has_rates = index_has_rates
        self.source = None
        self.queued = deque()
        self.paused = None
        self.unknown_ancestor = False
        self.accepted = {}
        self.observations = {}
        self.quotes = {}
        self.astate = None

        if checkpoint:
            checkpoint.restore(self, Header, Delivery)
            return
        missing_market = None
        last_error = None
        for index, node in enumerate(nodes):
            try:
                if int(node.read("eth_chainId", []), 16) != 1:
                    continue
                head = self._header(node, "latest")
                initial = self._observe(node, head)
                self.source = index
                self.astate = self.initial = Delivery("start", head, observation=initial)
                self.accepted[head.number] = head
                self.observations[head.hash] = initial
                break
            except MarketNotFound as error:
                if missing_market is None:
                    missing_market = error
            except RPC_ERRORS as error:
                last_error = error
                continue
        else:
            if missing_market is not None:
                raise missing_market
            message = "Нет доступного начального снимка выбранного рынка Ethereum"
            # Текст HTTP-исключения может содержать приватный URL узла.
            if last_error is not None:
                message += f" ({type(last_error).__name__})"
            raise ValueError(message)

    @staticmethod
    def _header(node, number):
        header = Header.from_response(node.read("eth_getBlockByNumber", [number, False]))
        if number != "latest" and header.number != int(number, 16):
            raise DivergentBranch("Получен заголовок другой высоты")
        return header

    @staticmethod
    def _log_implied_rate(node, market, header):
        pinned = {"blockHash": header.hash, "requireCanonical": True}
        data = node.read("eth_call", [{"to": market, "data": READ_PENDLE_STATE}, pinned])
        return str(int(hex_input(data, 9 * 32)[-64:], 16))

    def _observe(self, node, header):
        if self.read_snapshot is snapshot:
            canonical = dict(number=hex(header.number), hash=header.hash,
                             parentHash=header.parent, timestamp=hex(header.timestamp))
            result = snapshot(node, self.market, self.account, header.number, canonical_header=canonical)
        else:
            result = self.read_snapshot(node, self.market, self.account, header.number)
        if result["block_hash"] != header.hash:
            raise DivergentBranch("Снимок относится к другому хешу блока")
        result.setdefault("market_id", self.market)
        if self.read_snapshot is snapshot and result.get("pendle_market"):
            try:
                result["log_implied_rate_wad"] = self._log_implied_rate(
                    node, result["pendle_market"], header)
            except RPC_ERRORS:
                # Не подменяем отсутствующий MarketState ценой или старой ставкой.
                pass
        if self.read_snapshot is snapshot and result.get("oracle_type") == "pendle_pt_to_asset_twap":
            try:
                from protocol_oracle_history import observations
                twap = observations(node, {"number": hex(header.number), "hash": header.hash,
                                           "timestamp": hex(header.timestamp)})
                if (twap["block_hash"] == header.hash and twap["price"] == result["oracle_price"] and
                        twap["twap_seconds"] == result["twap_seconds"] and
                        twap["expiry"] == result["expiry"]):
                    result.update(twap_cumulative_before=twap["cumulative_before"],
                                  twap_cumulative_now=twap["cumulative_now"],
                                  twap_sy_index=twap["sy_index"],
                                  twap_py_index=twap["py_index_stored"],
                                  twap_index_cached=int(twap["cache_index"] and
                                                        twap["py_last_block"] == header.number),
                                  twap_scale=twap["scale"])
            except (ImportError, *RPC_ERRORS):
                # Фактические балансы и price() остаются доступны независимо от формулы.
                pass
        if self.paper_economics and "twap_cumulative_now" in result:
            from morpho_twap_execution import SY_TOKENS, execution_inputs
            if result.get("pendle_market") in SY_TOKENS:
                try:
                    result.update(execution_inputs(node, result))
                except RPC_ERRORS:
                    pass
        return result

    def implied_rates(self, block_hash, seconds):
        """Базовая ставка до окна, затем события Pendle в каноническом порядке."""
        tip = next((header for header in self.accepted.values() if header.hash == block_hash), None)
        market = self.observations.get(block_hash, {}).get("pendle_market")
        if tip is None or not market or seconds <= 0:
            raise ValueError("Нет входов для истории implied rate")
        node = self.nodes[self.source]
        cutoff = tip.timestamp - seconds
        lo, hi = 0, tip.number
        while lo + 1 < hi:
            mid = lo + (hi - lo) // 2
            if self._header(node, hex(mid)).timestamp <= cutoff:
                lo = mid
            else:
                hi = mid
        baseline = self._header(node, hex(lo))
        if baseline.timestamp > cutoff:
            raise ValueError("Нет начальной ставки до окна калибровки")
        prior_rate = self._log_implied_rate(node, market, baseline)
        rows = [(cutoff, prior_rate, baseline.hash)]
        for start in range(baseline.number + 1, tip.number + 1, 5000):
            end = min(start + 4999, tip.number)
            headers = {}
            logs = node.read("eth_getLogs", [{"address": market, "topics": [UPDATE_IMPLIED_RATE],
                                             "fromBlock": hex(start), "toBlock": hex(end)}])
            if not isinstance(logs, list):
                raise ValueError("Узел вернул неверный формат истории ставок")
            if not logs and self.index_has_rates(market, start, end):
                raise ValueError(f"Неполная история ставок: узел вернул пустое окно {start}–{end}, "
                                 "а Blockscout нашёл события")
            by_index = {}
            for log in logs:
                number = int(log["blockNumber"], 16)
                index = int(log["logIndex"], 16)
                if (number < start or number > end or log.get("removed", False) or
                        log["address"].lower() != market or len(log["topics"]) != 2 or
                        log["topics"][0].lower() != UPDATE_IMPLIED_RATE):
                    raise DivergentBranch("Лог ставки расходится с запросом")
                if number not in headers:
                    headers[number] = self._header(node, hex(number))
                current = headers[number]
                if (current.hash != log["blockHash"].lower() or
                        current.timestamp != int(hex_input(log["topics"][1], 32), 16)):
                    raise DivergentBranch("Событие ставки не принадлежит каноническому блоку")
                rate = str(int(hex_input(log["data"], 32), 16))
                key = (number, index)
                row = (current.timestamp, rate, current.hash)
                if key in by_index and by_index[key] != row:
                    raise DivergentBranch("У одного индекса лога ставки два разных значения")
                by_index.setdefault(key, row)
            rows.extend(by_index[key] for key in sorted(by_index))
        if (self._header(node, hex(tip.number)) != tip or
                self._header(node, hex(baseline.number)) != baseline):
            raise DivergentBranch("Ветвь изменилась во время чтения истории ставок")
        return rows

    def _logs(self, node, header, observation):
        addresses = [MORPHO, observation["oracle"]]
        addresses.extend(observation[name] for name in ("pendle_market", "base_feed")
                         if observation.get(name))
        entries = node.read("eth_getLogs", [{"blockHash": header.hash, "address": addresses}])
        unique = {}
        for log in entries:
            if (log.get("removed", False) or hex_input(log["blockHash"], 32) != header.hash or
                    int(log["blockNumber"], 16) != header.number):
                raise DivergentBranch("Получен лог из другого блока")
            address = hex_input(log["address"], 20)
            if address not in addresses:
                raise DivergentBranch("Получен лог контракта вне фильтра")
            if address == MORPHO and self.market not in [topic.lower() for topic in log["topics"][1:]]:
                continue
            index = int(log["logIndex"], 16)
            if index in unique and log != unique[index]:
                raise DivergentBranch("У одного индекса лога разные значения")
            unique.setdefault(index, log)
        return unique

    def _heads(self):
        heads = {}
        for index, node in enumerate(self.nodes):
            try:
                if index != self.source and int(node.read("eth_chainId", []), 16) != 1:
                    continue
                heads[index] = self._header(node, "latest")
            except RPC_ERRORS:
                continue
        return heads

    def _interrupt(self, issue):
        if self.paused != issue:
            self.paused = issue
            return Delivery("interrupted", self.astate.header, issue=issue)
        return None

    def _resolve_fork(self, node, head):
        candidates = (number for number in reversed(self.accepted) if number <= head.number)
        common = next((number for number in candidates
                       if self._header(node, hex(number)).hash == self.accepted[number].hash), None)
        self.paused = "reorganization"
        if common is None:
            self.unknown_ancestor = True
            return Delivery("reorg", head, issue=self.paused)
        ancestor = self.accepted[common]
        stale_numbers = [number for number in self.accepted if number > common]
        for number in stale_numbers:
            self.accepted.pop(number)
        self.astate = Delivery("end_block", ancestor, observation=self.observations[ancestor.hash])
        return Delivery("reorg", head, issue=self.paused, ancestor=ancestor.hash)

    def _advance(self, node, header):
        parent = self.astate.header
        if header.parent != parent.hash:
            raise DivergentBranch("Родитель нового блока расходится с принятой цепочкой")
        observation = self._observe(node, header)
        logs = self._logs(node, header, observation)
        self.queued.extend(Delivery("log", header, index=index, log=log)
                           for index, log in logs.items())
        self.astate = Delivery("end_block", header, observation=observation,
                               parent_timestamp=parent.timestamp)
        self.accepted[header.number] = header
        self.observations[header.hash] = observation
        self.queued.append(self.astate)
        return self.queued.popleft()

    def next(self):
        if self.queued:
            return self.queued.popleft()
        while True:
            if self.unknown_ancestor:
                time.sleep(2)
                continue
            heads = self._heads()
            if not heads:
                failure = self._interrupt("disconnected")
            else:
                best = max(head.number for head in heads.values())
                contenders = [index for index, head in heads.items() if head.number == best]
                if len({heads[index].hash for index in contenders}) > 1:
                    failure = self._interrupt("node_disagreement")
                elif best < self.astate.header.number:
                    failure = self._interrupt("lagging_node")
                else:
                    chosen = self.source if self.source in contenders else contenders[0]
                    failure = self._next_on_node(chosen, heads[chosen])
            if failure:
                return failure
            time.sleep(2)

    def _next_on_node(self, chosen, head):
        old_source = self.source
        self.source = chosen
        node = self.nodes[chosen]
        if old_source != chosen and self.paused is None:
            return self._interrupt("lagging_node" if self._is_readable(old_source) else "disconnected")

        accepted = self.astate.header
        try:
            if head.number == accepted.number:
                parent_ok = head.hash == accepted.hash
            elif head.number == accepted.number + 1:
                parent_ok = head.parent == accepted.hash
            else:
                parent_ok = self._header(node, hex(accepted.number)).hash == accepted.hash
            if not parent_ok:
                return self._resolve_fork(node, head)
            if head.number > accepted.number + 1 and self.paused is None:
                return self._interrupt("stale_data")
            if head.number > accepted.number:
                next_head = head if head.number == accepted.number + 1 else self._header(
                    node, hex(accepted.number + 1))
                return self._advance(node, next_head)
            if self.paused is not None:
                self.paused = None
                return Delivery("recovered", accepted, observation=self.astate.observation)
        except DivergentBranch:
            return self._interrupt("reorganization")
        except RPC_ERRORS:
            self.source = chosen
            return self._interrupt("disconnected")
        return None

    def _is_readable(self, index):
        try:
            self._header(self.nodes[index], "latest")
            return True
        except RPC_ERRORS:
            return False

    def quote_leg(self, block_hash, leg, amount):
        key = (block_hash, leg, amount)
        if key in self.quotes:
            return self.quotes[key]
        observation = self.observations.get(block_hash)
        if observation is None or not observation.get("pendle_market"):
            return [MISSING, MISSING, "0"]
        try:
            from protocol_quotes import quote_with_oracle, susde_usdc_price
            node = self.nodes[self.source]
            try:
                base_price = susde_usdc_price(node, block_hash)
            except RPC_ERRORS:
                base_price = None
            pt_price = Fraction(int(observation["oracle_price"]), 10**36)
            quote = quote_with_oracle(node, block_hash, observation["pendle_market"], leg, amount,
                                      pt_usdc=pt_price, base_usdc=base_price,
                                      include_costs=observation.get("morpho_gas_sample"))
        except (ImportError, *RPC_ERRORS):
            return [MISSING, MISSING, "0"]
        result = [field(quote.get("amount_out")), field(quote.get("oracle_amount_out")),
                  "1" if quote.get("pool_missing") else "0"]
        if quote.get("pool_fee_usdc") is not None:
            result.extend([str(quote["pool_fee_usdc"]), str(quote["slippage_usdc"])])
        self.quotes[key] = result
        return result

    def previous_quote(self, block_hash, leg, amount):
        active = next((block for block in self.accepted.values() if block.hash == block_hash), None)
        if active is None:
            return [MISSING]
        for number, prior in reversed(self.accepted.items()):
            if number >= active.number:
                continue
            recorded = self.quotes.get((prior.hash, leg, amount))
            if recorded and recorded[0] != MISSING and recorded[1] == MISSING:
                # Старые checkpoint сохраняли только котировку пула. Дополняем её ценой того же блока.
                from protocol_quotes import TOKENS, oracle_output, susde_usdc_price
                observation = self.observations.get(prior.hash, {})
                if observation.get("pendle_market") in TOKENS and leg != "redeem_pt":
                    try:
                        pt_price = Fraction(int(observation["oracle_price"]), 10**36)
                        base = susde_usdc_price(self.nodes[self.source], prior.hash)
                        recorded[1] = field(oracle_output(leg, int(amount), pt_price, base))
                    except RPC_ERRORS:
                        pass
            if recorded is None and prior.hash in self.observations:
                # В сохранённом каноническом блоке можно восстановить котировку на нужный объём.
                recorded = self.quote_leg(prior.hash, leg, amount)
            if recorded and recorded[0] != MISSING and recorded[1] != MISSING and int(recorded[1]) > 0:
                return [*header_fields(prior), *recorded[:2]]
        return [MISSING]


def encode(value):
    return json.dumps(value, ensure_ascii=False, separators=(",", ":")).encode("utf-8") + b"\n"


class Recorder:
    """Фиксирует только полностью обработанные C++ циклом запросы."""

    def __init__(self, path, source=None, checkpoint=None):
        if source not in (None, SYNTHETIC_PAPER_SOURCE):
            raise ValueError("Неизвестное происхождение записи")
        self.checkpoint = checkpoint
        self.staged = []
        self.pending_path = None
        self.digest = hashlib.sha256()
        header = encode({"schema": 1, "source": source} if source else {"schema": 1})
        if path and checkpoint and checkpoint.replaying:
            # Сначала воссоздаём полную запись во временном файле на том же томе.
            with tempfile.NamedTemporaryFile(dir=path.parent, prefix=path.name+".recover-",
                                             delete=False) as candidate:
                self.file = candidate
                replacement = Path(candidate.name)
                try:
                    self._write(header)
                    for frame in checkpoint.history():
                        self._write(encode(frame))
                    candidate.flush()
                    os.fsync(candidate.fileno())
                    if path.exists():
                        if path.is_symlink() or not path.is_file():
                            raise ValueError("Для восстановления требуется обычный файл доставки")
                        if not filecmp.cmp(path, replacement, shallow=False):
                            os.link(path, str(replacement)+".damaged")
                    replacement.replace(path)
                finally:
                    replacement.unlink(missing_ok=True)
            self.file = path.open("ab")
        elif path and checkpoint:
            if path.exists() or path.is_symlink():
                raise FileExistsError("Путь записи доставки уже занят: " + str(path))
            self.file = None
            self.pending_path = path
            self.header = header
        else:
            self.file = path.open("xb") if path else None
            self._write(header)

    def _write(self, line):
        if self.file:
            self.file.write(line)
            self.digest.update(line)

    def stage(self, request, reply):
        if self.checkpoint or self.file:
            self.staged.append((request, reply))

    def accept(self, stream=None):
        if self.checkpoint:
            self.checkpoint.commit(stream, self.staged)
        if self.pending_path:
            self.file = self.pending_path.open("xb")
            self.pending_path = None
            self._write(self.header)
        if self.file:
            for frame in self.staged:
                self._write(encode(frame))
            self.file.flush()
        self.staged.clear()

    def __enter__(self):
        return self

    def __exit__(self, kind, value, traceback):
        if self.file:
            with self.file:
                self.file.write(encode({"sha256": self.digest.hexdigest()}))


class Replay:
    """Проверяет запись целиком до передачи первого события и возвращает её порядок."""

    def __init__(self, path):
        lines = path.read_bytes().splitlines(keepends=True)
        if len(lines) < 3:
            raise ValueError("Неподдерживаемая схема записи сети")
        header = json.loads(lines[0])
        if header not in ({"schema": 1}, {"schema": 1, "source": SYNTHETIC_PAPER_SOURCE}):
            raise ValueError("Неподдерживаемая схема записи сети")
        digest = hashlib.sha256(b"".join(lines[:-1])).hexdigest()
        if json.loads(lines[-1]) != {"sha256": digest}:
            raise ValueError("SHA-256 записи сети не совпадает с её содержимым")
        self.digest = digest
        self.source = header.get("source", "paper-stream-v1")
        self.rows = iter(json.loads(line) for line in lines[1:-1])

    def respond(self, request):
        if request == ["ACCEPT"]:
            return ["ACCEPTED"]
        if request == ["META"]:
            return ["META", self.source, self.digest]
        recorded = next(self.rows, None)
        if recorded is None and request == ["NEXT"]:
            return ["EOF"]
        if recorded is None or request != recorded[0]:
            raise ValueError("Порядок запросов расходится с записью. Проверьте настройки прогона")
        return recorded[1]


def field(value):
    return MISSING if value is None else str(value)


def header_fields(header):
    return [str(header.number), header.hash, header.parent, str(header.timestamp)]


OBSERVATION_FIELDS = (
    "loan_token", "collateral_token", "oracle_type", "oracle_price", "collateral", "borrow_shares",
    "total_borrow_assets", "total_borrow_shares", "last_update", "borrow_rate_wad", "lltv_wad",
    "expiry", "twap_seconds", "pendle_market", "feed_updated_at", "market_id", "log_implied_rate_wad",
    "gas_usdc", "protocol_fee_usdc", "slippage_usdc", "rebalance_cost_usdc",
    "redemption_num", "redemption_den", "stress_rate", "switch_seconds", "base_price", "discount_wad",
)


TWAP_FIELDS = ("oracle", "twap_cumulative_before", "twap_cumulative_now", "twap_sy_index",
               "twap_py_index", "twap_index_cached", "twap_scale")
HYBRID_FIELDS = ("hybrid_twap", "hybrid_linear", "hybrid_twap_at", "hybrid_linear_at",
                 "hybrid_discount", "hybrid_active")


def wire_event(event):
    log = event.log or {}
    snapshot = event.observation or {}
    implied_rate = None
    topics = log.get("topics", [])
    if len(topics) == 2 and topics[0].lower() == UPDATE_IMPLIED_RATE:
        implied_rate = int(hex_input(log["data"], 32), 16)
    issue = event.issue
    if issue == "none" and event.kind == "end_block" and snapshot.get("stale_oracle_feed"):
        issue = "stale_oracle_feed"
    return ["EVENT", event.kind, *header_fields(event.header), issue, field(event.ancestor or None),
            field(event.index), field(event.parent_timestamp), field(log.get("address")),
            ",".join(log.get("topics", [])) or MISSING, field(log.get("data")),
            *(field(snapshot.get(key)) for key in OBSERVATION_FIELDS),
            field(implied_rate),
            *(field(snapshot.get(key)) for key in TWAP_FIELDS),
            *([field(snapshot.get("reserve_price")), field(snapshot.get("switch_at"))]
              if (snapshot.get("switch_at") is not None or snapshot.get("oracle_type") in ("ojo_pt_feed", "meta_pendle_twap")
                  or snapshot.get("linear_numerator") is not None) else []),
            *([field(snapshot["linear_numerator"]), field(snapshot["linear_denominator"])]
              if snapshot.get("linear_numerator") is not None else []),
            *([field(snapshot["meta_backup_numerator"]), field(snapshot["meta_backup_denominator"]),
               "primary" if snapshot["meta_active"] == snapshot["meta_primary"] else "backup"]
              if snapshot.get("oracle_type") == "meta_pendle_twap" else []),
            *([field(snapshot.get(key)) for key in HYBRID_FIELDS]
              if snapshot.get("oracle_type") == "ojo_pt_feed" else []),
            *(["morpho-gas-22516665-v1", snapshot["available_borrow_assets"]]
              if event.kind == "start" and snapshot.get("morpho_gas_sample") else [])]


def records_from_stdin():
    for line in sys.stdin:
        words = line.removesuffix("\n").split("\t")
        if words == ["STOP"]:
            return
        yield words


def reply_to_stdout(words):
    if any("\t" in word or "\n" in word or "\r" in word for word in words):
        raise ValueError("Ответ источника содержит недопустимый разделитель")
    print("\t".join(words), flush=True)


def ethereum_stream(request, checkpoint=None):
    nodes = [ReadOnlyRpc(url) for url in request[4:]]
    return BlockStream(nodes, request[2], request[3] if request[1] == "live" else ZERO,
                       checkpoint=checkpoint, paper_economics=request[1] == "paper-trading")


def serve_live(options, *, open_stream=ethereum_stream, source=None):
    stream = None
    with ExitStack() as stack:
        path = getattr(options, "checkpoint", None)
        checkpoint = NetworkCheckpoint(path, getattr(options, "lease_fd", None)) if path else None
        if checkpoint:
            stack.callback(checkpoint.finish_session)
        for request in records_from_stdin():
            if request == ["META"]:
                reply_to_stdout(["META", field(source), MISSING] + (["checkpoint"] if checkpoint else []))
                continue
            if request[0] == "INIT" and len(request) >= 5 and stream is None:
                if checkpoint:
                    checkpoint.identity(request, source, options.record)
                restoring = checkpoint and checkpoint.replaying
                stream = open_stream(request, checkpoint) if restoring else open_stream(request)
                recording = stack.enter_context(Recorder(options.record, source, checkpoint))
                # Секреты доступа к узлу никогда не входят в запись.
                request = ["INIT"]
                if restoring:
                    reply_to_stdout(checkpoint.recorded(request))
                    continue
                response = wire_event(stream.initial)
            elif stream is None:
                raise ValueError("Источник Ethereum не инициализирован")
            elif request == ["ACCEPT"]:
                if checkpoint and checkpoint.replaying:
                    checkpoint.accepted_replay()
                else:
                    recording.accept(stream)
                reply_to_stdout(["ACCEPTED"])
                continue
            elif checkpoint and checkpoint.replaying:
                reply_to_stdout(checkpoint.recorded(request))
                continue
            elif request == ["NEXT"]:
                response = wire_event(stream.next())
            elif len(request) == 4 and request[0] == "QUOTE":
                response = ["QUOTE", *stream.quote_leg(*request[1:])]
            elif len(request) == 4 and request[0] == "PRIOR":
                response = ["PRIOR", *stream.previous_quote(*request[1:])]
            elif len(request) == 3 and request[0] == "HISTORY":
                try:
                    rows = stream.implied_rates(request[1], int(request[2]))
                    response = ["HISTORY", *(f"{stamp}:{rate}:{hash_}" for stamp, rate, hash_ in rows)]
                except RPC_ERRORS as error:
                    print(f"Предупреждение: загрузка истории остановлена: {error}", file=sys.stderr, flush=True)
                    response = ["HISTORY", MISSING]
            else:
                raise ValueError("Неизвестный запрос к источнику")
            recording.stage(request, response)
            reply_to_stdout(response)


def serve_replay(path):
    replay = Replay(path)
    for request in records_from_stdin():
        reply_to_stdout(replay.respond(request))


def terminate(_signal_number, _frame):
    raise KeyboardInterrupt


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    mode = parser.add_mutually_exclusive_group()
    mode.add_argument("--record", type=Path)
    mode.add_argument("--replay", type=Path)
    parser.add_argument("--checkpoint", type=Path)
    parser.add_argument("--lease-fd", type=int)
    options = parser.parse_args()
    signal.signal(signal.SIGTERM, terminate)
    try:
        if options.replay:
            serve_replay(options.replay)
        else:
            serve_live(options)
    except (KeyboardInterrupt, BrokenPipeError):
        return 0
    except (UnsupportedOracle, OSError, ValueError, TypeError, KeyError) as error:
        print(f"Ошибка источника рынка: {error}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
