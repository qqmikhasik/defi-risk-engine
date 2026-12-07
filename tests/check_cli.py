"""FR-MODE-01/05/06, FR-OUT-03. Приёмка через обычный CLI Linux."""
import gzip
import hashlib
import json
from pathlib import Path
import selectors
import shutil
import signal
import sqlite3
import subprocess
import sys
import tempfile
import time

binary = str(Path(sys.argv[1]).resolve())
example = Path(sys.argv[2]).resolve()

def run(cwd, config="control.conf", success=True):
    p = subprocess.run([binary, "--config", config], cwd=cwd, capture_output=True, text=True, timeout=15)
    if (p.returncode == 0) != success:
        raise AssertionError((p.returncode, p.stdout, p.stderr))
    return p

def wait_line(proc, needle):
    # На вход подаётся ровно одна команда на событие. Следующая команда ждёт сигнала.
    with selectors.DefaultSelector() as selector:
        selector.register(proc.stdout,selectors.EVENT_READ)
        data = bytearray()
        end = time.monotonic()+8
        while needle.encode() not in data:
            if not selector.select(max(0,end-time.monotonic())):
                raise AssertionError(f"Тайм-аут: {needle}, вывод {data!r}")
            import os
            part=os.read(proc.stdout.fileno(),8192)
            if not part: raise AssertionError(f"Раннее завершение: {data!r}")
            data.extend(part)

def run_control_variant(dest, version, prepare):
    for name in ("control.conf", "control-v1.sqlite"):
        shutil.copy(example / name, dest / name)
    path = dest / "control-v1.sqlite"
    with sqlite3.connect(path) as db:
        db.execute("UPDATE metadata SET value=? WHERE key='version'", (version,))
        prepare(db)
    digest = hashlib.sha256(path.read_bytes()).hexdigest()
    (dest / "control-v1.manifest").write_text(
        f"schema=1\nversion={version}\nfile={path.name}\nsha256={digest}\n")
    result = run(dest)
    with gzip.open(dest / "decisions.jsonl.gz", "rt", encoding="utf-8") as journal:
        return list(map(json.loads, journal)), result


def check_carry_deficit():
    # FR-DEC-01/04. История control-v1, год до погашения, 40% годовых по долгу.
    with tempfile.TemporaryDirectory() as tmp:
        def prepare(db):
            db.execute("UPDATE observations SET debt_rate=?, borrow_apr=0.4", (0.4/(365*86400),))
        (_, first, second, *_), _ = run_control_variant(Path(tmp), "carry-deficit-v1", prepare)
        decision = first["decision"]
        # 4 000 USDC × (1 + 0,4 + 0,4²/2 + 0,4³/6), долг округляется вверх.
        assert (decision["early_exit_usdc"], decision["hold_to_maturity_usdc"]) == (
            "1000000000", "-962666667"), decision
        assert decision["action"] == "close" and first["created_order"]["action"] == "close"
        assert first["block"]["number"] == 100 and second["block"]["number"] == 101
        assert [op["kind"] for op in second["operations"]] == ["executed"]
        assert not second["position"]["open"] and second["position"]["cash_usdc"] == "1000000000"
        print(f"Блок {first['block']['number']}: {decision['action']}, "
              f"выход {decision['early_exit_usdc']}, удержание {decision['hold_to_maturity_usdc']} "
              f"(минимальные единицы USDC). Блок {second['block']['number']}: "
              f"{second['operations'][0]['kind']}, остаток {second['position']['cash_usdc']}.")


check_carry_deficit()

