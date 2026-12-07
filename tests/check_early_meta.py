"""FR-RISK-01…04. Цены двух источников MetaOracle и поведение CLI при смене источника."""
import gzip
import hashlib
import json
from pathlib import Path
import signal
import subprocess
import sys
import tempfile
import threading

from check_network_cli import EthereumFixture

DATA = Path(__file__).resolve().parents[1] / "data/protocol_morpho"
MARKET = "0xd174bb7b8dd6ef16b116753b56679932ee13382b94f81bf66a2b37962cb41f56"
CHAIN = {
    "oracle": "0xfafb71f2fe9a4330c34a192812f36d8d6f07f095",
    "meta_primary": "0x8d6262e99d11e982b361a117ac16fd7c97939c5e",
    "meta_backup": "0xec3679d32199b370c4f5bdf34152342b05cbc35c",
    "base_feed": "0x0a57f848222de1665090f8231d4638b8eeec3e9c",
    "pendle_market": "0xed81f8ba2941c3979de2265c295748a6b6956567",
    "meta_usde_feed": "0xa569d910839ae8865da8f8e70fffb0cba869f961",
    "meta_usdc_feed": "0x8fffffd4afb6115b954bd326cbe7b4ba576818f6",
}


def verify_prices(probe):
    raw = (DATA / "early-meta-2026-v1.jsonl").read_bytes()
    assert hashlib.sha256(raw).hexdigest() == "55a330cedf6222af35cb94870b0b82dea27c4fbc901f54660644b4ba2cde2dc0"
    rows = [json.loads(line) for line in raw.splitlines()]
    heights = range(24_100_000, 24_300_000, 2_000)
    assert [r["snapshot"]["block_number"] for r in rows] == list(heights)
    assert len({r["reference"]["hash"] for r in rows}) == len(heights)
    for record in rows:
        row, expected, feeds = record["snapshot"], record["reference"], record["backup_inputs"]
        assert row["market_id"] == MARKET and row["block_hash"] == expected["hash"]
        assert all(row[field] == address for field, address in CHAIN.items())
        assert row["meta_active"] == expected["active"] == CHAIN["meta_primary"]
        assert row["meta_threshold_wad"] == expected["threshold"] == "7500000000000000"
        assert row["meta_challenge_seconds"] == expected["challenge"] == 28_800
        assert row["meta_healing_seconds"] == expected["heal"] == 86_400
        assert row["log_implied_rate_wad"] == expected["rate"]
        assert row["twap_seconds"] == 900
        fields = ("twap_cumulative_before", "twap_cumulative_now", "twap_seconds", "timestamp",
                  "expiry", "twap_sy_index", "twap_py_index", "twap_index_cached")
        # Масштаб 1 возвращает цену PT в учётном активе до масштабирования Morpho.
        command = [probe, "oracle", *(str(row[k]) for k in fields), "1"]
        pt = int(subprocess.check_output(command, text=True))
        primary = pt * int(row["twap_scale"])
        backup = pt * int(feeds["scale"]) * int(feeds["usde"]) // int(feeds["usdc"])
        assert str(primary) == row["oracle_price"] == expected["primary"] == expected["price"], row["block_number"]
        assert str(backup) == row["reserve_price"] == expected["backup"], row["block_number"]
    return next(r for r in rows if r["snapshot"]["block_number"] == 24_200_000)


