"""FR-DATA-06, FR-MODE-01. Фиксированный SQLite из архивных ответов Ethereum для Aave."""
import argparse
import gzip
import hashlib
import json
import os
from pathlib import Path
import sqlite3
import tempfile

from protocol_snapshot import hex_input


def compact(value):
    return json.dumps(value, separators=(",", ":"), sort_keys=True)


class ArchivedRpc:
    """Возвращает только сохранённый ответ на точный запрос. Сетевого транспорта здесь нет."""

    def __init__(self):
        self.responses = {}

    def extend(self, responses):
        for key, value in responses.items():
            if key in self.responses and self.responses[key] != value:
                raise ValueError(f"Два разных ответа на запрос {key}")
            self.responses[key] = value

    def read(self, method, params):
        key = compact([method, params])
        if key not in self.responses:
            raise KeyError(f"В фиксированном наборе отсутствует запрос {key}")
        return self.responses[key]

    def batch(self, requests):
        return [self.read(method, params) for method, params in requests]


def build(destination, pt, first, archives):
    pt = hex_input(pt, 20)
    if not archives or first < 1:
        raise ValueError("Нужны первый блок и хотя бы один архив")
    digest = hashlib.sha256()
    previous = None
    rpc = ArchivedRpc()
    with tempfile.TemporaryDirectory(dir=destination.parent) as temp:
        output = Path(temp) / "dataset.sqlite"
        db = sqlite3.connect(output)
        try:
            with db:
                db.execute("CREATE TABLE aave_blocks(number INTEGER PRIMARY KEY,snapshot TEXT NOT NULL)")
                db.execute("CREATE TABLE aave_meta(name TEXT PRIMARY KEY,value TEXT NOT NULL)")
                for number, archive in enumerate(archives, first):
                    with gzip.open(archive, "rt", encoding="utf-8") as stream:
                        responses = json.load(stream)
                    rpc.extend(responses)
                    header = rpc.read("eth_getBlockByNumber", [hex(number), False])
                    if int(header["number"], 16) != number or (previous and header["parentHash"] != previous):
                        raise ValueError(f"Архив не продолжает каноническую цепочку на блоке {number}")
                    previous = hex_input(header["hash"], 32)
                    record = compact(dict(number=number, hash=previous, responses=responses))
                    digest.update((record + "\n").encode())
                    db.execute("INSERT INTO aave_blocks VALUES (?,?)", (number, record))
                if int(rpc.read("eth_chainId", []), 16) != 1:
                    raise ValueError("Нужен архив Ethereum mainnet")
                meta = dict(chain_id="1", market=pt, version=f"aave-rpc-{first}-v1",
                            provenance="fixed_aave_rpc", sha256=digest.hexdigest())
                db.executemany("INSERT INTO aave_meta VALUES (?,?)", meta.items())
        finally:
            db.close()
        # Создаём результат только после проверки всех входов, без перезаписи существующего набора.
        os.link(output, destination)
    return digest.hexdigest()


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("destination", type=Path)
    parser.add_argument("pt")
    parser.add_argument("first_block", type=int)
    parser.add_argument("archives", type=Path, nargs="+")
    args = parser.parse_args()
    print(build(args.destination, args.pt, args.first_block, args.archives))
