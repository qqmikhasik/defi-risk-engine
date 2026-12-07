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


def execution(buy_numerator=1, buy_denominator=1):
    def rate(leg, amount_in, amount_out):
        return dict(kind="synthetic_rate", leg=leg, amount_in=amount_in, amount_out=amount_out)
    return dict(borrow_index=10**27, supply_index=10**27, borrow_apr=0, pt_yield=0,
                rebalance_cost=0, protocol_fee=0, gas=0, slippage=0,
                redemption_num=1, redemption_den=1,
                quotes=[rate("usdc_to_base",1,10**12),rate("base_to_pt",buy_denominator,buy_numerator),
                        rate("pt_to_base",10,8),rate("base_to_usdc",10**12,1),rate("redeem_pt",1,1)])


def create_fixture(folder, transform=None):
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
        row["execution"] = execution(100, 101)
        if transform: transform(row, index)
        records.append(json.dumps(row, sort_keys=True, separators=(",", ":")))
    digest = hashlib.sha256("".join(r + "\n" for r in records).encode()).hexdigest()
    path = folder / "aave.sqlite"
    with sqlite3.connect(path) as db:
        db.execute("CREATE TABLE aave_meta(name TEXT PRIMARY KEY,value TEXT NOT NULL)")
        db.execute("CREATE TABLE aave_blocks(number INTEGER PRIMARY KEY,snapshot TEXT NOT NULL)")
        db.executemany("INSERT INTO aave_meta VALUES (?,?)", (("market",market),("chain_id","1"),
                       ("version","synthetic-aave-k3"),("provenance","synthetic_aave"),("sha256",digest)))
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
    lines += ["account=" + "0x" + "55"*20] if mode == "live" else ["capital=11", "target=0.8910891089108911"]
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
    assert report["final_equity_usdc"] is not None
    if not live:
        sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "tools"))
        from check_report import calculate_report, parse_journal, verify
        verify(calculate_report(*parse_journal(journal)), report)
    if live:
        assert all(r["position"]["open"] and not r["operations"] for r in records)
        assert "Предупреждение Aave: HF < 1" in records[4]["reason"] and records[5]["position"]["open"]
    else:
        result = records[4]
        assert len(result["operations"]) == 1 and "модельное допущение" in result["operations"][0]["reason"]
        assert not result["position"]["open"] and result["position"]["collateral_pt"] == result["position"]["debt_usdc"] == "0"


def virtual_case(binary, folder, transform, capital, target, mode="backtest"):
    folder.mkdir()
    market, db = create_fixture(folder, transform)
    journal = folder / "result.gz"
    inputs = f"dataset={db}" if mode == "backtest" else f"recording={db}\nrpc=https://example.invalid/"
    cfg = folder / "run.conf"
    cfg.write_text(f"mode={mode}\nmarket=aave-v3:{market}\ncapital={capital}\ntarget={target}\n"
                   f"{inputs}\njournal={journal}\n", encoding="utf-8")
    result = subprocess.run([binary, "--config", cfg], capture_output=True, text=True, timeout=30)
    return result, journal


def verify_virtual(binary, folder):
    from fractions import Fraction
    sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "tools"))
    from check_report import calculate_report, parse_journal, verify

    def stable(row, i):
        row.update(pt_price=10**8, maturity=31536000, execution=execution(),
                   implementation=KNOWN[12], revision=12, timestamp=i*86400)
        row["execution"].update(gas=100000, protocol_fee=20000)
        for name in ("collateral", "debt", "account_hf", "account_lt", "account_collateral", "account_debt"):
            del row[name]

    for mode in ("backtest", "paper-trading"):
        for capital, target in ((100, .5), (1000, .8)):
            result, logfile = virtual_case(binary, folder/f"{mode}-{capital}", stable, capital, target, mode)
            assert result.returncode == 0, result.stderr
            header, events = parse_journal(logfile)
            balance = header["initial_position"]
            debt, value = int(balance["debt_usdc"]), int(header["initial_oracle_collateral_usdc"])
            assert abs(debt/value-target) <= .001
            assert value-debt == capital*10**6-120000 and header["provenance"] == "synthetic_aave"
            assert len(events)==6 and all(e["decision"]["action"] == "hold" for e in events)
            assert all(e["decision"]["reason"] and e["decision"]["hold_to_maturity_usdc"] is not None for e in events)
            report = json.loads(result.stdout.splitlines()[-1])
            assert report["final_equity_usdc"] == str(value-debt) and report["annual_return"] is not None
            verify(calculate_report(header, events), report)

        for debt in (9200, 9500):
            def liquidating(row, i):
                stable(row, i)
                row.update(lt_bps=9000, bonus_bps=10500, pt_price=2*debt*10000 if i == 1 else 100000000,
                           execution=execution(10000,2*debt))
            result, logfile = virtual_case(binary, folder/f"liquidation-{mode}-{debt}", liquidating,
                                           debt, .5, mode)
            assert result.returncode == 0, result.stderr
            _, events = parse_journal(logfile)
            op, = events[1]["operations"]
            assert op["kind"] == "liquidation", op
            remaining = 0 if debt==9500 else 4600
            seized = 9975 if debt==9500 else 4830
            assert int(op["after"]["debt_usdc"]) == remaining*10**6
            assert int(op["before"]["collateral_pt"])-int(op["after"]["collateral_pt"]) == seized*10**18
            if remaining:
                p = events[2]["position"]
                assert int(p["debt_usdc"])==remaining*10**6 and int(p["collateral_pt"])==(10000-seized)*10**18
                assert abs(events[2]["observed_risk"]["health_factor"] - float(Fraction(5170*9,4600*10)))<1e-12
            else:
                assert len(events)==2 and not op["after"]["open"] and events[-1]["decision"] is None
                assert events[-1]["position"] == op["after"] and int(op["after"]["debt_usdc"]) == 0
                risk = events[-1]["observed_risk"]
                assert risk["ltv"] == 0 and risk["health_factor"] == "+inf", risk
                assert "debt_base=0 LTV=0" in events[-1]["reason"]

    def expired(row, i):
        stable(row,i)
        row["maturity"] = row["timestamp"]
    def missing(row, i):
        stable(row,i)
        del row["execution"]
    for change, word in ((expired, "срок"), (missing, "расходы")):
        result, logfile = virtual_case(binary, folder/word, change, 100, .5)
        assert result.returncode != 0 and word in result.stderr and not logfile.exists()


