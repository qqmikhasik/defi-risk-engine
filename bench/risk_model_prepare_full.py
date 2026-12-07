"""НФТ-01: фиксированный вход измерения полного пересчёта риска (Python 3, stdlib)."""
import csv
import hashlib
import io
import json
import math
import sqlite3
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tools"))
from control_dataset import SCHEMA, WAD, YEAR, PRICE_SCALE, UNIT

MARKET = "0xbc552f0b14dd6f8e60b760a534ac1d8613d3539153b4d9675d697e048f2edc7e"
ORACLE = "0x1376913337cec523b4ddead8a60edb1fa43ff1e3"
VERSION = "full-risk-v1"
LAST_CONFIRMED = 1_753_833_599
WINDOW_DAYS = 14
RATE_PATH = "bench/risk_model_pt_susde_31jul2025.csv"
DATA = "data/protocol_morpho/"
DIGESTS = {
    RATE_PATH: "6ee50677f4f411592ca91644638150130d3e54bd3aa03c554a21f4594853b59d",
    DATA + "oracle-v1.jsonl": "bbbdece3f36723e265551882a286072104b4f484c6fab24e7edf0122a409cde0",
    DATA + "snapshots.jsonl": "450b87c35bdf9b09e53b071f324e43e03946cd4703caa5bf9aea6031e419d83d",
    DATA + "quotes-v1.jsonl": "d6d5acbc19f15ea199b8fb7c69600e084bb552e685106be8ed213c2a83025b55",
}
PERFORMANCE_SCHEMA = """
CREATE TABLE rate_trades(number INTEGER NOT NULL, hash TEXT NOT NULL, log_index INTEGER NOT NULL,
                        timestamp INTEGER NOT NULL, rate_wad TEXT NOT NULL,
                        PRIMARY KEY(number,log_index));
CREATE INDEX rate_time ON rate_trades(timestamp);
CREATE INDEX rate_hash ON rate_trades(hash);
CREATE TABLE pendle_twap(hash TEXT PRIMARY KEY REFERENCES blocks, cumulative_before TEXT NOT NULL,
                         cumulative_now TEXT NOT NULL, duration INTEGER NOT NULL,
                         sy_index TEXT NOT NULL, py_index TEXT NOT NULL,
                         cached INTEGER NOT NULL, scale TEXT NOT NULL);
CREATE TABLE perf_positions(hash TEXT PRIMARY KEY REFERENCES blocks, collateral TEXT NOT NULL,
                            debt TEXT NOT NULL, positions TEXT NOT NULL, exit_quotes TEXT NOT NULL);
"""


def verified_text(path):
    data = (ROOT / path).read_bytes()
    if hashlib.sha256(data).hexdigest() != DIGESTS[path]:
        raise ValueError(f"изменён контрольный набор {path}")
    return data.decode("utf-8")


def json_rows(name):
    return [json.loads(line) for line in verified_text(DATA + name).splitlines()]


def rates():
    for row in csv.DictReader(io.StringIO(verified_text(RATE_PATH))):
        yield (int(row["block"]), row["block_hash"], int(row["swap_log_index"]),
               int(row["timestamp"]), row["last_ln_implied_rate_wad"])


