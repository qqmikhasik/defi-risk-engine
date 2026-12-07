"""FR-MODE-01, FR-POS-01, FR-OUT-03. Независимая сверка записанного периода Morpho PT-sUSDe июля 2025."""
import argparse
import collections
import functools
import gzip
import hashlib
import json
import math
from pathlib import Path
import sqlite3
import sys
import zlib

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "tools"))
from protocol_snapshot import MORPHO, address
from protocol_oracle_history import MARKET, ORACLE, PT, observations, calldata, words
from protocol_quotes import USDC, quote_leg
from morpho_twap_execution import execution_inputs

WAD = 10**18
YEAR = 365 * 86400
PRICE_UNIT = 10**36


def canonical(obj):
    return json.dumps(obj, sort_keys=True, separators=(",",":"))


class ArchivedRpc:
    """Читает ответы из сжатой SQLite, не открывая сетевые соединения."""
    def __init__(self, path):
        self.db = sqlite3.connect(path.resolve().as_uri() + "?mode=ro", uri=True)
        self.keys = {(m,canonical(json.loads(a))): a for m,a in self.db.execute("select method,params from responses")}

    @functools.lru_cache(maxsize=256)
    def value(self, method, params):
        original = self.keys.get((method,params))
        if original is None:
            raise ValueError(f"В архиве отсутствует {method} {params}")
        row = self.db.execute("select size,payload from responses where method=? and params=?", (method,original)).fetchone()
        raw = row[1] if len(row[1]) == row[0] else zlib.decompress(row[1])
        assert len(raw) == row[0]
        if raw == b"!revert":
            raise ValueError("Подтверждённый EVM revert")
        return json.loads(raw)

    def read(self, method, params):
        key = canonical(params)
        if method=="eth_getBlockByHash" and params[1] is True and ("dre_gasBlock",key) in self.keys:
            # execution_inputs использует только список исходных цен газа; по каждому блоку сверяем хеши tx.
            return self.value("dre_gasBlock",key)
        return self.value(method,key)

    def batch(self, entries):
        return [self.read(m,p) for m,p in entries]


