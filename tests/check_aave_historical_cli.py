"""FR-MODE-01, FR-POS-05 и FR-DATA-06. Исторический Aave backtest через --config."""
import gzip
import json
from pathlib import Path
import sqlite3
import subprocess
import sys
import tempfile

from check_aave_paper_archive import DATA, HEIGHT, PT, independent
from check_aave_resume import FOLLOWUP
from aave_historical_dataset import build
from check_report import calculate_report, parse_journal, verify


def check(binary):
    with tempfile.TemporaryDirectory() as temp:
        work = Path(temp)
        dataset = work / "july.sqlite"
        digest = build(dataset, PT, HEIGHT, [DATA, FOLLOWUP])
        assert digest == "16aa5cbc2c99b84b46450b4079d35eebb939c8332908e27bfec2fb44f3636556"
        config = work / "backtest.conf"
        config.write_text(f"mode=backtest\nmarket=aave-v3:{PT}\ndataset=july.sqlite\n"
                          "capital=1000\ntarget=0.6\njournal=history.gz\n", encoding="utf-8")
        command = [binary, "--config", config]
        previous = None
        for _ in range(2):
            output = subprocess.run(command, cwd=work, capture_output=True, text=True, timeout=30)
            assert output.returncode == 0, (output.stdout, output.stderr)
            header, events = parse_journal(work / "history.gz")
            report = json.loads(output.stdout.splitlines()[-1])
            assert header["settings"]["mode"] == "backtest" and header["provenance"] == "fixed_aave_rpc"
            assert header["dataset_sha256"] == digest
            blocks = [row for row in events if row["kind"] == "end_block"]
            assert [row["block"]["number"] for row in blocks] == [HEIGHT, HEIGHT+1]
            assert all(row["decision"] and row["position"]["open"] for row in blocks)
            independent(json.loads(gzip.decompress(DATA.read_bytes())), header)
            verify(calculate_report(header, events), report)
            current = (gzip.decompress((work / "history.gz").read_bytes()), report)
            if previous is not None:
                assert previous == current
            previous = current
        print(json.dumps(dict(digest=digest, blocks=len(blocks), events=len(events),
                              opening=header["opening_costs"], report=report)))
        with sqlite3.connect(dataset) as db:
            db.execute("UPDATE aave_blocks SET snapshot=snapshot || ' ' WHERE number=?", (HEIGHT+1,))
        invalid = subprocess.run(command, cwd=work, capture_output=True, text=True, timeout=30)
        assert invalid.returncode != 0 and digest in invalid.stderr, invalid.stderr


if __name__ == "__main__":
    check(Path(sys.argv[1]).resolve())
