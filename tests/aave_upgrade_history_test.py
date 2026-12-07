"""FR-POS-12/К2. Исполненный Ethereum payload и две официальные записи адресной книги Aave."""
import argparse
import gzip
import hashlib
import json
import math
import sqlite3
import subprocess
import tempfile
from pathlib import Path
import re
import sys

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tools"))
from aave_source import IMPL_SLOT, KNOWN, POOL, PROVIDER, USDC
from aave_events import market_events
from protocol_snapshot import Rpc, address
from protocol_oracle_history import calldata, words


PT = "0x62c6e813b9589c3631ba0cdb013acdb8544038b7"
# Публичный держатель aToken из списка Blockscout, без привязки к личности.
ACCOUNT = "0x7460339c10cf19df91f2fb9138f4be69fff85155"
ATOKEN = "0x38c503a438185cde29b5cf4dc1442fd6f074f1cc"
DEBT_TOKEN = "0x72e95b8931767c79ba4eee721354d6e99a61d004"
SNAPSHOT_SHA256 = "adbbaed3b25ae29aefac74b9eb67dfd3a3dfbfd57f79464b6e0731ee56465555"


def position_history(binary=None, rpc=None, event_rpc=None):
    """FR-POS-12/К1, К2. Нормализованные снимки Blast и независимые eth_call dRPC/MEV Blocker."""
    data = (ROOT / "data/protocol_aave/position-26392157-166-v1.jsonl").read_text(encoding="utf-8")
    assert hashlib.sha256(data.encode()).hexdigest() == SNAPSHOT_SHA256
    entries = [json.loads(line) for line in data.splitlines()]
    snapshots = [e["snapshot"] for e in entries]
    event_data = (ROOT / "data/protocol_aave/events-26392157-166-v1.jsonl").read_bytes()
    assert hashlib.sha256(event_data).hexdigest() == "79f04a2dc74eac7274d90a569b2340b8a3665dd09de82645e08a13498287c414"
    event_rows = [json.loads(line) for line in event_data.splitlines()]
    assert sum(len(item["logs"]) for item in event_rows) == 22
    expected_delivery = []
    for row, events in zip(snapshots, event_rows, strict=True):
        assert (row["number"], row["hash"]) == (events["number"], events["hash"])
        if event_rpc:
            pin = dict(blockHash=row["hash"], requireCanonical=True)
            def call(to, selector, *args):
                return address(words(event_rpc.read("eth_call", [dict(to=to, data=calldata(selector, *args)), pin]), 1)[0])
            oracle = call(PROVIDER, "fca513a8")
            sources = [oracle, call(oracle, "92bf2be0", int(PT, 16)), ATOKEN, DEBT_TOKEN]
            assert market_events(event_rpc, dict(row, event_sources=sources), PT, USDC, POOL, PROVIDER) == events["logs"]
        row["logs"] = events["logs"]
        expected_delivery.extend((row["hash"], "log", log["index"], log["address"], log["topic"]) for log in row["logs"])
        expected_delivery.append((row["hash"], "end_block", None, None, None))
    assert [r["number"] for r in snapshots] == list(range(26392157,26392167))
    references = []
    for i,(r, entry) in enumerate(zip(snapshots, entries, strict=True)):
        if i: assert snapshots[i-1]["hash"] == r["parent"]
        assert KNOWN[r["revision"]] == r["implementation"] and r["revision"] == (11 if i<5 else 12)
        raw = entry["reference"]
        if rpc:
            pin = dict(blockHash=r["hash"], requireCanonical=True)
            for key, addr, sig in (("balanceOf_aToken",ATOKEN,"70a08231"),
                                   ("balanceOf_variableDebtUSDC",DEBT_TOKEN,"70a08231"),
                                   ("getUserAccountData",POOL,"bf92857c")):
                assert rpc.read("eth_call",[dict(to=addr,data="0x"+sig+ACCOUNT[2:].zfill(64)),pin]) == raw[key]
        ref = (words(raw["balanceOf_aToken"],1)[0],words(raw["balanceOf_variableDebtUSDC"],1)[0],
               *words(raw["getUserAccountData"],6))
        assert ref[:4] == (r["collateral"],r["debt"],r["account_collateral"],r["account_debt"])
        references.append(ref)

    if binary:
        with tempfile.TemporaryDirectory() as tmp:
            folder = Path(tmp)
            records = [json.dumps(r,sort_keys=True,separators=(",",":")) for r in snapshots]
            digest = hashlib.sha256("".join(r+"\n" for r in records).encode()).hexdigest()
            with sqlite3.connect(folder/"archive.sqlite") as db:
                db.execute("CREATE TABLE aave_meta(name TEXT PRIMARY KEY,value TEXT NOT NULL)")
                db.execute("CREATE TABLE aave_blocks(number INTEGER PRIMARY KEY,snapshot TEXT NOT NULL)")
                db.executemany("INSERT INTO aave_meta VALUES (?,?)",
                               (("market",PT),("chain_id","1"),("version","position-and-logs-26392157-166-v1"),("sha256",digest)))
                db.executemany("INSERT INTO aave_blocks VALUES (?,?)",zip(range(26392157,26392167),records,strict=True))
            cfg = folder/"live.conf"
            cfg.write_text(f"mode=live\nmarket=aave-v3:{PT}\naccount={ACCOUNT}\nrecording=archive.sqlite\n"
                           "rpc=https://example.invalid\njournal=run.gz\n", encoding="utf-8")
            out = subprocess.run([str(Path(binary).resolve()),"--config",cfg],cwd=folder,check=True,
                                 capture_output=True,text=True,timeout=30)
            with gzip.open(folder/"run.gz","rt",encoding="utf-8") as stream:
                events = [row for row in map(json.loads,stream) if row["type"]=="event"]
            assert [(e["block"]["hash"], e["kind"], e["log_index"], e.get("log_address"), e.get("log_topic"))
                    for e in events] == expected_delivery
            for row, r, ref in zip([e for e in events if e["kind"] == "end_block"],snapshots,references,strict=True):
                collateral,debt,cv,dv,_,lt,_,hf = ref
                assert row["block"]["hash"]==r["hash"] and row["block"]["number"]==r["number"]
                assert int(row["position"]["collateral_pt"])==collateral and int(row["position"]["debt_usdc"])==debt
                assert abs(row["observed_risk"]["ltv"]-dv/cv)<=math.ulp(dv/cv)
                assert abs(row["observed_risk"]["health_factor"]-hf/10**18)<=math.ulp(hf/10**18)
                assert f"LT_bps={lt}" in row["reason"]
            warnings = [r for r in events if "ревизия 11" in r["reason"] and "ревизия 12" in r["reason"]]
            assert [r["block"]["number"] for r in warnings]==[26392162]
            assert sum("ревизия 11" in s and "ревизия 12" in s for s in out.stdout.splitlines())==1
    print("Aave v1: проверены 10 состояний позиции и переход 11→12 на 26392162.")