def pendle_price(o):
    log_rate = (int(o["cumulative_now"]) - int(o["cumulative_before"])) // o["twap_seconds"]
    x = log_rate * (o["expiry"]-o["timestamp"]) // YEAR
    # В этом периоде показатель ниже 1/4 WAD. У Balancer LogExpMath остаётся только ряд из 12 членов.
    assert 0 <= x < WAD//4
    term = total = 10**20
    for order in range(1,13):
        term = term*(100*x)//(10**20)//order
        total += term
    price = WAD**2 // (total//100)
    sy, stored = int(o["sy_index"]), int(o["py_index_stored"])
    py = stored if o["cache_index"] and o["py_last_block"] == o["block_number"] else max(sy,stored)
    return (price * sy // py if sy < py else price) * int(o["scale"])


def opening(rpc, h, settings, price, gas):
    capital = int(settings["capital_usdc"])
    target = settings["target_ltv"]
    invested = capital-gas
    debt = math.floor(invested*target/(1-target))
    for _ in range(32):
        base = quote_leg(rpc,h,MARKET,"usdc_to_base",invested+debt,include_costs=True)
        buy = quote_leg(rpc,h,MARKET,"base_to_pt",int(base["amount_out"]),include_costs=True)
        pt = int(buy["amount_out"])
        value = pt*price//PRICE_UNIT
        if abs(debt/value-target)<=.001:
            return pt, debt, {
                "gas_usdc":str(gas),
                "slippage_usdc":str(int(base["slippage_usdc"])+int(buy["slippage_usdc"])),
                "protocol_fee_usdc":str(int(base["pool_fee_usdc"])+int(buy["pool_fee_usdc"])),
            }
        debt = math.floor(value*target)
    raise AssertionError("Позиция не открылась по сохранённым котировкам")


def verify(manifest, journal, report):
    fields = dict(x.split("=",1) for x in manifest.read_text().splitlines() if x)
    file = manifest.parent/fields["file"]
    with file.open("rb") as stream:
        assert hashlib.file_digest(stream,"sha256").hexdigest() == fields["sha256"]
    rpc = ArchivedRpc(file)
    header,*events = [json.loads(line) for line in gzip.open(journal)]
    outcomes = [e for e in events if e["kind"]=="end_block"]
    assert header["dataset_sha256"]==fields["sha256"]
    assert int(rpc.read("eth_chainId",[]),16) == 1
    metadata=dict(rpc.db.execute("select key,value from metadata"))
    start,end=int(metadata["begin"]),int(metadata["end"])
    settings=header["settings"]
    mid=int(settings["market"],16)
    origin=int(settings["capital_usdc"])
    peak=origin
    max_dd=0.0
    ref = []
    actions=collections.Counter()
    previous=None
    for e in outcomes:
        block=e["block"]
        n,h,t=block["number"],block["hash"],block["timestamp"]
        raw=rpc.read("eth_getBlockByNumber",[hex(n),False])
        assert (n,h,block["parent_hash"],t)==(int(raw["number"],16),raw["hash"],raw["parentHash"],int(raw["timestamp"],16))
        if previous is not None:
            assert n==previous["number"]+1 and block["parent_hash"]==previous["hash"]
        else:
            assert block==header["start_block"]
        assert start <= t < end
        previous=block
        pin=dict(blockHash=h,requireCanonical=True)
        def call(to,selector,args,count):
            return words(rpc.read("eth_call",[dict(to=to,data=calldata(selector,*args)),pin]),count)
        params=call(MORPHO,"2c3c9157",[mid],5)
        assert [address(v) for v in params[:3]]==[USDC,PT,ORACLE]
        state=call(MORPHO,"5c60e39a",[mid],6)
        rate,=call(address(params[3]),"8c00bf6b",params+state,1)
        elapsed=t-state[4]
        assert elapsed>=0
        first=rate*elapsed
        second=first*first//(2*WAD)
        third=second*first//(3*WAD)
        assets=state[2]+state[2]*(first+second+third)//WAD
        o=observations(rpc,raw)
        price=pendle_price(o)
        assert price==int(o["price"])==int(e["observed_oracle_price"])
        execution=execution_inputs(rpc,dict(block_number=n,block_hash=h,timestamp=t,pendle_market=MARKET,
              available_borrow_assets=state[0]-state[2],collateral_token=PT,loan_token=USDC,
              twap_py_index=o["py_index_stored"],twap_sy_index=o["sy_index"],
              twap_index_cached=o["cache_index"] and o["py_last_block"]==n))
        gas=int(execution["gas_usdc"])
        txs=rpc.read("eth_getBlockByHash",[h,True])["transactions"]
        assert [tx["hash"] for tx in txs] == raw["transactions"]
        if not ref:
            pt,opening_debt,fees=opening(rpc,h,settings,price,gas)
            shares=-(-(opening_debt*(state[3]+10**6))//(assets+1))
            assert header["opening_costs"]==fees
            assert int(header["initial_position"]["borrow_shares"])==shares
            assert int(header["initial_position"]["collateral_pt"])==pt
            assert int(header["initial_position"]["debt_usdc"]) == -(-(shares*(assets+1))//(state[3]+10**6))
        debt=-(-(shares*(assets+1))//(state[3]+10**6))
        assert e["position"]==dict(collateral_pt=str(pt),debt_usdc=str(debt),borrow_shares=str(shares),
                                   cash_usdc="0",open=True)
        value=pt*price//PRICE_UNIT
        assert int(e["oracle_collateral_usdc"])==value
        ltv=debt/value
        hf=value*(params[4]/WAD)/debt
        d=e["decision"]
        assert e["status"]=="applied" and d is not None
        actions[d["action"]]+=1
        assert e["risk_basis"]["block"]==block
        for measured in (d,e["observed_risk"]):
            assert math.isclose(ltv,measured["ltv"],rel_tol=1e-14)
            assert math.isclose(hf,measured["health_factor"],rel_tol=1e-14)
        # В выбранном периоде виртуальная позиция удерживается. Рыночные расчёты проверяем
        # по полным котировкам для её фактического размера на конкретном хеше.
        sell=quote_leg(rpc,h,MARKET,"pt_to_base",pt,include_costs=True)
        sold_base=int(sell["amount_out"])
        sold=int(quote_leg(rpc,h,MARKET,"base_to_usdc",sold_base,include_costs=True)["amount_out"])
        assert (int(e["exit_quote"]["base_amount"]),int(e["exit_quote"]["usdc_amount"]))==(sold_base,sold)
        early=sold-debt-gas
        assert int(d["early_exit_usdc"])==early
        base=pt*int(execution["redemption_num"])//int(execution["redemption_den"])
        redeem=int(quote_leg(rpc,h,MARKET,"base_to_usdc",base,include_costs=True)["amount_out"])
        x=(rate/WAD)*(o["expiry"]-t)
        hold=redeem-math.ceil(debt*(1+x*(1+x*(0.5+x/6))))-gas
        assert int(d["hold_to_maturity_usdc"])==hold
        assert d["lower_ltv"]<=ltv<=d["upper_ltv"] and hold>=early
        assert d["action"]=="hold" and not e["created_order"] and not e["operations"]
        equity=value-debt
        peak=max(peak,equity)
        max_dd=max(max_dd,(peak-equity)/peak)
        ref.append(dict(block=n,hash=h,oracle=price,debt_usdc=debt,collateral_usdc=value,equity_usdc=equity,
                        health_factor=hf,gas_usdc=gas,early_exit_usdc=early,hold_usdc=hold))
    assert ref
    before=rpc.read("eth_getBlockByNumber",[hex(ref[0]["block"]-1),False])
    after=rpc.read("eth_getBlockByNumber",[hex(ref[-1]["block"]+1),False])
    assert before["hash"]==outcomes[0]["block"]["parent_hash"] and int(before["timestamp"],16)<start
    assert after["parentHash"]==outcomes[-1]["block"]["hash"] and int(after["timestamp"],16)>=end
    final=ref[-1]["equity_usdc"]
    printed=json.loads(report.read_text().splitlines()[-1])
    assert printed["covered_blocks"]==len(ref)==printed["decisions"]
    assert int(printed["final_equity_usdc"])==final
    assert math.isclose(printed["period_return"],(final-origin)/origin,rel_tol=1e-12)
    assert math.isclose(printed["max_drawdown"],max_dd,rel_tol=1e-12)
    assert printed["costs"]==header["opening_costs"] and printed["liquidations"]==printed["rebalances"]==0
    assert all(not e["operations"] for e in events)
    return {"verified":len(ref),"first":ref[0],"last":ref[-1],"actions":actions,"opening_costs":fees,
            "equity_pnl_usdc":final-origin,"max_drawdown":max_dd,
            "reference_sha256":hashlib.sha256(canonical(ref).encode()).hexdigest()}


if __name__=="__main__":
    parser=argparse.ArgumentParser(description=__doc__)
    for key in ("manifest","journal","report"):parser.add_argument(key,type=Path)
    parser.add_argument("--output",type=Path)
    args=parser.parse_args()
    content=json.dumps(verify(args.manifest,args.journal,args.report),indent=2,ensure_ascii=False)
    if args.output:args.output.write_text(content+"\n",encoding="utf-8")
    print(content)
