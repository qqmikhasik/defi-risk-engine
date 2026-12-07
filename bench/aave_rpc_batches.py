"""FR-DATA-01/06. Сравнение числа HTTP POST и решений двух бинарников на одинаковых блоках mainnet."""
import argparse
import io
import json
from pathlib import Path
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[1]
sys.path[:0] = [str(ROOT / "tests"), str(ROOT / "tools")]
from check_aave_paper_archive import Handler
from check_aave_resume import TwoBlocks, exercise


class CountRequests(Handler):
    def do_POST(self):
        raw = self.rfile.read(int(self.headers["Content-Length"]))
        data = json.loads(raw)
        group = data if isinstance(data, list) else [data]
        self.server.envelopes.append([r["method"] for r in group])
        original = self.rfile
        try:
            self.rfile = io.BytesIO(raw)
            super().do_POST()
        finally:
            self.rfile = original


def measure(binary):
    envelopes = []

    def node_factory(rpc):
        node = TwoBlocks(rpc)
        node.RequestHandlerClass = CountRequests
        node.envelopes = envelopes
        return node

    with tempfile.TemporaryDirectory() as work:
        result = exercise(binary.resolve(), Path(work), False, node_factory=node_factory)
    return result, dict(http_posts=len(envelopes), rpc_calls=sum(map(len, envelopes)),
                        batches=sum(len(row) > 1 for row in envelopes),
                        largest_batch=max(map(len, envelopes)))


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("baseline", type=Path)
    parser.add_argument("candidate", type=Path)
    args = parser.parse_args()
    before, baseline = measure(args.baseline)
    after, candidate = measure(args.candidate)
    assert before == after, "Изменились журнал или итоговый отчёт"
    assert candidate["http_posts"] < baseline["http_posts"]
    assert candidate["rpc_calls"] == baseline["rpc_calls"]
    print(json.dumps({"baseline": baseline, "candidate": candidate}, ensure_ascii=False))
