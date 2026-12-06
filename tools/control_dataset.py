"""FR-DATA-06, FR-MODE-01. Сборка открытого синтетического набора (Python 3, stdlib)."""
import hashlib
import json
import sqlite3
import sys
from pathlib import Path

YEAR = 365 * 86400
WAD = 10**18
PRICE_SCALE = 10**36
UNIT = 10**6
MARKET = "synthetic-morpho-linear"
START = 1704067200
MATURITY = START + YEAR
SCHEMA = """
CREATE TABLE metadata(key TEXT PRIMARY KEY, value TEXT NOT NULL);
CREATE TABLE blocks(hash TEXT PRIMARY KEY, number INTEGER NOT NULL, parent TEXT NOT NULL,
                    timestamp INTEGER NOT NULL);
CREATE TABLE observations(hash TEXT PRIMARY KEY REFERENCES blocks, oracle TEXT NOT NULL,
  base_price TEXT NOT NULL, discount_wad TEXT NOT NULL, lltv_wad TEXT NOT NULL,
  debt_rate REAL NOT NULL, stress_rate REAL NOT NULL, switch_seconds INTEGER NOT NULL,
  pt_yield REAL NOT NULL, borrow_apr REAL NOT NULL, rebalance_cost TEXT NOT NULL,
  gas TEXT NOT NULL, fee TEXT NOT NULL, slippage TEXT NOT NULL,
  redemption_num TEXT NOT NULL, redemption_den TEXT NOT NULL);
CREATE TABLE logs(hash TEXT REFERENCES blocks, log_index INTEGER, accrued TEXT NOT NULL,
                  liquidated TEXT NOT NULL, seized TEXT NOT NULL, PRIMARY KEY(hash,log_index));
CREATE TABLE delivery(sequence INTEGER PRIMARY KEY, hash TEXT NOT NULL REFERENCES blocks,
  kind TEXT NOT NULL, log_index INTEGER, issue TEXT NOT NULL DEFAULT 'none',
  ancestor TEXT NOT NULL DEFAULT '');
CREATE TABLE quotes(hash TEXT REFERENCES blocks, leg TEXT NOT NULL, amount_in TEXT NOT NULL,
  amount_out TEXT, oracle_out TEXT, missing INTEGER NOT NULL, PRIMARY KEY(hash,leg,amount_in));
CREATE TABLE synthetic_quotes(hash TEXT REFERENCES blocks, leg TEXT NOT NULL, num TEXT NOT NULL,
  den TEXT NOT NULL, PRIMARY KEY(hash,leg));
"""

def make_dataset(path):
    if path.exists():
        raise ValueError(f"Каталог уже содержит {path.name}")
    db = sqlite3.connect(path)
    with db:
        db.executescript(SCHEMA)
        metadata = dict(schema="1", version="control-v1", market=MARKET, network="synthetic",
                        provenance="synthetic", order="historical", start_block="100",
                        maturity=str(MATURITY), collateral_decimals="6", loan_decimals="6",
                        oracle_kind="synthetic-linear", oracle_address="synthetic:linear-v1")
        db.executemany("INSERT INTO metadata VALUES (?,?)", metadata.items())
        parent = "genesis"
        for i in range(10):
            number = 100 + i
            ts = START + i * 86400
            block = hashlib.sha256(f"control-v1:{number}".encode()).hexdigest()
            db.execute("INSERT INTO blocks VALUES(?,?,?,?)", (block, number, parent, ts))
            # На седьмом блоке основной и расчётный фиды показывают одно и то же падение.
            base = PRICE_SCALE * (90 if i == 6 else 100) // 100
            data = (block, str(base), str(base), "0", str(915 * WAD // 1000),
                    0., 0., 57600, 0., .02, str(5 * UNIT), "0", "0", "0", "1", "1")
            db.execute("INSERT INTO observations VALUES(" + ",".join("?" * len(data)) + ")", data)
            db.execute("INSERT INTO delivery(sequence,hash,kind) VALUES(?,?,?)",
                       (i + 1, block, "end_block"))
            # Только этот искусственный рынок использует линейные котировки без комиссии.
            # Реальная запись использует quotes с точным объёмом из eth_call.
            rates = dict(pt_to_base=(1, 1), base_to_usdc=(base, PRICE_SCALE),
                         usdc_to_base=(PRICE_SCALE, base), base_to_pt=(1, 1), redeem_pt=(1, 1))
            for leg, (num, den) in rates.items():
                db.execute("INSERT INTO synthetic_quotes VALUES(?,?,?,?)",
                           (block, leg, str(num), str(den)))
            parent = block
    db.close()

def main():
    dest = Path(sys.argv[1])
    dest.mkdir(parents=True, exist_ok=True)
    dataset = dest / "control-v1.sqlite"
    make_dataset(dataset)
    digest = hashlib.sha256(dataset.read_bytes()).hexdigest()
    (dest / "control-v1.manifest").write_text(
        f"schema=1\nversion=control-v1\nfile={dataset.name}\nsha256={digest}\n", encoding="ascii")
    print(json.dumps(dict(dataset=dataset.name, sha256=digest, blocks=10)))

if __name__ == "__main__":
    main()
