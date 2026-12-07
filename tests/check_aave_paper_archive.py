"""FR-POS-04/05. Полный CLI paper на блоке реального атомарного открытия Aave."""
import argparse
from fractions import Fraction
import gzip
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import json
from pathlib import Path
import signal
import subprocess
import sys
import tempfile
import threading

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT/"tools"))
from aave_paper import ETH_USD, USDC_USD, GAS_BLOCK, GAS_TX, WAD, UNIT
from protocol_oracle_history import MARKET, PT, SY, calldata, words
from protocol_quotes import BALANCER, BAL_QUERIES, POOL_ID, ROUTER, SUSDE, USDC
from protocol_snapshot import Rpc

HEIGHT = 22470514
DATA = ROOT/"data/protocol_aave/opening-22470514.json.gz"


def identifier(method, params):
    return json.dumps([method, params], sort_keys=True, separators=(",",":"))


class Archive(ThreadingHTTPServer):
    def __init__(self, rpc):
        super().__init__(("127.0.0.1",0), Handler)
        self.rpc = Rpc(rpc) if rpc else None
        self.cache = {} if rpc else json.loads(gzip.decompress(DATA.read_bytes()))
        self.waiting, self.queries = threading.Event(), 0
        self.errors = []

    def read(self, method, params):
        if method == "eth_blockNumber":
            self.queries += 1
            if self.queries == 2:
                self.waiting.set()
            return hex(HEIGHT)
        if method == "eth_getBlockByNumber" and params == ["latest",False]:
            params = [hex(HEIGHT),False]
        if method not in ("eth_chainId","eth_getBlockByNumber","eth_getBlockByHash","eth_getCode",
                          "eth_getTransactionReceipt","eth_getLogs","eth_getStorageAt","eth_call"):
            raise ValueError("Метод вне публичного архива")
        key = identifier(method, params)
        if key in self.cache:
            return self.cache[key]
        if not self.rpc:
            raise ValueError("Нет публичного ответа для запроса " + key)
        raw = self.rpc.read(method, params)
        if method.startswith("eth_getBlockBy"):
            raw = {k:raw[k] for k in ("number","hash","timestamp","parentHash")}
        elif method == "eth_getTransactionReceipt":
            raw = {k:raw[k] for k in ("blockNumber","transactionHash","blockHash","gasUsed","effectiveGasPrice","status","logs")}
            raw["logs"] = [{k:row[k] for k in ("logIndex","address","topics","data","blockHash","removed")}
                           for row in raw["logs"] if int(row["logIndex"],16) in (325,335,341,347)]
        self.cache[key] = raw
        return raw


class Handler(BaseHTTPRequestHandler):
    def log_message(self,*_):
        pass

    def do_POST(self):
        msg = json.loads(self.rfile.read(int(self.headers["Content-Length"])))
        def reply(req):
            try:
                return dict(jsonrpc="2.0",id=req["id"],result=self.server.read(req["method"],req["params"]))
            except Exception as error:
                self.server.errors.append(str(error))
                return dict(jsonrpc="2.0",id=req["id"],error={"code":-32000,"message":str(error)})
        if isinstance(msg, list) and getattr(self.server, "single_only", False):
            self.server.batch_refusals += 1
            answer = dict(jsonrpc="2.0", id=None, error=dict(code=-32600, message="Batch disabled"))
        else:
            answer = [reply(req) for req in msg] if isinstance(msg, list) else reply(msg)
        encoded = json.dumps(answer).encode()
        self.send_response(200)
        self.send_header("Content-Length",str(len(encoded)))
        self.end_headers()
        self.wfile.write(encoded)