def archived_debt(row):
    assets, shares, rate, last_update, now, position_shares = (
        int(row[field]) for field in ("total_borrow_assets", "total_borrow_shares",
                                     "borrow_rate_wad", "last_update", "timestamp", "borrow_shares")
    )
    elapsed_rate = rate * (now - last_update)
    square_term = elapsed_rate * elapsed_rate // (2 * WAD)
    growth = elapsed_rate + square_term + square_term * elapsed_rate // (3 * WAD)
    accrued_assets = assets + assets * growth // WAD
    return -(-(position_shares * (accrued_assets + 1)) // (shares + 10**6))


def insert_block(db, sequence, row, snapshot, route):
    hash_ = row["block_hash"]
    number = row["block_number"]
    now = row["timestamp"]
    price = int(row["price"])
    sy_index = int(row["sy_index"])
    py_stored = int(row["py_index_stored"])
    cached = int(row["cache_index"] and row["py_last_block"] == number)
    py_index = py_stored if cached else max(py_stored, sy_index)
    annual_pt_yield = math.expm1(
        (int(row["cumulative_now"]) - int(row["cumulative_before"])) / (row["twap_seconds"] * WAD))
    borrow_per_second = 0.05 / YEAR
    lltv = 915 * WAD // 1000
    collateral = 100_000 * WAD
    debt = collateral * price // PRICE_SCALE * (76, 80, 87)[sequence % 3] // 100
    position_source = "synthetic"
    if snapshot:
        if snapshot["oracle_price"] != row["price"] or snapshot["timestamp"] != now:
            raise ValueError(f"снимок позиции и оракула расходятся на блоке {number}")
        collateral = int(snapshot["collateral"])
        debt = archived_debt(snapshot)
        lltv = int(snapshot["lltv_wad"])
        borrow_per_second = int(snapshot["borrow_rate_wad"]) / WAD
        position_source = "ethereum"
    db.execute("INSERT INTO blocks VALUES(?,?,?,?)",
               (hash_, number, snapshot["parent_hash"] if snapshot else "", now))
    db.execute("INSERT INTO delivery(sequence,hash,kind) VALUES(?,?,?)", (sequence, hash_, "end_block"))
    db.execute("INSERT INTO pendle_twap VALUES(?,?,?,?,?,?,?,?)",
               (hash_, row["cumulative_before"], row["cumulative_now"], row["twap_seconds"],
                row["sy_index"], row["py_index_stored"], cached, row["scale"]))
    # Рост долга использует ставку за секунду, нижняя граница — годовую.
    # Стресс-ставка и переключение не применяются к выбранному оракулу TWAP.
    # Расходы и цены исполнения вне точных архивных котировок заданы для замера.
    db.execute("INSERT INTO observations VALUES(?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?)",
               (hash_, row["price"], row["price"], "0", str(lltv), borrow_per_second, 0.0, 0,
                annual_pt_yield, borrow_per_second * YEAR, str(5 * UNIT), str(4 * UNIT), str(UNIT), "0",
                str(WAD), str(py_index)))
    quotes = {
        "pt_to_base": (price * 999, sy_index * 10**9),
        "base_to_usdc": (sy_index * 999, 10**33),
    }
    db.executemany("INSERT INTO synthetic_quotes VALUES(?,?,?,?)",
                   [(hash_, leg, str(num), str(den)) for leg, (num, den) in quotes.items()])
    quote_source = "synthetic"
    if route:
        quote_source = "ethereum"
        sell, swap = route["pt_to_base"], route["base_to_usdc"]
        if (sell["amount_in"] != str(collateral) or sell["amount_out"] != swap["amount_in"]
                or sell["block_hash"] != hash_ or swap["block_hash"] != hash_):
            raise ValueError(f"архивные котировки расходятся на блоке {number}")
        for leg, quote in (("pt_to_base", sell), ("base_to_usdc", swap)):
            db.execute("INSERT INTO quotes VALUES(?,?,?,?,?,?)",
                       (hash_, leg, quote["amount_in"], quote["amount_out"], None, 0))
    db.execute("INSERT INTO perf_positions VALUES(?,?,?,?,?)",
               (hash_, str(collateral), str(debt), position_source, quote_source))


def build_dataset(dest):
    dest.mkdir(parents=True, exist_ok=True)
    dataset = dest / (VERSION + ".sqlite")
    if dataset.exists():
        raise ValueError(f"каталог уже содержит {dataset.name}")
    history = list(rates())
    oracles = json_rows("oracle-v1.jsonl")
    snapshots = {row["block_hash"]: row for row in json_rows("snapshots.jsonl")}
    routes = {row["pt_to_base"]["block_hash"]: row for row in json_rows("quotes-v1.jsonl")}
    if len(history) != 9226 or len(oracles) != 100 or set(snapshots) != set(routes) or len(snapshots) != 10:
        raise ValueError("неполный контрольный набор")
    earliest = history[0][3] + WINDOW_DAYS * 86400
    eligible = [row for row in oracles if earliest <= row["timestamp"] <= LAST_CONFIRMED
                and row["timestamp"] < row["expiry"]]
    if not set(snapshots).issubset(row["block_hash"] for row in eligible):
        raise ValueError("отсутствуют архивные блоки с позициями")
    db = sqlite3.connect(dataset)
    with db:
        db.executescript(SCHEMA + PERFORMANCE_SCHEMA)
        meta = dict(schema="1", version=VERSION, market=MARKET, network="ethereum",
                    provenance="synthetic", order="historical", start_block=str(eligible[0]["block_number"]),
                    maturity=str(eligible[0]["expiry"]), collateral_decimals="18", loan_decimals="6",
                    oracle_kind="pendle_pt_to_asset_twap", oracle_address=ORACLE,
                    calibration_days=str(WINDOW_DAYS), benchmark_inputs="ethereum_oracle_simulated_execution")
        db.executemany("INSERT INTO metadata VALUES(?,?)", meta.items())
        db.executemany("INSERT INTO rate_trades VALUES(?,?,?,?,?)", history)
        for sequence, row in enumerate(eligible, 1):
            hash_ = row["block_hash"]
            insert_block(db, sequence, row, snapshots.get(hash_), routes.get(hash_))
    db.close()
    sha = hashlib.sha256(dataset.read_bytes()).hexdigest()
    manifest = dest / (VERSION + ".manifest")
    manifest.write_text(f"schema=1\nversion={VERSION}\nfile={dataset.name}\nsha256={sha}\n", encoding="ascii")
    print(json.dumps({"dataset": dataset.name, "sha256": sha, "historical_events": len(eligible),
                      "archived_positions_and_exit_quotes": len(snapshots), "calibration_days": WINDOW_DAYS}))


if __name__ == "__main__":
    if len(sys.argv) != 2:
        sys.exit("Укажите выходной каталог для набора НФТ-01")
    build_dataset(Path(sys.argv[1]))
