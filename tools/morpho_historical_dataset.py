"""FR-MODE-01, FR-POS-05 и FR-RISK-04. Исторический backtest PT-sUSDe на двух рынках Morpho."""
import argparse
from contextlib import closing
import filecmp
from fractions import Fraction
import gzip
import hashlib
import json
import math
import os
from pathlib import Path
import sqlite3
import tempfile

from archive_opening import MARKET_ID, UNIT, WAD
from historical_dataset import BORROW_SCHEMA, PERFORMANCE_SCHEMA, SCHEMA, WINDOW_DAYS, dataset_identity, rates
from historical_rpc import ArchivedRpc, compact
from market_stream import BlockStream, Header, READ_METHODS, UPDATE_IMPLIED_RATE
from morpho_twap_execution import GAS_HEIGHT
from protocol_quotes import EARLY_MARKET, quote_with_oracle, susde_usdc_price
from protocol_snapshot import Rpc, ZERO

DATA = Path(__file__).resolve().parents[1] / "data/protocol_morpho"
EARLY = 24_200_000
MARKETS = {
    GAS_HEIGHT: (MARKET_ID, 10000 * UNIT, .6),
    EARLY: ("0xd174bb7b8dd6ef16b116753b56679932ee13382b94f81bf66a2b37962cb41f56", 100 * UNIT, .001),
}
SWAP = "0x829000a5bc6a12d46e30cdcecd7c56b1efd88f6d7d059da6734a04f3764557c4"
# Июльский CSV со сделками проверяет rates() до разбора. Здесь закреплены байты остальных источников.
SOURCE_SHA256 = {
    "paper-rpc-22516665.json.gz": "12d16eb2076a8345451525de112055f94680fed3704fa9feaa0e24aca911bd09",
    "paper-rpc-24200000.json.gz": "271d7528d0499e88054d00810b48d9573ec5340ba6be6b010caa566cbad384d7",
    "backtest-rpc-22516665.json.gz": "0006c868ca7148dfa17e86d3cccd2ade0d12c44b9a7f3ad8273d3abdff257e7b",
    "backtest-rpc-24200000.json.gz": "4cd2d9a0708390e1e54fe59f2f17f08d6d51ca7534e488267507d4ddbe3f95f3",
    "rates-24200000.json.gz": "3d25665fc04a4a03dcdf59dd49b9f468daebe6758803f81f5f23df3dc134714a",
}


def fixed_bytes(path):
    raw = path.read_bytes()
    if hashlib.sha256(raw).hexdigest() != SOURCE_SHA256[path.name]:
        raise ValueError(f"Не совпадает SHA-256 исходного архива {path.name}")
    return raw


class HistoricalRpc(ArchivedRpc):
    """Без --capture обслуживает только точные запросы из двух проверенных архивов."""

    def __init__(self, height, urls):
        super().__init__()
        self.height = height
        self.extend(json.loads(gzip.decompress(fixed_bytes(DATA / f"paper-rpc-{height}.json.gz"))))
        self.supplement = DATA / f"backtest-rpc-{height}.json.gz"
        self.original = fixed_bytes(self.supplement)
        self.additional = json.loads(gzip.decompress(self.original))
        self.extend(self.additional)
        self.added = 0
        self.nodes = [Rpc(url) for url in urls]

    def read(self, method, params):
        if method not in READ_METHODS:
            raise ValueError(f"Недоступный метод источника {method}")
        if method == "eth_getBlockByNumber" and params == ["latest", False]:
            params = [hex(self.height), False]
        key = compact([method, params])
        if key in self.responses:
            return self.responses[key]
        if not self.nodes:
            raise RuntimeError(f"В архиве отсутствует {key}")
        for node in self.nodes:
            try:
                value = node.read(method, params)
                break
            except (OSError, ValueError):
                if node is self.nodes[-1]:
                    raise
        if method.startswith("eth_getBlockBy"):
            header = {k: value[k] for k in ("number", "hash", "timestamp", "parentHash")}
            if params[1]:
                header["transactions"] = [{k: tx[k] for k in ("gasPrice", "hash")} for tx in value["transactions"]]
            value = header
        self.responses[key] = self.additional[key] = value
        self.added += 1
        return value

    def capture_bytes(self):
        if not self.added:
            return self.original
        return gzip.compress(compact(self.additional).encode(), compresslevel=9, mtime=0)


def early_rates(path):
    source = json.loads(gzip.decompress(fixed_bytes(path)))
    if source["market"] != EARLY_MARKET or source["first"] != EARLY or source["last"] != EARLY + 2:
        raise ValueError("Окно сделок относится к другому рынку или периоду")
    anchor = source["anchor"]
    yield (int(anchor["number"], 16), anchor["hash"], -1, int(anchor["timestamp"], 16),
           str(int(source["anchor_state"][-64:], 16)))
    previous = None
    for row in source["logs"]:
        topic = row["topics"][0]
        if topic == UPDATE_IMPLIED_RATE:
            previous = row
        elif topic == SWAP:
            if (not previous or previous["transactionHash"] != row["transactionHash"] or
                    previous["blockHash"] != row["blockHash"] or
                    int(previous["logIndex"], 16) >= int(row["logIndex"], 16)):
                raise ValueError("Сделка Pendle не сопоставлена с её ставкой")
            yield (int(row["blockNumber"], 16), row["blockHash"], int(row["logIndex"], 16),
                   int(previous["topics"][1], 16), str(int(previous["data"], 16)))
            previous = None
        else:
            raise ValueError("Неизвестный вид события в истории ставок")


