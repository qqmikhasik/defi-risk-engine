"""FR-MODE-08/К1. Реальный SIGKILL до и после исполнения приказа Morpho на N+1."""
import gzip
import json
import os
from pathlib import Path
import selectors
import shutil
import signal
import subprocess
import sys
import tempfile
import time


def wait_text(process, needle):
    with selectors.DefaultSelector() as selector:
        selector.register(process.stdout, selectors.EVENT_READ)
        buf = b""
        deadline = time.monotonic()+15
        while needle.encode() not in buf:
            if not selector.select(max(0,deadline-time.monotonic())):
                raise AssertionError((needle,buf))
            part = os.read(process.stdout.fileno(),8192)
            if not part: raise AssertionError((needle,buf,process.poll(),process.stderr.read()))
            buf += part
        return buf.decode()


def step(binary, cwd):
    return subprocess.Popen([binary,"--config","control.conf","--step"],cwd=cwd,
                            stdin=subprocess.PIPE,stdout=subprocess.PIPE,stderr=subprocess.PIPE,
                            start_new_session=True)


def check(binary, examples):
    with tempfile.TemporaryDirectory() as tmp:
        directory=Path(tmp)
        for name in ("control.conf","control-v1.manifest","control-v1.sqlite"):
            shutil.copyfile(examples/name,directory/name)
        command=[binary,"--config","control.conf"]
        expected=subprocess.run(command,cwd=directory,check=True,capture_output=True,text=True)
        log=directory/"decisions.jsonl.gz"
        all_rows=gzip.decompress(log.read_bytes()).splitlines(keepends=True)
        expected_report=json.loads(expected.stdout.splitlines()[-1])
        db=directory/"decisions.jsonl.gz.checkpoint.sqlite"
        assert not db.exists()
        # На событии 7 ожидает приказ; событие 8 исполняет его и изменяет долг.
        assert json.loads(all_rows[7])["pending_order"]
        assert json.loads(all_rows[8])["operations"][0]["kind"]=="executed"
        for stop_after in (7,8):
            proc=step(binary,directory)
            try:
                wait_text(proc,"Enter:")
                proc.stdin.write(b"\n"*stop_after);proc.stdin.flush()
                wait_text(proc,f"Событие {stop_after} записано")
                busy=subprocess.run(command,cwd=directory,capture_output=True,text=True)
                assert busy.returncode!=0 and "другой процесс" in busy.stderr
            finally:
                os.killpg(proc.pid,signal.SIGKILL)
                proc.communicate(timeout=10)
            assert proc.returncode==-signal.SIGKILL and db.is_file()
            assert gzip.decompress(log.read_bytes())==b"".join(all_rows[:stop_after+1])
            saved=log.read_bytes()
            (directory/"wrong.conf").write_text((directory/"control.conf").read_text()+"\ninterval_minutes=4\n")
            wrong=subprocess.run([binary,"--config","wrong.conf"],cwd=directory,capture_output=True,text=True)
            assert wrong.returncode!=0 and "не совпадают" in wrong.stderr
            assert log.read_bytes()==saved
            # Моделирует оборванную запись gzip после подтверждения транзакции SQLite.
            with log.open("ab") as output: output.write(b"\x1f\x8b\x08")
            proc=step(binary,directory)
            try:
                restored=wait_text(proc,f"Состояние восстановлено после события {stop_after}")
                assert " записано" not in restored
                assert any(p.read_bytes()==saved+b"\x1f\x8b\x08" for p in directory.glob("*.damaged"))
                assert gzip.decompress(log.read_bytes())==b"".join(all_rows[:stop_after+1])
                proc.stdin.write(b"\n");proc.stdin.flush()
                wait_text(proc,f"Событие {stop_after+1} записано")
                tail,error=proc.communicate(input=b"\n"*len(all_rows),timeout=15)
                assert proc.returncode==0,error
                assert json.loads(tail.decode().splitlines()[-1])==expected_report
            finally:
                if proc.poll() is None:
                    os.killpg(proc.pid,signal.SIGKILL)
                    proc.communicate(timeout=10)
            assert gzip.decompress(log.read_bytes())==b"".join(all_rows) and not db.exists()


if __name__=="__main__":
    check(Path(sys.argv[1]).resolve(),Path(sys.argv[2]).resolve())
