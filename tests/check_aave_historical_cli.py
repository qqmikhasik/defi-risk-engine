"""FR-MODE-01, FR-POS-05 и FR-DATA-06. Исторический Aave backtest через --config."""
import gzip
import json
from pathlib import Path
import sqlite3
import subprocess
import sys
import tempfile

from check_aave_paper_archive import DATA, HEIGHT, PT, ROOT, independent
from check_aave_resume import FOLLOWUP
from check_aave_february import FIRST as FEB_HEIGHT, PT as FEB_PT, verify as verify_february
from aave_historical_dataset import build
from historical_rpc import ArchivedRpc
from check_report import calculate_report, parse_journal, verify


def check(binary, height, pt, archives, expected_sha):
    with tempfile.TemporaryDirectory() as temp:
        work = Path(temp)
        dataset = work / "market.sqlite"
        digest = build(dataset, pt, height, archives)
        assert digest == expected_sha
        config = work / "backtest.conf"
        config.write_text(f"mode=backtest\nmarket=aave-v3:{pt}\ndataset=market.sqlite\n"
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
            assert [row["block"]["number"] for row in blocks] == [height, height+1]
            assert events[0] == blocks[0] and len(events) == (3 if height == HEIGHT else 4)
            assert all(row["decision"] and row["position"]["open"] for row in blocks)
            if height == HEIGHT:
                independent(json.loads(gzip.decompress(DATA.read_bytes())), header)
            else:
                rpc = ArchivedRpc()
                for archive in archives:
                    rpc.extend(json.loads(gzip.decompress(archive.read_bytes())))
                verify_february(rpc, [header, *events], expected_mode="backtest")
            verify(calculate_report(header, events), report)
            current = (gzip.decompress((work / "history.gz").read_bytes()), report)
            if previous is not None:
                assert previous == current
            previous = current
        print(json.dumps(dict(digest=digest, blocks=len(blocks), events=len(events),
                              opening=header["opening_costs"], report=report)))
        with sqlite3.connect(dataset) as db:
            db.execute("UPDATE aave_blocks SET snapshot=snapshot || ' ' WHERE number=?", (height+1,))
        invalid = subprocess.run(command, cwd=work, capture_output=True, text=True, timeout=30)
        assert invalid.returncode != 0 and digest in invalid.stderr, invalid.stderr


if __name__ == "__main__":
    binary = Path(sys.argv[1]).resolve()
    check(binary, HEIGHT, PT, [DATA, FOLLOWUP], "16aa5cbc2c99b84b46450b4079d35eebb939c8332908e27bfec2fb44f3636556")
    february = [ROOT / f"data/protocol_aave/historical-{height}.json.gz" for height in (FEB_HEIGHT, FEB_HEIGHT+1)]
    check(binary, FEB_HEIGHT, FEB_PT, february, "6115056864a685d538ffa48708d75f383818f1bb29083c8ff9f012c3961d1a05")