def prepare_market(db, height, first):
    version = f"morpho-history-{height}-v2"
    metadata = dict(schema="2", version=version, market=first["market_id"], network="ethereum",
                    provenance="historical_morpho_twap", order="historical", start_block=str(height),
                    opening_gas_sample="morpho-gas-22516665-v1",
                    maturity=str(first["expiry"]), collateral_decimals="18", loan_decimals="6",
                    calibration_days=str(WINDOW_DAYS), oracle_kind=first["oracle_type"], oracle_address=first["oracle"])
    db.executescript(SCHEMA + PERFORMANCE_SCHEMA + BORROW_SCHEMA + """
        DROP TABLE perf_positions;
        ALTER TABLE quotes ADD COLUMN pool_fee_usdc TEXT;
        ALTER TABLE quotes ADD COLUMN slippage_usdc TEXT;
        CREATE TABLE morpho_liquidity(hash TEXT PRIMARY KEY,available_usdc TEXT NOT NULL);
        CREATE TABLE morpho_meta_twap(hash TEXT PRIMARY KEY,backup_numerator TEXT NOT NULL,
            backup_denominator TEXT NOT NULL,backup_price TEXT NOT NULL,active TEXT NOT NULL,switch_at INTEGER);
        """)
    db.executemany("INSERT INTO metadata VALUES (?,?)", metadata.items())
    rows = rates() if height == GAS_HEIGHT else early_rates(DATA / "rates-24200000.json.gz")
    trades = [r for r in rows if r[0] <= height + 2]
    cutoff = first["timestamp"] - WINDOW_DAYS * 86400
    begin = max((i for i, row in enumerate(trades) if row[3] <= cutoff), default=None)
    if begin is None:
        raise ValueError("Нет исходной ставки на начало окна калибровки")
    db.executemany("INSERT INTO rate_trades VALUES (?,?,?,?,?)", trades[begin:])
    return version


def store_snapshot(db, header, snap):
    block = header.hash
    oracle, gas = snap["oracle_price"], snap["gas_usdc"]
    rate = int(snap["borrow_rate_wad"]) / WAD
    db.execute("INSERT INTO blocks VALUES(?,?,?,?)", (block, header.number, header.parent, header.timestamp))
    db.execute("INSERT INTO observations VALUES(?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?)",
               (block, str(oracle), str(oracle), "0", snap["lltv_wad"], rate, 0., 0,
                math.expm1(int(snap["log_implied_rate_wad"])/WAD), rate*365*86400, str(gas), str(gas),
                "0", "0", snap["redemption_num"], snap["redemption_den"]))
    db.execute("INSERT INTO pendle_twap VALUES (?,?,?,?,?,?,?,?)", (block, *(snap[k] for k in (
        "twap_cumulative_before", "twap_cumulative_now", "twap_seconds", "twap_sy_index",
        "twap_py_index", "twap_index_cached", "twap_scale"))))
    db.execute("INSERT INTO morpho_borrow_state VALUES (?,?,?,?,?)", (block, *(snap[k] for k in (
        "total_borrow_assets", "total_borrow_shares", "borrow_rate_wad", "last_update"))))
    db.execute("INSERT INTO morpho_liquidity VALUES (?,?)", (block, snap["available_borrow_assets"]))
    if snap["oracle_type"] == "meta_pendle_twap":
        branch = "primary" if snap["meta_active"] == snap["meta_primary"] else "backup"
        db.execute("INSERT INTO morpho_meta_twap VALUES (?,?,?,?,?,?)", (
            block, snap["meta_backup_numerator"], snap["meta_backup_denominator"],
            snap["reserve_price"], branch, snap.get("switch_at")))


def store_delivery(db, block, sequence, log_indices, stale):
    for index in sorted(log_indices):
        sequence += 1
        db.execute("INSERT INTO logs VALUES (?,?,?,?,?)", (block, index, "0", "0", "0"))
        db.execute("INSERT INTO delivery(sequence,hash,kind,log_index) VALUES (?,?,?,?)",
                   (sequence, block, "log", index))
    sequence += 1
    db.execute("INSERT INTO delivery(sequence,hash,kind,issue) VALUES (?,?,?,?)",
               (sequence, block, "end_block", "stale_oracle_feed" if stale else "none"))
    return sequence