def independent(cache, head):
    receipt = cache[identifier("eth_getTransactionReceipt",[GAS_TX])]
    assert receipt["blockHash"] == head["start_block"]["hash"] == GAS_BLOCK
    def call(contract, sig, args=()):
        data = cache[identifier("eth_call",[{"to":contract,"data":calldata(sig,*args)},
                                            {"blockHash":GAS_BLOCK,"requireCanonical":True}])]
        return words(data,len(data[2:])//64)
    gas = Fraction(int(receipt["gasUsed"],16) * int(receipt["effectiveGasPrice"],16) *
                   call(ETH_USD,"feaf968c")[1] * UNIT, WAD * call(USDC_USD,"feaf968c")[1])
    cost = -(-gas.numerator//gas.denominator)
    p = head["initial_position"]
    pt, debt = int(p["collateral_pt"]), int(p["debt_usdc"])
    assert abs(Fraction(debt,int(head["initial_oracle_collateral_usdc"]))-Fraction(3,5)) <= Fraction(1,1000)
    amount = 1000*UNIT - cost + debt
    def stable(volume, buy):
        token_in, token_out = (USDC,SUSDE) if buy else (SUSDE,USDC)
        args = [160,0,0,0,0,POOL_ID,0,int(token_in,16),int(token_out,16),volume,192,0]
        return call(BAL_QUERIES,"e969f6b3",args)[0]
    base = stable(amount,True)
    pool_fee = -(-(amount*call(BALANCER,"55c67628")[0])//WAD)
    slippage = max(0,int(amount-Fraction(base*UNIT,stable(UNIT,True))))
    def pendle(volume):
        return call(ROUTER,"26e44ccf",[int(MARKET,16),int(SUSDE,16),volume])
    quote = pendle(base)
    assert quote[0] == pt
    base_price = Fraction(stable(WAD,False),WAD)
    pool_fee += int(call(SY,"cbe52ae3",[int(SUSDE,16),quote[2]])[0] * base_price)
    slippage += max(0,int((base-Fraction(pt*WAD,pendle(WAD)[0])) * base_price))
    expected = dict(gas_usdc=str(cost),protocol_fee_usdc=str(pool_fee),slippage_usdc=str(slippage))
    assert expected == head["opening_costs"], (expected,head["opening_costs"])
    return expected


def check(binary, rpc):
    with Archive(rpc) as server, tempfile.TemporaryDirectory() as temp:
        path = Path(temp)
        config = path/"paper.conf"
        config.write_text(f"mode=paper-trading\nmarket=aave-v3:{PT}\nrpc=http://127.0.0.1:{server.server_port}\n"
                          "capital=1000\ntarget=0.6\njournal=paper.gz\n")
        thread = threading.Thread(target=server.serve_forever)
        thread.start()
        try:
            with subprocess.Popen([binary,"--config",config],cwd=path,stdout=subprocess.PIPE,
                                  stderr=subprocess.PIPE,text=True) as process:
                import time
                deadline = time.monotonic() + (300 if rpc else 15)
                while not server.waiting.wait(.1):
                    if process.poll() is not None or time.monotonic() > deadline:
                        process.kill()
                        raise AssertionError((process.communicate(),server.errors))
                process.send_signal(signal.SIGINT)
                stdout,errors = process.communicate(timeout=10)
                assert process.returncode == 0,(stdout,errors)
                assert not server.errors, server.errors
            config.write_text(config.read_text().replace("target=0.6", "target=0.95"))
            rejected = subprocess.run([binary,"--config",config],cwd=path,capture_output=True,
                                      text=True,timeout=30)
            assert rejected.returncode != 0 and "предел открытия" in rejected.stderr, rejected.stderr
        finally:
            server.shutdown()
            thread.join()
        head = json.loads(gzip.decompress((path/"paper.gz").read_bytes()).splitlines()[0])
        assert head["settings"]["mode"] == "paper-trading" and head["provenance"] == "ethereum_rpc"
        costs = independent(server.cache,head)
        if rpc:
            raw = json.dumps(server.cache,sort_keys=True,separators=(",",":")).encode()
            DATA.write_bytes(gzip.compress(raw,mtime=0))
        print(json.dumps(dict(position=head["initial_position"],costs=costs,reads=len(server.cache))))


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("binary",type=Path)
    parser.add_argument("--capture",metavar="ARCHIVE_RPC")
    opts = parser.parse_args()
    check(opts.binary.resolve(),opts.capture)
