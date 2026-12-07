"""FR-MODE-01, FR-POS-01, FR-DATA-06. Исторические блоки и виртуальное исполнение."""
import hashlib
import json
from pathlib import Path
import sqlite3
import sys

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "bench"))
from risk_model_prepare_full import (
    MARKET, ORACLE, PERFORMANCE_SCHEMA, SCHEMA, WAD, WINDOW_DAYS,
    insert_block, json_rows, rates,
)

# Имена файлов сохраняют совместимость с конфигурациями, выпущенными для первого примера.
FILE_STEM = "historical-morpho-v1"
VERSION = "historical-morpho-v2"
BLOCKS = range(22720446, 22720456)
BORROW_SCHEMA = """
CREATE TABLE morpho_borrow_state(
    hash TEXT PRIMARY KEY REFERENCES blocks,
    total_borrow_assets TEXT NOT NULL, total_borrow_shares TEXT NOT NULL,
    borrow_rate_wad TEXT NOT NULL, last_update INTEGER NOT NULL);
"""


def dataset_identity(database, base_version):
    # Дайджест считается после закрытия SQLite. В манифесте он входит в полное имя версии.
    digest = hashlib.sha256(database.read_bytes()).hexdigest()
    return f"{base_version}-{digest}", digest


def build(destination):
    snapshots = json_rows("snapshots.jsonl")
    if [row["block_number"] for row in snapshots] != list(BLOCKS):
        raise ValueError("ожидаются десять последовательных блоков Morpho")
    if any(right["parent_hash"] != left["block_hash"] for left, right in zip(snapshots, snapshots[1:])):
        raise ValueError("хеши родителей не согласуются")
    oracles = {row["block_hash"]: row for row in json_rows("oracle-v1.jsonl")}
    routes = {row["pt_to_base"]["block_hash"]: row for row in json_rows("quotes-v1.jsonl")}
    first, last = snapshots[0], snapshots[-1]
    cutoff = first["timestamp"] - 86400 * WINDOW_DAYS
    historical = [row for row in rates() if row[0] <= last["block_number"]]
    anchor = next((index for index in range(len(historical) - 1, -1, -1)
                   if historical[index][3] <= cutoff), None)
    if anchor is None:
        raise ValueError("нет исходной ставки для прогрева TWAP")
    warmup = historical[anchor:]

    destination.mkdir(parents=True, exist_ok=True)
    db_path = destination / (FILE_STEM + ".sqlite")
    if db_path.exists():
        raise ValueError(f"каталог уже содержит {db_path.name}")
    db = sqlite3.connect(db_path)
    with db:
        db.executescript(SCHEMA + PERFORMANCE_SCHEMA + BORROW_SCHEMA)
        metadata = dict(schema="2", version=VERSION, market=MARKET, network="ethereum",
                        provenance="historical_simulated_execution", order="historical",
                        start_block=str(first["block_number"]), maturity=str(first["expiry"]),
                        collateral_decimals="18", loan_decimals="6", calibration_days=str(WINDOW_DAYS),
                        oracle_kind="pendle_pt_to_asset_twap", oracle_address=ORACLE)
        db.executemany("INSERT INTO metadata VALUES (?,?)", metadata.items())
        db.executemany("INSERT INTO rate_trades VALUES (?,?,?,?,?)", warmup)
        for sequence, snapshot in enumerate(snapshots, 1):
            hash_ = snapshot["block_hash"]
            oracle = oracles[hash_]
            insert_block(db, sequence, oracle, snapshot, routes[hash_])
            db.execute("INSERT INTO morpho_borrow_state VALUES (?,?,?,?,?)",
                       (hash_, snapshot["total_borrow_assets"], snapshot["total_borrow_shares"],
                        snapshot["borrow_rate_wad"], snapshot["last_update"]))
            if sequence == 1:
                # Синтетическое открытие виртуальной позиции с haircut 0,1% на обмен.
                # USDC имеет 6 знаков, PT и sUSDe имеют 18. Наблюдение price() масштабировано Morpho.
                sy = int(oracle["sy_index"])
                pt_price = int(oracle["price"]) // 10**6
                opening = (("usdc_to_base", 999 * 10**30, 1000 * sy),
                           ("base_to_pt", 999 * sy, 1000 * pt_price))
                db.executemany("INSERT INTO synthetic_quotes VALUES (?,?,?,?)",
                               [(hash_, leg, str(num), str(den)) for leg, num, den in opening])
        db.execute("DROP TABLE perf_positions")  # Позиция CLI открывается из капитала конфигурации.
    db.close()
    version, sha = dataset_identity(db_path, VERSION)
    (destination / (FILE_STEM + ".manifest")).write_text(
        f"schema=2\nversion={version}\nfile={db_path.name}\nsha256={sha}\n", encoding="ascii")
    print(json.dumps(dict(blocks=len(snapshots), warmup_trades=len(warmup), sha256=sha,
                          execution="synthetic_opening_costs_and_missing_volume_quotes")))


if __name__ == "__main__":
    if len(sys.argv) != 2:
        sys.exit("Укажите выходной каталог исторического сценария")
    build(Path(sys.argv[1]))
