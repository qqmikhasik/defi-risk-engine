#!/usr/bin/env python3
"""FR-MODE-02/04. Локальный синтетический транспорт для штатного paper-trading CLI."""

import argparse
from pathlib import Path
import signal
import sys
from urllib.parse import urlsplit

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "tools"))
from market_stream import BlockStream, ReadOnlyRpc, SYNTHETIC_PAPER_SOURCE, serve_live, terminate
from protocol_snapshot import ZERO

MARKET = "0x" + "fe" * 32
CONTRACT = "0x" + "ef" * 20
PENDLE = "0x" + "da" * 20
SNAPSHOT = "0xfeed0000"
QUOTE_SELECTORS = {
    "usdc_to_base": "0xfeed0001",
    "base_to_pt": "0xfeed0002",
    "pt_to_base": "0xfeed0003",
    "base_to_usdc": "0xfeed0004",
    "redeem_pt": "0xfeed0005",
}
ENDPOINT = "/synthetic-paper-fixture"
LIVE_ACCOUNT = "0x" + "15" * 20


def call(node, block_hash, payload):
    return node.read("eth_call", [
        {"to": CONTRACT, "data": payload},
        {"blockHash": block_hash, "requireCanonical": True},
    ])


def read_snapshot(node, market, account, number):
    if market != MARKET or account not in (ZERO, LIVE_ACCOUNT):
        raise ValueError("Синтетический источник использует только контрольный рынок и счёт")
    header = node.read("eth_getBlockByNumber", [hex(number), False])
    result = call(node, header["hash"], SNAPSHOT)
    if result["oracle_type"] != "synthetic-linear":
        raise ValueError("Тестовый источник ожидает синтетический линейный оракул")
    return result


class FixtureStream(BlockStream):
    def quote_leg(self, block_hash, leg, amount):
        if block_hash not in self.observations or leg not in QUOTE_SELECTORS:
            raise ValueError("Неожиданная котировка на тестовом блоке")
        payload = QUOTE_SELECTORS[leg] + f"{int(amount):064x}"
        return call(self.nodes[self.source], block_hash, payload)


def open_fixture(request, checkpoint=None):
    if len(request) != 5 or request[1:4] not in (
            ["paper-trading", MARKET, "-"], ["live", MARKET, LIVE_ACCOUNT]):
        raise ValueError("Тестовый транспорт принимает только свой рынок и контрольный режим")
    url = urlsplit(request[4])
    if (url.scheme != "http" or url.hostname != "127.0.0.1" or url.port is None
            or url.username or url.password or url.path != ENDPOINT or url.query or url.fragment):
        raise ValueError("Тестовый транспорт работает только с локальной HTTP фикстурой")
    account = ZERO if request[1] == "paper-trading" else LIVE_ACCOUNT
    return FixtureStream([ReadOnlyRpc(request[4])], MARKET, account, read_snapshot=read_snapshot, checkpoint=checkpoint)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--record", type=Path)
    parser.add_argument("--checkpoint", type=Path)
    parser.add_argument("--lease-fd", type=int)
    options = parser.parse_args()
    signal.signal(signal.SIGTERM, terminate)
    try:
        serve_live(options, open_stream=open_fixture, source=SYNTHETIC_PAPER_SOURCE if options.record else None)
    except (KeyboardInterrupt, BrokenPipeError):
        return 0
    return 0


if __name__ == "__main__":
    sys.exit(main())
