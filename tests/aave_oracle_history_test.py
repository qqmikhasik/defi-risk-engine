"""FR-RISK-01/02/04. Сверка рабочего источника и 100 цен линейного адаптера Aave."""
import hashlib
import json
from pathlib import Path
import sys
import unittest

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tools"))
from aave_source import read_position, linear_price
from aave_oracle_history import ADAPTER, AGGREGATOR, ORACLE, PROXY, PT, STABLE, START, STEP


def verified_file(name, digest):
    data = (ROOT / "data/protocol_aave" / name).read_bytes()
    if hashlib.sha256(data).hexdigest() != digest:
        raise ValueError(f"Не совпадает SHA-256 {name}")
    return data


class AaveOracleTest(unittest.TestCase):
    def test_hundred_prices(self):
        raw = verified_file("pt-susde-july-oracle-v1.jsonl",
                            "7603de09826daa3dd86c8740f4a6d9b9040eb13b0aaa87546917e79a198b451b")
        rows = [json.loads(line) for line in raw.splitlines()]
        self.assertEqual([r["block"] for r in rows], list(range(START, START + STEP * 100, STEP)))
        self.assertEqual(len({r["hash"] for r in rows}), 100)
        self.assertTrue(any(r["timestamp"] < r["maturity"] for r in rows))
        self.assertTrue(any(r["timestamp"] >= r["maturity"] for r in rows))
        for r in rows:
            chain = [r[k] for k in ("price_oracle", "adapter", "stable", "chainlink_proxy", "chainlink_aggregator", "pt")]
            self.assertEqual(chain, [ORACLE, ADAPTER, STABLE, PROXY, AGGREGATOR, PT])
            price = linear_price(r["stable_price"], int(r["rate_wad"]), r["maturity"], r["timestamp"])
            self.assertEqual([r["adapter_price"], r["pool_price"], r["reference_price"]], [price] * 3)

    def test_working_source_rejects_wrong_price_and_adapter(self):
        archive = json.loads(verified_file("oracle-source-22900000.json",
            "7ead07070889b009c64f2c1074b11e2eab05f68255ab777ffbbd20e701c2a1e8"))
        header = archive["header"]
        pin = dict(blockHash=header["hash"], requireCanonical=True)
        answers = {}
        for method, params, result in archive["responses"]:
            if method == "eth_getLogs":
                if "blockHash" in params[0]:
                    self.assertEqual(params[0]["blockHash"], header["hash"])
                else:
                    self.assertEqual(params[0]["fromBlock"], params[0]["toBlock"])
                    self.assertLessEqual(int(params[0]["fromBlock"], 16), int(header["number"], 16))
            else:
                self.assertEqual(params[-1], pin)
            answers[method, json.dumps(params, sort_keys=True)] = result

        class Replay:
            def read(self, method, params):
                return answers[method, json.dumps(params, sort_keys=True)]

        def run():
            return read_position(Replay(), header, PT, archive["account"])

        row = run()
        self.assertEqual([row[k] for k in ("price_oracle", "adapter", "stable", "chainlink_proxy", "chainlink_aggregator")],
                         [ORACLE, ADAPTER, STABLE, PROXY, AGGREGATOR])
        self.assertEqual(row["pt_price"], linear_price(row["stable_price"], row["discount_rate_wad"],
                                                      row["maturity"], row["timestamp"]))
        self.assertEqual((row["collateral"], row["debt"]), (0, 0))
        self.assertFalse(row["stale_oracle_feed"])
        # Меняем только updatedAt реального ответа USDT/USD. DeltaC этого ConfigSet равна суткам.
        key = ("eth_call", json.dumps([dict(to=PROXY, data="0xfeaf968c"), pin], sort_keys=True))
        original_round = answers[key]
        for age, expected in ((86_400, False), (86_401, True)):
            answers[key] = original_round[:194] + f"{row['timestamp']-age:064x}" + original_round[258:]
            check = run()
            self.assertEqual(check["stale_oracle_feed"], expected)
            self.assertEqual(check["pt_price"], row["pt_price"])
        answers[key] = original_round
        for selector, replacement, reason in (("b3596f07", row["pt_price"] + 1, "по формуле"),
                                               ("92bf2be0", 1, "Неизвестный оракул")):
            data = "0x" + selector + PT[2:].zfill(64)
            key = ("eth_call", json.dumps([dict(to=ORACLE, data=data), pin], sort_keys=True))
            original = answers[key]
            answers[key] = f"0x{replacement:064x}"
            with self.assertRaisesRegex(ValueError, reason):
                run()
            answers[key] = original


if __name__ == "__main__":
    unittest.main()
