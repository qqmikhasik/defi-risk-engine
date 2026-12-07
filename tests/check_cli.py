"""FR-MODE-01/05/06, FR-OUT-03. Приёмка через обычный CLI Linux."""
import gzip
import hashlib
import json
from pathlib import Path
import selectors
import shutil
import signal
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