def opening_collateral(quote, invested, target, oracle, available):
    debt = int(invested * target / (1 - target))
    for _ in range(32):
        collateral = quote("base_to_pt", quote("usdc_to_base", invested + debt))
        value = collateral * oracle // 10**36
        if value == 0:
            raise ValueError("Нулевая стоимость залога при подготовке открытия")
        if abs(debt/value - target) <= .001:
            return collateral if debt <= available else None
        debt = int(value * target)
    raise ValueError("Сохранённые котировки не достигают целевого LTV")


def store_quotes(db, rpc, snap, positions, opening):
    block = snap["block_hash"]
    oracle = int(snap["oracle_price"])
    base_price = susde_usdc_price(rpc, block)

    def quote(leg, amount):
        result = quote_with_oracle(rpc, block, snap["pendle_market"], leg, str(amount),
                                   pt_usdc=Fraction(oracle, 10**36), base_usdc=base_price, include_costs=True)
        output = int(result["amount_out"])
        db.execute("INSERT OR REPLACE INTO quotes VALUES (?,?,?,?,?,?,?,?)", (
            block, leg, str(amount), str(output), result.get("oracle_amount_out"), 0,
            result["pool_fee_usdc"], result["slippage_usdc"]))
        return output

    if opening is not None:
        capital, target = opening
        invested = capital - int(snap["gas_usdc"])
        for opening_target in (target, .8):
            collateral = opening_collateral(quote, invested, opening_target, oracle, int(snap["available_borrow_assets"]))
            if collateral is not None:
                positions.add(collateral)
    for collateral in sorted(positions):
        quote("base_to_usdc", quote("pt_to_base", collateral))
        redeemed = collateral * int(snap["redemption_num"]) // int(snap["redemption_den"])
        quote("base_to_usdc", redeemed)


def fill(db, height, rpc):
    market, capital, target = MARKETS[height]
    stream = BlockStream([rpc], market, ZERO, paper_economics=True)
    first = stream.initial.observation
    version = prepare_market(db, height, first)
    sequence, positions, previous = 0, set(), None
    for number in range(height, height + 3):
        header = Header.from_response(rpc.read("eth_getBlockByNumber", [hex(number), False]))
        if header.number != number or (previous and previous != header.parent):
            raise ValueError("Архив не образует последовательную цепочку")
        previous = header.hash
        start = number == height
        snap = first if start else stream._observe(rpc, header)
        if (snap["oracle_type"] != first["oracle_type"] or snap["expiry"] != first["expiry"] or
                snap["market_id"] != market or not snap.get("morpho_gas_sample") or snap["block_hash"] != header.hash):
            raise ValueError(f"Неполный снимок Morpho на блоке {number}")
        store_snapshot(db, header, snap)
        # Позиция открывается по состоянию конца начального блока, после его логов.
        logs = () if start else stream._logs(rpc, header, snap)
        sequence = store_delivery(db, header.hash, sequence, logs, snap.get("stale_oracle_feed"))
        store_quotes(db, rpc, snap, positions, (capital, target) if start else None)
    return version


def publish_file(staged, output):
    # Жёсткая ссылка открывает готовый файл читателю целиком и не затирает результат другого процесса.
    try:
        os.link(staged, output)
    except FileExistsError:
        if not filecmp.cmp(staged, output, shallow=False):
            raise ValueError(f"Выходной файл {output} уже содержит другой набор") from None


def build(directory, height, urls=()):
    rpc = HistoricalRpc(height, urls)
    directory.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=directory) as temp:
        stage = Path(temp)
        database = stage / "market.sqlite"
        with closing(sqlite3.connect(database)) as db, db:
            base_version = fill(db, height, rpc)
        version, digest = dataset_identity(database, base_version)
        destination = directory / (version + ".sqlite")
        manifest = directory / (version + ".manifest")
        staged_manifest = stage / manifest.name
        staged_manifest.write_bytes(
            f"schema=2\nversion={version}\nfile={destination.name}\nsha256={digest}\n".encode("ascii"))

        files = [(database, destination)]
        if urls:
            candidate = stage / rpc.supplement.name
            raw = rpc.capture_bytes()
            candidate.write_bytes(raw)
            files.append((candidate, directory / candidate.name))
        # Манифест публикуется последним. После прерывания повтор принимает побайтно совпадающий файл.
        files.append((staged_manifest, manifest))
        for staged, output in files:
            if output.exists() and not filecmp.cmp(staged, output, shallow=False):
                raise ValueError(f"Выходной файл {output} уже содержит другой набор")
        for staged, output in files:
            publish_file(staged, output)
        if urls:
            print(f"{rpc.supplement.name} sha256={hashlib.sha256(raw).hexdigest()}, новых ответов {rpc.added}")
        return manifest


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("directory", type=Path)
    parser.add_argument("height", type=int, choices=MARKETS)
    parser.add_argument("--capture", action="append", default=[], metavar="ARCHIVE_RPC",
                        help="дополнить архив по сети и сохранить проверяемую копию в каталоге результата")
    args = parser.parse_args()
    print(build(args.directory, args.height, args.capture))
