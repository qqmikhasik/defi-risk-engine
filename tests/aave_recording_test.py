"""FR-MODE-04. Новый файл paper и повтор при полностью остановленном узле Ethereum."""
import gzip
import json
from pathlib import Path
import signal
import sqlite3
import subprocess
import sys
import tempfile
import threading

from check_aave_february import ArchivedBlocks, PT as FEBRUARY
from check_aave_resume import TwoBlocks, PT as JULY, wait_at


def journal(path):
    with gzip.open(path, "rt", encoding="utf-8") as stream:
        return list(map(json.loads, stream))


def check(binary, protocol, pt):
    with tempfile.TemporaryDirectory() as work:
        root = Path(work)
        recording = root / "input.sqlite"
        config = root / "run.conf"
        common = f"market=aave-v3:{pt}\ncapital=1000\ntarget=0.6\nrecording=input.sqlite\n"
        with protocol() as node:
            # Старые публичные RPC могут обслуживать только одиночные запросы.
            node.single_only = pt == FEBRUARY
            node.batch_refusals = 0
            worker = threading.Thread(target=node.serve_forever)
            worker.start()
            try:
                config.write_text(common + f"mode=paper-trading\nrpc=http://127.0.0.1:{node.server_port}\njournal=paper.gz\n")
                with subprocess.Popen([binary, "--config", config], cwd=root, stdout=subprocess.PIPE,
                                      stderr=subprocess.PIPE, text=True) as process:
                    try:
                        if isinstance(node, TwoBlocks):
                            wait_at(node.waiting, process, node)
                            node.advance.set()
                        wait_at(node.processed, process, node)
                        process.send_signal(signal.SIGINT)
                        output, error = process.communicate(timeout=15)
                        assert process.returncode == 0 and not node.errors, (error, node.errors)
                        if node.single_only:
                            assert node.batch_refusals > 0
                    finally:
                        if process.poll() is None:
                            process.kill()
                            process.communicate()
            finally:
                node.shutdown()
                worker.join()

        original = journal(root / "paper.gz")
        assert sum(row.get("kind") == "end_block" for row in original) == 2
        assert recording.exists()
        # Капитализация hex-цифр не меняет идентичность записанного Ethereum-рынка.
        replay_market = common.replace(pt, "0x" + pt[2:].upper())
        config.write_text(replay_market + "mode=backtest\njournal=replay.gz\n")
        replay = subprocess.run([binary, "--config", config], cwd=root, capture_output=True, text=True, timeout=30)
        assert replay.returncode == 0, replay.stderr
        restored = journal(root / "replay.gz")
        assert len(original) == len(restored), (len(original), len(restored))
        for index, (left, right) in enumerate(zip(original[1:], restored[1:]), 1):
            differences = {k: (left.get(k), right.get(k)) for k in left.keys() | right.keys() if left.get(k) != right.get(k)}
            assert not differences, (index, differences)
        for key in ("initial_position", "opening_costs", "start_block"):
            assert original[0][key] == restored[0][key]
        assert json.loads(output.splitlines()[-1]) == json.loads(replay.stdout.splitlines()[-1])
        with sqlite3.connect(recording) as archive:
            archive.execute("UPDATE delivery SET header=header || ' ' WHERE id=1")
        corrupt = subprocess.run([binary, "--config", config], cwd=root, capture_output=True, text=True, timeout=30)
        assert corrupt.returncode and "SHA-256" in corrupt.stderr, corrupt.stderr
        print(f"{pt}: совпали входная позиция, расходы и {len(original)-1} событий за два блока")


if __name__ == "__main__":
    binary = Path(sys.argv[1]).resolve()
    check(binary, TwoBlocks, JULY)
    check(binary, ArchivedBlocks, FEBRUARY)