def verify_recorded_recovery(binary, folder):
    from check_report import calculate_report, parse_journal, verify
    folder.mkdir()
    market, dbpath = create_fixture(folder)
    def observation(number, suffix, parent, rate, sale, fee):
        r = position(1, 1)
        r.update(number=number,hash=f"0x{number*10+suffix:064x}",parent=parent,
                 maturity=20*31536000+100,timestamp=number,discount_rate_wad=rate*10**15,
                 execution=execution(),discount_updates=0)
        r["execution"]["gas"] = fee
        r["execution"]["quotes"][2].update(amount_in=100,amount_out=sale)
        r["execution"]["borrow_index"] += (number-100)*10**20
        return r
    root = observation(100,0,"0x"+"00"*32,30,100,100000)
    a = observation(101,1,root["hash"],35,101,90000)
    b = observation(101,2,root["hash"],30,102,80000)
    tip = observation(102,2,b["hash"],30,102,80000)
    def control(kind,r):
        return dict(event=kind,hash=r["hash"],number=r["number"])
    tape = [root,a,control("reorg",root),b,tip,control("recovered",tip),
            control("interrupted",tip)]
    prev = tip
    for height in range(103,115):
        prev = observation(height,2,prev["hash"],30,102,80000)
        tape.append(prev)
    tape.append(control("recovered",prev))
    records = [json.dumps(r,sort_keys=True,separators=(",",":")) for r in tape]
    digest = hashlib.sha256("".join(r+"\n" for r in records).encode()).hexdigest()
    with sqlite3.connect(dbpath) as db:
        db.execute("CREATE TABLE aave_events(sequence INTEGER PRIMARY KEY,record TEXT NOT NULL)")
        db.executemany("INSERT INTO aave_events VALUES (?,?)",enumerate(records,1))
        db.execute("UPDATE aave_meta SET value=? WHERE name='sha256'",(digest,))
        db.execute("DROP TABLE aave_blocks")
    for mode in ("backtest","paper-trading"):
        log = folder/(mode+".gz")
        cfg = folder/(mode+".conf")
        source = f"dataset={dbpath}" if mode=="backtest" else f"recording={dbpath}\nrpc=https://example.invalid/"
        cfg.write_text(f"mode={mode}\nmarket=aave-v3:{market}\ncapital=1000\ntarget=0.8\n"
                       f"{source}\njournal={log}\n",encoding="utf-8")
        out = subprocess.run([binary,"--config",cfg],capture_output=True,text=True,check=True,timeout=30)
        header, events = parse_journal(log)
        assert events[0]["decision"]["action"]=="reduce_leverage" and events[1]["created_order"]
        assert events[2]["invalidated"]==[events[1]["sequence"]]
        assert any(op["kind"]=="orphaned_order" for op in events[2]["operations"])
        first, = events[1]["operations"]
        replacement, = events[3]["operations"]
        assert first["kind"]==replacement["kind"]=="executed" and first["order"]==replacement["order"]
        assert first["before"]==replacement["before"] and first["after"]!=replacement["after"]
        assert first["costs"]["gas_usdc"]=="90000" and replacement["costs"]["gas_usdc"]=="80000"
        assert events[3]["decision"] is None and events[4]["decision"] is None
        assert events[5]["kind"]=="recovered" and events[5]["decision"] is not None
        assert events[6]["kind"]=="interrupted" and events[6]["block"]["number"]==102
        assert [r["block"]["number"] for r in events[7:19]]==list(range(103,115))
        assert all(r["decision"] is None for r in events[7:19])
        assert events[19]["kind"]=="recovered" and events[19]["decision"] is not None
        last_balance = events[19]["position"]
        # Переоценка до вершины считает индекс от последнего исполнения один раз.
        settled = next(r for r in reversed(events[:19]) if any(op["kind"]=="executed" for op in r["operations"]))
        settled_i = 10**27+(settled["block"]["number"]-100)*10**20
        expected = -(-int(settled["position"]["debt_usdc"])*(10**27+14*10**20)//settled_i)
        assert int(last_balance["debt_usdc"])==expected
        assert last_balance["collateral_pt"]==settled["position"]["collateral_pt"]
        report = json.loads(out.stdout.splitlines()[-1])
        verify(calculate_report(header,events),report)
        assert any("102" in line and "связ" in line.lower() for line in out.stdout.splitlines())


if __name__ == "__main__":
    with tempfile.TemporaryDirectory() as tmp:
        folder = Path(tmp)
        market, dataset = create_fixture(folder)
        for mode in ("backtest", "paper-trading", "live"):
            check(Path(sys.argv[1]).resolve(), folder, market, dataset, mode)
        verify_virtual(Path(sys.argv[1]).resolve(), folder)
        from aave_upgrade_history_test import position_history
        position_history(sys.argv[1])
        verify_recorded_recovery(Path(sys.argv[1]).resolve(), folder/"recovery")
