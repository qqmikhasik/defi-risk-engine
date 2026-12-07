"""FR-MODE-08/К1. Убийство одного PID CLI на реальном HTTP-транспорте тестовой цепочки."""
import os
from morpho_fixture import fixture_binary
from pathlib import Path
import signal
import sqlite3
import subprocess
import sys
import tempfile
import threading

from check_paper_cli import (FixtureNode, exercise, fixture_environment, paper_config,
                             read_journal, replay, run_cli, verified_recording)


def recover(binary, root, directory, baseline, stop):
    directory.mkdir()
    with FixtureNode(hold_after=stop) as node:
        thread = threading.Thread(target=node.serve_forever)
        thread.start()
        try:
            env = fixture_environment(root)
            config = paper_config(directory, node)
            command = [fixture_binary(binary), "--config", str(config)]
            with subprocess.Popen(command, cwd=directory, env=env, stdout=subprocess.PIPE,
                                  stderr=subprocess.PIPE, start_new_session=True) as process:
                try:
                    assert node.waiting_for_next.wait(15), (node.errors, process.poll())
                    concurrent = subprocess.run(command, cwd=directory, env=env, capture_output=True)
                    assert concurrent.returncode and "другой процесс" in concurrent.stderr.decode()
                    os.kill(process.pid, signal.SIGKILL)
                    process.communicate(timeout=10)
                    assert process.returncode == -signal.SIGKILL
                finally:
                    if process.poll() is None:
                        os.killpg(process.pid, signal.SIGKILL)
                        process.communicate(timeout=10)
            log = directory/"paper.jsonl.gz"
            source = directory/"paper.jsonl.gz.source.sqlite"
            economy = directory/"paper.jsonl.gz.checkpoint.sqlite"
            recording = directory/"paper.jsonl"
            assert source.exists() and economy.exists()
            original = read_journal(log)
            assert original[-1]["block"]["number"] == stop
            assert original[-1]["pending_order"] if stop == 101 else original[-1]["operations"]
            # Моделируем отдельно окно между фиксацией курсора и фиксацией строки C++.
            if stop == 102:
                with sqlite3.connect(economy) as db:
                    db.execute("DELETE FROM records WHERE id=(SELECT max(id) FROM records)")
            with recording.open("ab") as f:
                f.write(b'{"partial":')
            damaged = recording.read_bytes()
            confirmed_quotes = len(node.quoted)
            node.hold_after = None
            node.release_next.set()
            run_cli(binary, config, directory, env)
            assert not source.exists() and not economy.exists()
            assert any(p.read_bytes() == damaged for p in directory.glob("*.damaged"))
            assert all(number > stop for number, leg in node.quoted[confirmed_quotes:])
            assert not node.errors, node.errors
        finally:
            node.hold_after = None
            node.release_next.set()
            node.shutdown()
            thread.join()
    assert read_journal(log) == baseline
    assert replay(binary, directory)[1:] == baseline[1:]
    return verified_recording(recording)


if __name__ == "__main__":
    binary, root = (Path(arg).resolve() for arg in sys.argv[1:])
    with tempfile.TemporaryDirectory() as tmp:
        base = Path(tmp)
        header, events = exercise(binary, root, base)
        expected = verified_recording(base/"paper.jsonl")
        for stop in (101, 102):
            assert recover(binary, root, base/str(stop), [header, *events], stop) == expected