def check_reserve_timer():
    # FR-RISK-16/К1. В момент решения основной LTV ниже L_U, резервный уже выше.
    def prepare(db):
        db.execute("CREATE TABLE oracle_switch(hash TEXT PRIMARY KEY, reserve_price TEXT, switch_at INTEGER)")
        db.execute("INSERT INTO oracle_switch SELECT hash, ?, timestamp+57600 FROM blocks WHERE number=100",
                   (str(9 * 10**35),))
    with tempfile.TemporaryDirectory() as tmp:
        (_, first, second, *_), run_result = run_control_variant(Path(tmp), "reserve-timer-v1", prepare)
    d = first["decision"]
    assert d["action"] == "reduce_leverage" and d["ltv"] < d["upper_ltv"] < d["reserve_ltv"]
    assert abs(d["reserve_ltv"] - 8/9) < 1e-15 and d["switch_seconds_left"] == 57600
    assert "резервной цене" in d["reason"] and d["reason"] in run_result.stdout
    before = first["position"]
    pt, debt = int(before["collateral_pt"]), int(before["debt_usdc"])
    sold, repaid = int(d["collateral_amount_pt"]), int(d["debt_amount_usdc"])
    assert repaid <= sold
    assert 5 * (debt - repaid) <= 4 * (pt - sold)
    assert 5 * (debt - repaid) <= 4 * ((pt - sold) * 9 // 10)
    # При курсе обмена 1:1 даже вся выручка от продажи на одну единицу меньше не даёт цели.
    assert 5 * (debt - (sold - 1)) > 4 * ((pt - (sold - 1)) * 9 // 10)
    assert second["operations"][0]["order"] == first["created_order"]

check_reserve_timer()

with tempfile.TemporaryDirectory() as tmp:
    dest=Path(tmp)
    for f in ("control.conf","control-v1.manifest","control-v1.sqlite"):
        shutil.copy(example/f,dest/f)
    original=(dest/"control.conf").read_text()
    first=run(dest)
    report=json.loads(first.stdout.splitlines()[-1])
    full=gzip.decompress((dest/"decisions.jsonl.gz").read_bytes())
    lines=full.splitlines(keepends=True)
    output=dest/"report.out"
    output.write_text(first.stdout)
    subprocess.run([sys.executable,str(example.parent/"tools/check_report.py"),
                    str(dest/"decisions.jsonl.gz"),str(output)],check=True,capture_output=True)
    assert len(lines)==11
    assert len([json.loads(line) for line in lines])==11
    assert json.loads(run(dest).stdout.splitlines()[-1])==report
    assert full==gzip.decompress((dest/"decisions.jsonl.gz").read_bytes())
    for sig in (signal.SIGINT,signal.SIGTERM):
        proc=subprocess.Popen([binary,"--config","control.conf","--step"],cwd=dest,
                              stdin=subprocess.PIPE,stdout=subprocess.PIPE,stderr=subprocess.PIPE)
        try:
            wait_line(proc,"Enter:")
            for k in range(1,5):
                proc.stdin.write(b"\n")
                proc.stdin.flush()
                wait_line(proc,f"Событие {k} записано")
            then=time.monotonic()
            proc.send_signal(sig)
            tail,err=proc.communicate(timeout=9)
            assert proc.returncode==0 and time.monotonic()-then<10,(tail,err)
            assert gzip.decompress((dest/"decisions.jsonl.gz").read_bytes())==b"".join(lines[:5])
        finally:
            if proc.poll() is None: proc.kill(); proc.wait()
    cases=[(original+"wrong_field=2\n","wrong_field"),
           (original.replace("market=synthetic-morpho-linear","market=unknown"),"100"),
           (original.replace("depeg=0.05",""),"depeg"),
           (original.replace("capital=1000",""),"capital"),
           (original+"epsilon=0\n","epsilon")]
    for contents,expected in cases:
        (dest/"error.conf").write_text(contents)
        assert expected in run(dest,"error.conf",success=False).stderr
    # Ошибочный путь журнала не должен повредить ни конфиг, ни набор, ни его жёсткую ссылку.
    import os
    for target in ("error.conf", "control-v1.manifest", "control-v1.sqlite", "linked.sqlite"):
        if target == "linked.sqlite":
            os.link(dest / "control-v1.sqlite", dest / target)
        (dest / "error.conf").write_text(original + "journal=" + target + "\n")
        before = (dest / target).read_bytes()
        assert "должны различаться" in run(dest, "error.conf", success=False).stderr
        assert (dest / target).read_bytes() == before
    path=dest/"control-v1.sqlite"
    data=bytearray(path.read_bytes()); data[-1]^=1; path.write_bytes(data)
    err=run(dest,success=False).stderr
    assert hashlib.sha256(data).hexdigest() in err and "control-v1.sqlite" in err
    manifest=dest/"control-v1.manifest"
    old=manifest.read_text().split("sha256=")[1].strip()
    assert old in err
    manifest.write_text(manifest.read_text().replace(old,hashlib.sha256(data).hexdigest()))
    assert "Требуется новая версия" in run(dest,success=False).stderr
