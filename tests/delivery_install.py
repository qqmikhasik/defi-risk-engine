"""ADR-0007, FR-MODE-01/04. Самостоятельный запуск перемещённой установки."""
import gzip
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile


def run(binary, work, *args):
    return subprocess.run(
        [binary, *args], cwd=work, env={**os.environ, "PATH": ""},
        text=True, capture_output=True, timeout=40, check=True,
    ).stdout


def check_example(binary, examples, work, config, journal, events):
    output = run(binary, work, "--config", examples / config)
    report = json.loads(output.splitlines()[-1])
    assert report["type"] == "report" and report["liquidations"] == 0, report
    with gzip.open(work / journal, "rt", encoding="utf-8") as stream:
        records = [json.loads(line) for line in stream]
    assert len(records) == events + 1, len(records)
    return report


def main():
    cmake, build, bindir, datadir = sys.argv[1:]
    with tempfile.TemporaryDirectory() as directory:
        root = Path(directory)
        stage = root / "stage"
        subprocess.run([cmake, "--install", build, "--prefix", stage], check=True)
        install = root / "moved install"
        stage.rename(install)
        work = root / "work"
        work.mkdir()
        binary = install / bindir / "defi-risk-engine"
        examples = install / datadir / "defi-risk-engine/examples"
        history = (examples / "morpho-history.conf").read_text(encoding="utf-8").splitlines()
        assert "start_date=2025-05-20" in history and "end_date=2025-05-20T00:30:00Z" in history
        assert "mode=backtest" in history and "history_bulk=sqd" in history
        for filename, mode in (("morpho-paper.conf", "paper-trading"), ("morpho-live.conf", "live")):
            config = (examples / filename).read_text(encoding="utf-8").splitlines()
            assert f"mode={mode}" in config and any(line.startswith("recording=") for line in config)
        help_text = run(binary, work, "--help")
        for keyword in ("--config", "backtest", "paper-trading", "live", "--step", "--check-history", "--prepare-history"):
            assert keyword in help_text, keyword
        for field, detail in (("capital", "USDC"), ("target", "LTV"), ("depeg", "0.05"),
                              ("epsilon", "0.0001"), ("twap_horizon_seconds", "10800")):
            assert any(line.lstrip().startswith(field + " ") and detail in line
                       for line in help_text.splitlines()), (field, detail)
        control = check_example(binary, examples, work, "control.conf", "decisions.jsonl.gz", 10)
        assert control["final_equity_usdc"] == "1000000000" and control["rebalances"] == 1, control
        replay = check_example(binary, examples, work, "morpho-replay.conf", "morpho-replay.jsonl.gz", 80)
        assert replay["rebalances"] == 0, replay
        aave = examples / "aave-july-2025"
        output = run(binary, work, "--config", aave / "backtest.conf")
        assert output == (aave / "report.txt").read_text(encoding="utf-8")
        assert (work / "run.jsonl.gz").read_bytes() == (aave / "journal.jsonl.gz").read_bytes()
        # HTTP-сервер с архивными ответами работает в тестовом процессе. Установленный
        # клиент читает его в обоих сетевых режимах без интерпретатора в PATH.
        for scenario in ("check_aave_paper_archive.py", "check_aave_live_archive.py"):
            script = Path(__file__).with_name(scenario)
            subprocess.run([sys.executable, "-B", script, binary], cwd=work,
                           env={**os.environ, "PATH": ""}, check=True, timeout=90)


if __name__ == "__main__":
    main()
