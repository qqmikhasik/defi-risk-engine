"""FR-POS-12/К2. Исполненный Ethereum payload и две официальные записи адресной книги Aave."""
import argparse
import json
from pathlib import Path
import re
import sys

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tools"))
from aave_source import IMPL_SLOT, KNOWN, POOL
from protocol_snapshot import Rpc


def recorded():
    data = json.loads((ROOT / "data/protocol_aave/upgrade_481.json").read_text(encoding="utf-8"))
    log, execution, payload = data["payload_executed"], data["governance_event"], data["payload"]
    assert data["pool"] == POOL and payload["chainId"] == execution["txInfo"]["chainId"] == 1
    assert log["eventName"] == "PayloadExecuted" and not log["removed"]
    assert log["topics"] == ["0xda6084bb0aa902a7f6da10ba185d4aa129414651c90772417eff02a52112af2a"]
    assert payload["state"] == 3 and payload["id"] == log["args"]["payloadId"] == int(log["data"],16) == 481
    assert log["address"] == payload["payloadsController"].lower()
    assert log["transactionHash"] == execution["txInfo"]["hash"]
    assert log["blockNumber"] == "26392162" and log["logIndex"] == 955
    assert int(log["blockTimestamp"]) == execution["timestamp"] == payload["executedAt"]
    assert all(action["signature"] == "execute()" for action in payload["actions"])
    for record in data["address_book_records"]:
        address = re.fullmatch(r"address internal constant POOL_IMPL = (0x[\da-fA-F]{40});",record["source_line"])
        assert address and address[1].lower() == KNOWN[record["revision"]]
    return log


def archive(url, event):
    rpc = Rpc(url)
    assert int(rpc.read("eth_chainId",[]),16) == 1
    receipt = rpc.read("eth_getTransactionReceipt",[event["transactionHash"]])
    assert receipt["blockHash"] == event["blockHash"] and int(receipt["status"],16) == 1
    actual, = [log for log in receipt["logs"] if int(log["logIndex"],16) == event["logIndex"]]
    assert (actual["address"].lower(), actual["data"], actual["topics"]) == (event["address"],event["data"],event["topics"])
    current = rpc.read("eth_getBlockByHash",[event["blockHash"],False])
    before = rpc.read("eth_getBlockByHash",[current["parentHash"],False])
    assert int(current["number"],16) == int(event["blockNumber"]) == int(before["number"],16)+1
    for block, revision in ((before,11),(current,12)):
        pin = dict(blockHash=block["hash"],requireCanonical=True)
        slot = rpc.read("eth_getStorageAt",[POOL,IMPL_SLOT,pin])
        result = rpc.read("eth_call",[{"to":POOL,"data":"0x0148170e"},pin])
        assert int(result,16) == revision and int(slot,16) == int(KNOWN[revision],16)
        print(block["number"],block["hash"],revision,KNOWN[revision])


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--rpc", help="архивный узел Ethereum для чтения двух реализаций")
    options = parser.parse_args()
    event = recorded()
    print("Verified recorded Ethereum payload 481, height",event["blockNumber"],"hash",event["blockHash"],"log",event["logIndex"])
    if options.rpc:
        archive(options.rpc,event)
