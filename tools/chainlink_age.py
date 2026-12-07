"""FR-DATA-07/К2. Возраст раунда Chainlink OCR2 по конфигурации агрегатора на блоке."""
from functools import lru_cache

from protocol_oracle_history import words
from protocol_snapshot import address

CONFIG_SET = "0x1591690b8638f5fb2dbec82ac741805ac5da8b45dc5263f4875b0496fdce4e05"


def _protobuf_field(data, number, expected_wire):
    """Читает одно поле из protobuf libocr (varint или length-delimited)."""
    offset = 0

    def varint():
        nonlocal offset
        value = 0
        for shift in range(0, 70, 7):
            if offset == len(data):
                break
            byte = data[offset]
            offset += 1
            value |= (byte & 127) << shift
            if byte < 128:
                return value
        raise ValueError("Некорректный varint в конфигурации Chainlink")

    found = None
    while offset < len(data):
        tag, wire = divmod(varint(), 8)
        if wire == 0:
            value = varint()
        elif wire == 2:
            size = varint()
            if size > len(data) - offset:
                raise ValueError("Неполная конфигурация Chainlink")
            value = data[offset:offset + size]
            offset += size
        else:
            raise ValueError("Неизвестный формат конфигурации Chainlink")
        if tag == number:
            if wire != expected_wire or found is not None:
                raise ValueError("Неоднозначное поле конфигурации Chainlink")
            found = value
    if found is None:
        raise ValueError("Отсутствует поле конфигурации Chainlink")
    return found


@lru_cache(maxsize=64)
def _heartbeat_ns(rpc, aggregator, height, digest):
    # ConfigSet содержит девять неиндексированных полей. Конфигурацию выбираем
    # по digest из latestConfigDetails() на каноническом хеше наблюдения.
    logs = rpc.read("eth_getLogs", [dict(address=aggregator, fromBlock=hex(height),
                                        toBlock=hex(height), topics=[CONFIG_SET])])
    configs = []
    for log in logs:
        if (log["address"].lower() != aggregator or int(log["blockNumber"], 16) != height
                or log.get("removed") or log["topics"] != [CONFIG_SET]):
            raise ValueError("Событие ConfigSet относится к другому источнику")
        data = bytes.fromhex(log["data"][2:])
        if len(data) >= 288 and int.from_bytes(data[32:64], "big") == digest:
            configs.append(data)
    if len(configs) != 1:
        raise ValueError("Не удалось однозначно определить ConfigSet фида Chainlink")
    data = configs[0]
    offset = int.from_bytes(data[256:288], "big")
    if offset < 288 or offset % 32 or offset + 32 > len(data):
        raise ValueError("Некорректное смещение offchainConfig")
    size = int.from_bytes(data[offset:offset + 32], "big")
    if size > len(data) - offset - 32:
        raise ValueError("Оборвано поле offchainConfig")
    # OCR2 OffchainConfig.reporting_plugin_config = 10, Median.DeltaC = 5 (нс).
    plugin = _protobuf_field(data[offset + 32:offset + 32 + size], 10, 2)
    period = _protobuf_field(plugin, 5, 0)
    if period <= 0:
        raise ValueError("Нулевой период обновления фида Chainlink")
    return period


def stale_round(rpc, block_hash, timestamp, feed, updated=None, aggregator=None):
    pin = dict(blockHash=block_hash, requireCanonical=True)

    def call(target, selector, count):
        return words(rpc.read("eth_call", [dict(to=target, data=selector), pin]), count)

    if updated is None:
        updated = call(feed, "0xfeaf968c", 5)[3]
    if not 0 < updated <= timestamp:
        raise ValueError("Некорректное время раунда Chainlink")
    if aggregator is None:
        aggregator = address(call(feed, "0x245a7bfc", 1)[0])
    _, height, digest = call(aggregator, "0x81ff7048", 3)
    return (timestamp - updated) * 10**9 > _heartbeat_ns(rpc, aggregator, height, digest)
