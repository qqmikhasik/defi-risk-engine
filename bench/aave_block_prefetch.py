"""FR-DATA-01/06. Проверка межблочных eth_call по каноническим хешам исторического архива."""
import argparse
from collections import Counter, defaultdict
import gzip
import hashlib
import json
from pathlib import Path
import shutil
import sqlite3
import subprocess
import tempfile
import time
import urllib.request
import zlib


def unpack(size, data):
    raw = data if len(data) == size else zlib.decompress(data)
    assert len(raw) == size
    return None if raw == b"!revert" else json.loads(raw)


def inputs(dataset):
    headers, calls = {}, defaultdict(dict)
    keys = defaultdict(list)
    with sqlite3.connect(dataset.resolve().as_uri() + "?mode=ro", uri=True) as db:
        meta = dict(db.execute("SELECT key,value FROM metadata"))
        assert meta["complete"] == "1" and meta["chain"] == "1"
        for method, params, size, data in db.execute(
            "SELECT method,params,size,payload FROM responses WHERE method IN ('eth_call','eth_getBlockByNumber')"
        ):
            p = json.loads(params)
            if method == "eth_getBlockByNumber":
                b = unpack(size, data)
                headers[int(b["number"], 16)] = b
                continue
            if len(p) != 2 or not isinstance(p[1], dict) or p[1].get("requireCanonical") is not True:
                continue
            if set(p[0]) != {"to", "data"}:
                continue
            block = p[1]["blockHash"]
            target = (p[0]["to"], p[0]["data"])
            value = unpack(size, data)
            if value is None:
                continue
            assert calls[block].get(target, value) == value
            calls[block][target] = value
            keys[(block, target)].append(params)
    heights = range(int(meta["first"]), int(meta["last"]) + 1)
    chain = [headers[n] for n in heights]
    assert all(b["parentHash"] == a["hash"] for a, b in zip(chain, chain[1:]))
    return chain, calls, keys


def plan(chain, calls, width, batch_size):
    blocks = [b["hash"] for b in chain]
    # Разрешены только to + calldata, которые понадобились на ОБОИХ предыдущих обработанных блоках.
    groups, predicted = [], []
    for pos in range(2, len(blocks), width):
        shapes = sorted(set(calls[blocks[pos-2]]) & set(calls[blocks[pos-1]]))
        items = [(block, shape) for block in blocks[pos:pos+width] for shape in shapes]
        predicted += items
        groups.extend(items[i:i+batch_size] for i in range(0, len(items), batch_size))
    actual = {(b, c) for b in blocks[2:] for c in calls[b]}
    shared = set(predicted) & actual
    return groups, dict(width=width, warmup=2, blocks=len(chain)-2, predicted=len(predicted),
                        needed=len(actual), hit=len(shared), unused=len(set(predicted)-actual),
                        on_demand=len(actual-shared), envelopes=len(groups))


def remaining_http(trace, predictions):
    total = retained = 0
    with trace.open() as f:
        for line in f:
            group = json.loads(line)
            required = []
            for method, params in group:
                key = None
                if method == "eth_call" and isinstance(params[-1], dict):
                    key = (params[-1].get("blockHash"), (params[0].get("to"), params[0].get("data")))
                required.append(key not in predictions)
            total += 1
            retained += any(required)
    return total, retained


def fetch(group, endpoint):
    batch = []
    for i, (block, (to, data)) in enumerate(group):
        batch.append(dict(jsonrpc="2.0", id=i, method="eth_call", params=[
            dict(to=to, data=data), dict(blockHash=block, requireCanonical=True)]))
    request = urllib.request.Request(endpoint, data=json.dumps(batch).encode(),
                                     headers={"Content-Type": "application/json", "User-Agent": "defi-risk-engine"})
    with urllib.request.urlopen(request, timeout=30) as response:
        response = json.load(response)
    if not isinstance(response, list) or len(response) != len(group):
        raise ValueError("RPC не вернул все ответы пакета")
    by_id = {}
    for item in response:
        if item.get("jsonrpc") != "2.0" or item["id"] in by_id:
            raise ValueError("Идентификаторы ответов RPC не совпали с запросом")
        if "error" in item:
            raise ValueError(str(item["error"]))
        by_id[item["id"]] = item["result"]
    return {key: by_id[i] for i, key in enumerate(group)}