class ArchiveNode(EthereumFixture):
    def __init__(self, record, scenario):
        super().__init__()
        self.row = record["snapshot"]
        self.scenario = scenario
        raw = (DATA / "early-meta-source-24200000.json.gz").read_bytes()
        assert hashlib.sha256(raw).hexdigest() == "7566ab2b5ea538ae894e69760dd300e210aa08f239a3e23f4f8340fb4676b974"
        self.answers = {(m, json.dumps(p, sort_keys=True)): v for m, p, v in json.loads(gzip.decompress(raw))}
        # На том же блоке дополнительно записаны вызовы SY и цен газа для оценки выхода.
        costs = (DATA / "paper-rpc-24200000.json.gz").read_bytes()
        assert hashlib.sha256(costs).hexdigest() == "271d7528d0499e88054d00810b48d9573ec5340ba6be6b010caa566cbad384d7"
        for key, value in json.loads(gzip.decompress(costs)).items():
            method, params = json.loads(key)
            self.answers.setdefault((method, json.dumps(params, sort_keys=True)), value)
        self.missing = []

    def response(self, method, params):
        if method == "eth_getBlockByNumber" and params == ["latest", False]:
            self.head_polls += 1
            if self.head_polls >= 2:
                self.waiting_at_head.set()
            params = [hex(self.row["block_number"]), False]
        if self.scenario == "unknown" and method == "eth_getCode" and params[0] == CHAIN["meta_backup"]:
            return "0x6000"
        if self.scenario != "archive" and method == "eth_call" and params[0]["data"].startswith("0x93c52062"):
            # Контрольная позиция на том же рынке позволяет проверить цену залога в журнале.
            return "0x" + "".join(f"{word:064x}" for word in (0, 50_000_000_000, 10**18))
        if self.scenario == "backup" and method == "eth_call" and params[0]["to"] == CHAIN["oracle"]:
            # Контрольный сценарий: те же реальные входы обоих источников, выбран резервный.
            if params[0]["data"] == "0x2289445e":
                return f"0x{int(CHAIN['meta_backup'], 16):064x}"
            if params[0]["data"] == "0xa035b1fe":
                return f"0x{int(self.row['reserve_price']):064x}"
        key = (method, json.dumps(params, sort_keys=True))
        if key not in self.answers:
            self.missing.append(key)
            raise ValueError(f"В архиве отсутствует запрос {key}")
        return self.answers[key]


def verify_cli(binary, record, scenario):
    with tempfile.TemporaryDirectory() as temp, ArchiveNode(record, scenario) as node:
        directory = Path(temp)
        config = directory / "run.conf"
        journal = directory / "journal.gz"
        config.write_text(f"mode=live\nmarket={MARKET}\naccount={record['snapshot']['account']}\n"
                          f"rpc=http://127.0.0.1:{node.server_port}\njournal={journal}\n", encoding="utf-8")
        worker = threading.Thread(target=node.serve_forever, daemon=True)
        worker.start()
        try:
            with subprocess.Popen([binary, "--config", str(config)], cwd=directory, text=True,
                                  stdout=subprocess.PIPE, stderr=subprocess.PIPE) as process:
                try:
                    if scenario != "unknown":
                        assert node.waiting_at_head.wait(12), node.missing
                        process.send_signal(signal.SIGINT)
                    stdout, stderr = process.communicate(timeout=15)
                finally:
                    if process.poll() is None:
                        process.kill()
                        process.wait()
                assert not node.missing, node.missing
                if scenario == "unknown":
                    assert process.returncode != 0 and CHAIN["meta_backup"] in stderr, (stdout, stderr)
                    assert not journal.exists()
                else:
                    assert process.returncode == 0 and "implied rate Pendle" in stdout, (stdout, stderr)
                    with gzip.open(journal, "rt", encoding="utf-8") as source:
                        header = json.loads(source.readline())
                    assert header["start_block"]["hash"] == record["reference"]["hash"]
                    branch = "Резервный TWAP Pendle" if scenario == "backup" else "Основной TWAP Pendle"
                    assert branch in stdout, (stdout, stderr)
                    if scenario != "archive":
                        ref_price = int(record["reference"]["backup" if scenario == "backup" else "primary"])
                        assert int(header["initial_oracle_collateral_usdc"]) == ref_price // 10**18
                        assert int(header["initial_position"]["debt_usdc"]) > 0
        finally:
            node.shutdown()
            worker.join()


if __name__ == "__main__":
    record = verify_prices(str(Path(sys.argv[2]).resolve()))
    for scenario in ("archive", "primary", "backup", "unknown"):
        verify_cli(str(Path(sys.argv[1]).resolve()), record, scenario)
    print("100/100 основных и резервных цен; CLI принимает обе известные ветви и отклоняет неизвестную")
