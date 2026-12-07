"""FR-POS-12/К3, FR-RISK-18/К2. Запускает штатный --config в трёх режимах на помеченной записи."""
import gzip
import hashlib
import json
from pathlib import Path
import sqlite3
import subprocess
import sys
import tempfile

from aave_source_test import KNOWN, WAD, position


def create_fixture(folder):
    market = "0x" + "12" * 20
    records = []
    for index, percent in enumerate((101, 101, 101, 100, 99, 98), 1):
        revision = 11 if index == 1 else 12
        impl = KNOWN[revision] if index <= 2 else "0x" + "ab" * 20
        row = position(100, 90, revision=revision, implementation=impl)
        price = percent * 10**6
        row.update(number=index, hash=f"0x{index:064x}", parent=f"0x{index - 1:064x}", timestamp=12*index,
                   pt_price=price, account_hf=percent * WAD // 100, account_collateral=100 * price,
                   discount_rate_wad=(4 if index >= 4 else 3) * WAD // 100,
                   maturity=31536000 // 2 + 48, discount_updates=int(index == 4))
        records.append(json.dumps(row, sort_keys=True, separators=(",", ":")))
    digest = hashlib.sha256("".join(r + "\n" for r in records).encode()).hexdigest()
    path = folder / "aave.sqlite"
    with sqlite3.connect(path) as db:
        db.execute("CREATE TABLE aave_meta(name TEXT PRIMARY KEY,value TEXT NOT NULL)")
        db.execute("CREATE TABLE aave_blocks(number INTEGER PRIMARY KEY,snapshot TEXT NOT NULL)")
        db.executemany("INSERT INTO aave_meta VALUES (?,?)", (("market",market),("chain_id","1"),
                       ("version","synthetic-aave-k3"),("sha256",digest)))
        db.executemany("INSERT INTO aave_blocks VALUES (?,?)", enumerate(records, 1))
    db.close()
    return market, path


def check(binary, folder, market, dataset, mode):
    journal = folder / (mode + ".gz")
    cfg = folder / (mode + ".conf")
    lines = ["mode=" + mode, "market=aave-v3:" + market, "journal=" + str(journal)]
    if mode == "backtest":
        lines += ["dataset=" + str(dataset)]
    else:
        lines += ["recording=" + str(dataset), "rpc=https://example.invalid/"]
    lines += ["account=" + "0x" + "55"*20] if mode == "live" else ["capital=100"]
    cfg.write_text("\n".join(lines) + "\n", encoding="utf-8")
    proc = subprocess.run([str(binary), "--config", str(cfg)], capture_output=True, text=True, timeout=30)
    assert proc.returncode == 0, (proc.stdout, proc.stderr)
    with gzip.open(journal, "rt", encoding="utf-8") as data:
        records = [row for row in map(json.loads, data) if "operations" in row]
    live = mode == "live"
    assert len(records) == (6 if live else 5), (mode, records)
    assert "ревизия 11" in records[1]["reason"] and "ревизия 12" in records[1]["reason"]
    assert "Неизвестная реализация" in records[2]["reason"]
    assert "Блок 4: изменена ставка" in records[3]["reason"]
    assert f"L_U_wad={9*WAD*975//(10*980)}" in records[3]["reason"]
    risk = records[3]["observed_risk"]
    assert risk["health_factor"] == 1 and risk["ltv"] > 0
    assert abs(risk["upper_ltv"] - (9 * 975) / (10 * 980)) < 1e-12
    assert not records[3]["operations"], records[3]
    report = json.loads(proc.stdout.splitlines()[-1])
    assert report["liquidations"] == int(not live)
    if live:
        assert all(r["position"]["open"] and not r["operations"] for r in records)
        assert "Предупреждение Aave: HF < 1" in records[4]["reason"] and records[5]["position"]["open"]
    else:
        result = records[4]
        assert len(result["operations"]) == 1 and "модельное допущение" in result["operations"][0]["reason"]
        assert not result["position"]["open"] and result["position"]["collateral_pt"] == result["position"]["debt_usdc"] == "0"


if __name__ == "__main__":
    with tempfile.TemporaryDirectory() as tmp:
        folder = Path(tmp)
        market, dataset = create_fixture(folder)
        for mode in ("backtest", "paper-trading", "live"):
            check(Path(sys.argv[1]).resolve(), folder, market, dataset, mode)
