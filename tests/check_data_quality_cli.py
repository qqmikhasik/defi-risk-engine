"""FR-DATA-07/К1. Распознавание четырёх сбоев источника и решения штатного paper CLI."""
import gzip
import json
import os
from pathlib import Path
import shlex
import subprocess
import sys
import tempfile

from check_network_cli import MARKET, observation
from network_stream_test import FakeNode, header
from market_stream import (BlockStream, Header, SYNTHETIC_PAPER_SOURCE, records_from_stdin,
                           reply_to_stdout, wire_event)
from protocol_snapshot import ZERO


def scenario(issue):
    first = header(100, 0, 0)
    primary, reserve = FakeNode([first]), FakeNode([first])

    def read(node, market, account, number):
        h = Header.from_response(node.blocks[number])
        return dict(observation(h), block_hash=h.hash, oracle="0x" + "02" * 20)

    stream = BlockStream([primary, reserve], MARKET, ZERO, read_snapshot=read)
    yield stream.initial
    for node in (primary, reserve):
        node.blocks[101] = header(101, 0, 0)
    yield stream.next()
    if issue == "stale_data":
        for node in (primary, reserve):
            node.blocks.update({n: header(n, 0, 0) for n in (102, 103, 104)})
    elif issue == "lagging_node":
        reserve.blocks[102] = header(102, 0, 0)
    elif issue == "node_disagreement":
        primary.blocks[102] = header(102, 0, 0)
        reserve.blocks[102] = header(102, 1, 0)
    elif issue == "reorganization":
        for node in (primary, reserve):
            node.blocks.update({101: header(101, 1, 0), 102: header(102, 1, 1)})
    failure = stream.next()
    assert failure.issue == issue, (failure, issue)
    yield failure
    if issue == "node_disagreement":
        reserve.blocks[102] = primary.blocks[102]
    while True:
        event = stream.next()
        yield event
        if event.kind == "recovered":
            return


def serve():
    events = iter(scenario(os.environ["DRE_DATA_ISSUE"]))
    for request in records_from_stdin():
        if request[0] == "META":
            response = ["META", SYNTHETIC_PAPER_SOURCE, "-"]
        elif request[0] in ("INIT", "NEXT"):
            event = next(events, None)
            response = wire_event(event) if event else ["EOF"]
        elif request[0] == "QUOTE":
            response = ["QUOTE", request[3], "-", "0"]
        elif request[0] == "ACCEPT":
            response = ["ACCEPTED"]
        else:
            raise AssertionError(request)
        reply_to_stdout(response)


def check(binary):
    with tempfile.TemporaryDirectory() as tmp:
        directory = Path(tmp)
        wrapper = directory / "python3"
        wrapper.write_text("#!/bin/sh\nexec " + shlex.quote(sys.executable) + " -B " +
                           shlex.quote(str(Path(__file__).resolve())) + " --fixture\n")
        wrapper.chmod(0o755)
        for issue in ("stale_data", "lagging_node", "node_disagreement", "reorganization"):
            journal = directory / f"{issue}.jsonl.gz"
            config = directory / f"{issue}.conf"
            config.write_text(f"mode=paper-trading\nmarket={MARKET}\ncapital=0.001\ntarget=.5\n"
                              f"depeg=.1\nrpc=http://fixture.invalid\njournal={journal}\n")
            result = subprocess.run([binary, "--config", str(config)], cwd=directory, timeout=20,
                                    env={**os.environ, "PATH": str(directory)+os.pathsep+os.environ["PATH"],
                                         "DRE_DATA_ISSUE": issue}, capture_output=True, text=True)
            assert result.returncode == 0, (issue, result.stderr)
            with gzip.open(journal, "rt", encoding="utf-8") as source:
                _, healthy, failure, *rest = map(json.loads, source)
            assert healthy["decision"]["action"] == "hold"
            assert failure["issue"] == issue and failure["decision"] is None and failure["reason"]
            assert failure["reason"] in result.stdout, (issue, failure, result.stdout)
            assert all(row["decision"] is None for row in rest[:-1]), rest
            assert rest[-1]["kind"] == "recovered" and rest[-1]["decision"]["action"] == "hold", rest[-1]
            if issue == "reorganization":
                assert healthy["sequence"] in failure["invalidated"], failure
            print(issue, failure["reason"], "→", rest[-1]["decision"]["action"])


if __name__ == "__main__":
    if sys.argv[1:] == ["--fixture"]:
        serve()
    else:
        check(str(Path(sys.argv[1]).resolve()))
