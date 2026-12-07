"""FR-MODE-08. Восстановление нативного Morpho paper по архивным чтениям Ethereum."""
import gzip
import json
import os
from pathlib import Path
import signal
import subprocess
import sys
import tempfile
import threading
from types import SimpleNamespace
from collections import deque
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from check_morpho_twap_paper import Archive, GAS_HEIGHT, MARKET_ID

from market_stream import Delivery, Header, OBSERVATION_FIELDS, TWAP_FIELDS, wire_event
from network_checkpoint import NetworkCheckpoint


def recover_legacy_cursor(binary, directory):
    # Строим SQLite прежним классом, взяв кадры и хвост доставки из опубликованной записи.
    original = Path(__file__).resolve().parents[1] / "data/protocol_morpho/paper-26578486-v1"
    rows = [json.loads(line) for line in (original/"delivery.jsonl").read_bytes().splitlines()][1:-1]
    expected = [json.loads(line) for line in gzip.decompress((original/"journal.jsonl.gz").read_bytes()).splitlines()]
    paused = next(i for i, frame in enumerate(rows) if frame[1][:2] == ["EVENT","interrupted"])
    next_frame = rows[paused+1]
    assert next_frame[1][1]=="end_block" and next_frame[1][2]=="26578525"

    def decode(row):
        block = Header(int(row[2]),row[3],row[4],int(row[5]))
        names = zip((*OBSERVATION_FIELDS, *TWAP_FIELDS),(*row[13:40],*row[41:48]))
        observation = {key:value for key,value in names if value!="-"} if row[13]!="-" else None
        return Delivery(row[1],block,issue=row[6],observation=observation,
                        parent_timestamp=int(row[9]) if row[9]!="-" else None)

    pending = decode(next_frame[1])
    assert wire_event(pending)==next_frame[1]
    batches = []
    for frame in rows[:paused+1]:
        if frame[0][0] in ("NEXT","INIT"):
            batches.append([])
        batches[-1].append(frame)
    output=directory/"old.jsonl"
    checkpoint=NetworkCheckpoint(directory/"old.gz.source.sqlite")
    market=expected[0]["settings"]["market"]
    try:
        checkpoint.identity(["INIT","paper-trading",market,"-"],None,output)
        stream=SimpleNamespace(source=0,paused=None,unknown_ancestor=False,quotes={},queued=deque())
        for batch in batches:
            row=batch[0][1]
            if row[1]=="interrupted":
                stream.paused=row[6]
                stream.astate=pending
                stream.queued=deque([pending])
            else:
                stream.astate=decode(row)
            checkpoint.commit(stream,batch)
    finally:
        checkpoint.close()

    polling=threading.Event()
    release=threading.Event()
    class PauseAtHead(BaseHTTPRequestHandler):
        def log_message(self,*_):
            pass
        def do_POST(self):
            request=json.loads(self.rfile.read(int(self.headers["Content-Length"])))
            assert request["method"]=="eth_getBlockByNumber" and request["params"]==["latest",False]
            polling.set()
            release.wait(10)
    with ThreadingHTTPServer(("127.0.0.1",0),PauseAtHead) as node:
        thread=threading.Thread(target=node.serve_forever)
        thread.start()
        config=directory/"old.conf"
        config.write_text(f"mode=paper-trading\nmarket={market}\ncapital=100\ntarget=.5\ndepeg=.05\n"
                          f"rpc=http://127.0.0.1:{node.server_port}\nrecording=old.jsonl\njournal=old.gz\n")
        try:
            with subprocess.Popen([binary,"--config",config],cwd=directory,stdout=subprocess.DEVNULL,
                                  stderr=subprocess.PIPE) as runner:
                try:
                    assert polling.wait(15),runner.poll()
                    runner.send_signal(signal.SIGINT)
                    _,errors=runner.communicate(timeout=10)
                    assert runner.returncode==0,errors
                finally:
                    if runner.poll() is None: runner.kill();runner.wait()
        finally:
            release.set();node.shutdown();thread.join()
    restored=[json.loads(line) for line in gzip.decompress((directory/"old.gz").read_bytes()).splitlines()]
    assert len(restored)==41 and restored[-1]["block"]["number"]==26578525
    assert restored[-1]["status"]==expected[40]["status"]=="paused"
    assert restored[-1]["position"]==expected[40]["position"] and restored[-1]["decision"] is None
    rebuilt=list(map(json.loads,output.read_bytes().splitlines()))
    assert rebuilt[0]=={"schema":1} and rebuilt[-2]==next_frame


def main():
    binary = Path(sys.argv[1]).resolve()
    with tempfile.TemporaryDirectory() as tmp:
        directory = Path(tmp)
        recover_legacy_cursor(binary, directory)
        config = directory / "run.conf"
        with Archive(GAS_HEIGHT, [], None) as node:
            thread = threading.Thread(target=node.serve_forever)
            thread.start()
            try:
                config.write_text(f"mode=paper-trading\nmarket={MARKET_ID}\ncapital=10000\ntarget=.6\n"
                                  f"rpc=http://127.0.0.1:{node.server_port}\nrecording=paper.jsonl\njournal=paper.gz\n")
                for stop in (signal.SIGKILL, signal.SIGINT):
                    node.waiting.clear()
                    before = node.polls
                    with subprocess.Popen([binary, "--config", config], cwd=directory, stdout=subprocess.PIPE,
                                          stderr=subprocess.PIPE) as runner:
                        try:
                            assert node.waiting.wait(15), (runner.poll(),node.errors)
                            assert node.polls > before
                            os.kill(runner.pid,stop)
                            stdout,stderr=runner.communicate(timeout=10)
                        finally:
                            if runner.poll() is None:
                                runner.kill();runner.wait()
                        assert runner.returncode == (-signal.SIGKILL if stop == signal.SIGKILL else 0), (stdout,stderr)
                    stream = directory / "paper.jsonl"
                    if stop == signal.SIGKILL:
                        prefix = stream.read_bytes()
                        initial = gzip.decompress((directory/"paper.gz").read_bytes())
                        assert (directory/"paper.gz.source.sqlite").exists()
                        with stream.open("ab") as damaged:
                            damaged.write(b'{"partial":')
                    else:
                        assert stream.read_bytes().startswith(prefix) and b'{"partial":' not in stream.read_bytes()
                        assert [p for p in directory.glob("*.damaged") if p.read_bytes()==prefix+b'{"partial":']
                        assert not (directory/"paper.gz.source.sqlite").exists()
                        assert not (directory/"paper.gz.checkpoint.sqlite").exists()
                        assert gzip.decompress((directory/"paper.gz").read_bytes()) == initial
            finally:
                node.shutdown()
                thread.join()
        config.write_text(f"mode=backtest\nmarket={MARKET_ID}\ncapital=10000\ntarget=.6\n"
                          "recording=paper.jsonl\njournal=replay.gz\n")
        subprocess.run([binary, "--config", config], cwd=directory, check=True,
                       capture_output=True, timeout=10)
        replay = json.loads(gzip.decompress((directory/"replay.gz").read_bytes()).splitlines()[0])
        assert replay["initial_position"] == json.loads(initial.splitlines()[0])["initial_position"]
        assert replay["opening_costs"] == json.loads(initial.splitlines()[0])["opening_costs"]

if __name__ == "__main__":
    main()