def inspect_paper_markets(url, tag):
    """Наличие PT до погашения для внешнего Aave paper, FR-MODE-02/FR-POS-05."""
    rpc = Rpc(url)
    assert int(rpc.read("eth_chainId", []),16)==1
    head = rpc.read("eth_getBlockByNumber",[tag,False])
    pin = dict(blockHash=head["hash"], requireCanonical=True)
    def call(address,selector):
        return ("eth_call",[dict(to=address,data=selector),pin])
    raw = bytes.fromhex(rpc.read(*call(POOL,"0xd1946dbc"))[2:])  # getReservesList()
    assert len(raw)>=64 and int.from_bytes(raw[:32],"big")==32
    count = int.from_bytes(raw[32:64],"big")
    assert len(raw)==(2+count)*32
    reserves = ["0x"+raw[i+12:i+32].hex() for i in range(64,len(raw),32)]
    pts = []
    for i in range(0,count,6):
        group=reserves[i:i+6]
        values=rpc.batch([call(a,"0x95d89b41") for a in group])  # symbol()
        for address, encoded in zip(group,values,strict=True):
            text=bytes.fromhex(encoded[2:])
            if len(text)>32:
                assert int.from_bytes(text[:32],"big")==32
                size=int.from_bytes(text[32:64],"big")
                assert len(text)>=64+size
                text=text[64:64+size]
            symbol=text.rstrip(b"\\0").decode()
            if symbol.upper().startswith("PT-"):
                pts.append((address,symbol))
    now=int(head["timestamp"],16)
    results=[]
    for i in range(0,len(pts),6):
        group=pts[i:i+6]
        expiry=rpc.batch([call(a,"0xe184c9be") for a,_ in group])  # expiry()
        for (address,symbol), end in zip(group,expiry,strict=True):
            results.append(dict(address=address,symbol=symbol,expiry=words(end,1)[0]))
    return dict(network="ethereum",pool=POOL,block=int(head["number"],16),hash=head["hash"],
                timestamp=now,reserve_count=count,pt_reserves=results,
                unexpired=sum(r["expiry"]>now for r in results))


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
    parser.add_argument("--binary", help="штатный CLI для проверки архивной позиции в режиме live")
    parser.add_argument("--position-rpc", help="повторить 30 независимых eth_call через архивный узел")
    parser.add_argument("--event-rpc", help="повторить чтение всех логов десяти блоков Aave")
    parser.add_argument("--paper-markets-rpc",help="узел для сверки сроков PT в Aave Ethereum Core")
    parser.add_argument("--block",default="latest",help="блок проверки сроков PT, hex либо latest")
    options = parser.parse_args()
    if options.paper_markets_rpc:
        print(json.dumps(inspect_paper_markets(options.paper_markets_rpc,options.block),
                         ensure_ascii=False,sort_keys=True))
    position_history(options.binary, Rpc(options.position_rpc) if options.position_rpc else None,
                     Rpc(options.event_rpc) if options.event_rpc else None)
    event = recorded()
    print("Verified recorded Ethereum payload 481, height",event["blockNumber"],"hash",event["blockHash"],"log",event["logIndex"])
    if options.rpc:
        archive(options.rpc,event)