def replace_and_run(directory, archive, verified, keys, binary, config):
    directory.mkdir()
    target = directory / "market.sqlite"
    shutil.copyfile(archive, target)
    with sqlite3.connect(target) as db:
        for key, value in verified.items():
            raw = json.dumps(value, separators=(",", ":")).encode()
            compressed = zlib.compress(raw, 1)
            payload = compressed if len(raw) >= 512 and len(compressed) < len(raw) else raw
            for params in keys.get(key, []):
                updated = db.execute("UPDATE responses SET size=?,payload=? WHERE method='eth_call' AND params=?",
                                     (len(raw), payload, params))
                assert updated.rowcount == 1
    digest = hashlib.sha256(target.read_bytes()).hexdigest()
    manifest = f"schema=3\nversion=ethereum-history-v1-{digest}\nfile=market.sqlite\nsha256={digest}\n"
    (directory / "market.manifest").write_text(manifest)
    lines = [line for line in config.splitlines() if not line.startswith(("rpc=", "dataset=", "journal="))]
    (directory / "repeat.conf").write_text("\n".join(lines + ["dataset=market.manifest", "journal=repeat.gz", ""]))
    proc = subprocess.run([binary, "--config", "repeat.conf"], cwd=directory, check=True, capture_output=True)
    with gzip.open(directory / "repeat.gz", "rt") as f:
        header, *events = [json.loads(line) for line in f]
    assert header.pop("dataset_sha256") == digest
    del header["dataset_version"]
    return header, events, proc.stdout


def evaluate(args):
    manifest = dict(line.split("=", 1) for line in args.manifest.read_text().splitlines())
    dataset = args.manifest.parent / manifest["file"]
    if hashlib.sha256(dataset.read_bytes()).hexdigest() != manifest["sha256"]:
        raise ValueError("Исходный архив не совпадает с SHA-256 в манифесте")
    chain, calls, keys = inputs(dataset)
    if len(chain) < 10:
        raise ValueError("Нужно не менее 10 смежных блоков")
    print("first", int(chain[0]["number"], 16), "last", int(chain[-1]["number"], 16), "blocks", len(chain))
    for width in (8, 16):
        groups, stats = plan(chain, calls, width, args.batch_size)
        if args.trace:
            baseline, retained = remaining_http(args.trace, {entry for group in groups for entry in group})
            stats.update(baseline_posts=baseline, nonempty_after_prefetch=retained,
                         planned_total_posts=retained+len(groups))
        print(json.dumps(stats))
    changes = Counter()
    for prev, cur in zip(chain, chain[1:]):
        left, right = calls[prev["hash"]], calls[cur["hash"]]
        for (addr, data) in left.keys() & right.keys():
            if left[addr, data] != right[addr, data]:
                changes[(addr, data)] += 1
    print("changed_every_adjacent_pair", sorted({(addr, data[:10]) for (addr, data), n in changes.items() if n == len(chain)-1}))
    if not args.rpc:
        return
    if not args.config or not args.binary:
        raise ValueError("Для сверки сетевых ответов требуются --config и --binary")
    start = time.monotonic()
    verified, posts = {}, Counter()
    for group in groups:
        for endpoint in args.rpc:
            posts[endpoint] += 1
            try:
                reply = fetch(group, endpoint)
            except (OSError, ValueError) as error:
                print("rpc retry", endpoint, str(error), flush=True)
                continue
            break
        else:
            raise RuntimeError("Ни один публичный архивный узел не обслужил пакет")
        for (block, shape), value in reply.items():
            if shape in calls[block] and value != calls[block][shape]:
                raise ValueError(f"Расходятся данные eth_call {shape[0]} {shape[1][:10]} {block}")
        verified.update(reply)
    seconds = time.monotonic() - start
    with tempfile.TemporaryDirectory() as work:
        args.binary = args.binary.resolve()
        base = replace_and_run(Path(work) / "base", dataset, {}, keys, args.binary, args.config.read_text())
        probe = replace_and_run(Path(work) / "prefetched", dataset, verified, keys, args.binary, args.config.read_text())
    assert base == probe, "Экономические решения, события или отчёт разошлись"
    print("verified", len(verified), "RPC HTTP POST", dict(posts), "elapsed_seconds", round(seconds, 3))
    print("same_events", len(base[1]), "same_report", json.loads(base[2].splitlines()[-1]))


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("manifest", type=Path)
    parser.add_argument("--batch-size", type=int, default=32, choices=range(1, 101))
    parser.add_argument("--rpc", action="append", help="Бесплатный Ethereum JSON-RPC endpoint (можно повторять)")
    parser.add_argument("--binary", type=Path)
    parser.add_argument("--config", type=Path)
    parser.add_argument("--trace", type=Path, help="Сетевые пакеты из aave_history_transport")
    evaluate(parser.parse_args())
