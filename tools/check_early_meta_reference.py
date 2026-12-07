"""FR-RISK-01/02/04. Повтор прямых чтений MetaOracle на закреплённых исторических блоках."""
import argparse
import json
from pathlib import Path

from market_stream import READ_PENDLE_STATE
from protocol_oracle_history import words
from protocol_snapshot import Rpc, address

DATA = Path(__file__).resolve().parents[1] / "data/protocol_morpho/early-meta-2026-v1.jsonl"


def verify(rpc, record):
    row, ref, inputs = record["snapshot"], record["reference"], record["backup_inputs"]
    number = row["block_number"]
    header = rpc.read("eth_getBlockByNumber", [hex(number), False])
    if header["hash"] != ref["hash"] or int(header["number"], 16) != number:
        raise ValueError(f"Изменилась каноническая цепь на блоке {number}")
    pin = dict(blockHash=header["hash"], requireCanonical=True)

    def query(target, calldata, size=1):
        return words(rpc.read("eth_call", [dict(to=target, data=calldata), pin]), size)

    root = row["oracle"]
    primary = address(query(root, "0xbd8f238e")[0])
    backup = address(query(root, "0x836efd31")[0])
    active = address(query(root, "0x2289445e")[0])
    twap = address(query(primary, "0xf50a4718")[0])
    assert (primary, backup, active, twap) == (row["meta_primary"], row["meta_backup"], ref["active"], row["base_feed"])
    assert address(query(backup, "0xf50a4718")[0]) == twap
    usde = address(query(backup, "0xdc53858c")[0])
    usdc = address(query(backup, "0x56095e11")[0])
    assert (usde, usdc) == (row["meta_usde_feed"], row["meta_usdc_feed"])
    assert address(query(twap, "0x80f55605")[0]) == row["pendle_market"]
    for selector, field in (("0xa035b1fe", "price"), ("0x362a07ae", "primary"), ("0xad891006", "backup"),
                            ("0xd94ad837", "threshold"), ("0x498e8b6e", "challenge"), ("0xd83ed440", "heal")):
        assert query(root, selector)[0] == int(ref[field]), (number, field)
    assert query(row["pendle_market"], READ_PENDLE_STATE, 9)[-1] == int(ref["rate"])
    assert query(backup, "0xce4b5bbe")[0] == int(inputs["scale"])
    for token, name in ((usde, "usde"), (usdc, "usdc")):
        assert query(token, "0xfeaf968c", 5)[1] == int(inputs[name]), (number, name)
    print(f"{number} {header['hash']} цены, цепочки и параметры совпали", flush=True)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--rpc", required=True, help="Доступный архивный RPC Ethereum с EIP-1898")
    parser.add_argument("--block", type=int, action="append", help="Проверить выбранный блок набора")
    args = parser.parse_args()
    heights = set(args.block or range(24_100_000, 24_300_000, 2_000))
    records = {r["snapshot"]["block_number"]: r for r in map(json.loads, DATA.read_bytes().splitlines())}
    if missing := heights.difference(records):
        parser.error(f"Высоты отсутствуют в архиве: {sorted(missing)}")
    rpc = Rpc(args.rpc)
    for number in sorted(heights):
        verify(rpc, records[number])
