"""FR-MODE-03, FR-RISK-18. Независимая сверка журнала живого наблюдения Morpho с Ethereum."""
import argparse
from collections import Counter
import gzip
import hashlib
import json
import math
from pathlib import Path
import sys
from urllib.parse import urlparse

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "tools"))
from protocol_snapshot import MORPHO, Rpc
from protocol_oracle_history import calldata, words
from protocol_meta import inputs as linear_market_inputs
from protocol_quotes import SUSDE, UNIV2, ROUTER, stable_pool

WAD = 10 ** 18
PRICE_UNIT = 10 ** 36


def recorded(directory, partial):
    raw = (directory / "delivery.jsonl").read_bytes()
    lines = raw.splitlines(keepends=True)
    if partial and lines and not lines[-1].endswith(b"\n"):
        lines.pop()
    frames = [json.loads(line) for line in lines]
    if "sha256" in frames[-1]:
        assert frames[-1] == {"sha256": hashlib.sha256(b"".join(lines[:-1])).hexdigest()}
        frames.pop()
    else:
        assert partial, "Отсутствует контрольная сумма доставки"
    assert frames[0] in ({"schema": 1}, {"schema": 2})
    snapshots, curves = {}, {}
    for request, reply in frames[1:]:
        if reply[0] == "EVENT" and reply[13] != "-":
            snapshots[reply[3]] = reply
        if request[0] != "SALE_BATCH":
            continue
        assert reply[0] == "SALE_BATCH" and len(request) == len(reply) + 1
        curve = curves.setdefault(request[1], {0: 0})
        for x, y in zip(request[2:], reply[1:]):
            if y != "-":
                assert int(y) == curve.setdefault(int(x), int(y))
    return snapshots, curves


def prove(event, snapshot, curve):
    collateral = int(event["position"]["collateral_pt"])
    debt = int(event["position"]["debt_usdc"])
    cash = int(event["position"]["cash_usdc"])
    decision = event["decision"]
    assert decision["action"] == "reduce_leverage" and decision["debt_amount_usdc"] == "0"
    assert not event["created_order"] and not event["pending_order"] and not event["operations"]
    assert event["recommendation"] == ""
    assert all(int(x) == 0 for x in event["cumulative_costs"].values())
    price = int(snapshot[16])
    if len(snapshot) >= 50 and snapshot[49] != "-":
        price = min(price, int(snapshot[48]))
    target = round(decision["effective_target_ltv"] * WAD)
    fixed = int(snapshot[30]) + int(snapshot[31])

    def required(sold):
        remaining = (collateral - sold) * price // PRICE_UNIT
        return max(0, debt - remaining * target // WAD) + fixed - cash

    points = sorted(curve)
    assert points[0] == 0 and points[-1] == collateral
    assert all(curve[x] < required(x) for x in points)
    # Выручка F монотонна, требуемое погашение D монотонно. Для всех целых a<x<=b
    # достаточно F(b)<D(a+1), включая промежутки между фактически проверенными x.
    for a, b in zip(points, points[1:]):
        assert curve[a] <= curve[b] < required(a + 1), (a, b, curve[b], required(a + 1))
    return len(points) - 1


def chain_check(rpc, block, settings, snapshot, event, curve):
    block_hash = block["hash"]
    header = rpc.read("eth_getBlockByNumber", [hex(block["number"]), False])
    assert header["hash"].lower() == block_hash and int(header["timestamp"], 16) == block["timestamp"]
    pin = {"blockHash": block_hash, "requireCanonical": True}
    mid, user = int(settings["market"], 16), int(settings["account"], 16)

    def call(target, selector, *args):
        return ("eth_call", [{"to": target, "data": calldata(selector, *args)}, pin])

    params, state, pos, price = rpc.batch([call(MORPHO, "2c3c9157", mid), call(MORPHO, "5c60e39a", mid),
                                           call(MORPHO, "93c52062", mid, user), call(snapshot[41], "a035b1fe")])
    params, state, pos, price = words(params, 5), words(state, 6), words(pos, 3), words(price, 1)[0]
    assert int(snapshot[41],16) == params[2]
    irm = "0x" + f"{params[3]:040x}"
    method, arguments = call(irm, "8c00bf6b", *params, *state)
    rate = words(rpc.read(method, arguments), 1)[0]
    first = rate * (block["timestamp"] - state[4])
    second = first * first // (2 * WAD)
    third = second * first // (3 * WAD)
    assets = state[2] + state[2] * (first + second + third) // WAD
    debt = -(-(pos[1] * (assets + 1)) // (state[3] + 10 ** 6))
    assert int(event["position"]["debt_usdc"]) == debt and int(event["position"]["collateral_pt"]) == pos[2]
    assert price == int(event["observed_oracle_price"]) == int(snapshot[16])
    assert int(event["oracle_collateral_usdc"]) == pos[2] * price // PRICE_UNIT
    assert int(snapshot[17]) == pos[2] and int(snapshot[18]) == pos[1] and int(snapshot[23]) == params[4]
    # Восстанавливаем состав, активный оракул, верхнюю медиану цены газа и USD-фиды
    # независимым разбором ответов контрактов.
    market = linear_market_inputs(rpc, {
        "market_id": settings["market"], "loan_token": f"0x{params[0]:040x}",
        "collateral_token": f"0x{params[1]:040x}", "oracle": f"0x{params[2]:040x}",
        "irm": irm, "block_number": block["number"], "block_hash": block_hash,
        "timestamp": block["timestamp"], "oracle_price": str(price),
    })
    for name, col in (("expiry",24),("gas_usdc",30),("protocol_fee_usdc",31),
                      ("redemption_num",34),("redemption_den",35),("switch_seconds",37)):
        assert int(snapshot[col]) == int(market[name]), name
    value = pos[2] * price // PRICE_UNIT
    decision = event["decision"]
    lltv = params[4] / WAD
    def growth(x):
        return 1 + x * (1 + x * (.5 + x / 6))
    upper = lltv * (1 - settings["depeg"]) / growth(market["stress_rate"] * market["switch_seconds"])
    assert math.isclose(decision["ltv"], debt/value, rel_tol=1e-14)
    assert math.isclose(decision["health_factor"], value*lltv/debt, rel_tol=1e-14)
    assert math.isclose(decision["upper_ltv"], upper, rel_tol=1e-14)
    assert decision["ltv"] > upper and decision["effective_target_ltv"] == min(settings["target_ltv"],upper)
    assert decision["estimated_costs"]["gas_usdc"] == market["gas_usdc"]
    # RPC-эталон двух ног на всех ненулевых точках сертификата. Сеть и рынок этого сеанса
    # имели единственный доминировавший по обоим резервам пул Uniswap v2.
    pool, reserves = stable_pool(rpc,block_hash)
    assert pool == UNIV2, "Контрольная формула этого сеанса относится к Uniswap v2"
    quote_points = sorted(x for x in curve if x)
    reserve_usdc, reserve_susde = reserves[pool]
    pt_market = int(snapshot[26], 16)
    for start in range(0, len(quote_points), 12):
        xs = quote_points[start:start + 12]
        base = [words(x,5)[0] for x in rpc.batch([call(ROUTER, "31562d05", pt_market, amount, int(SUSDE,16)) for amount in xs])]
        outputs = rpc.batch([call("0x7a250d5630b4cf539739df2c5dacb4c659f2488d","054d50d4",amount,reserve_susde,reserve_usdc) for amount in base])
        assert all(words(y,1)[0] == curve[x] for x,y in zip(xs,outputs))
    cash = int(event["position"]["cash_usdc"])
    fixed = int(market["gas_usdc"]) + int(market["protocol_fee_usdc"])
    assert int(event["exit_quote"]["usdc_amount"]) == curve[pos[2]]
    assert int(decision["early_exit_usdc"]) == cash + curve[pos[2]] - debt - fixed
    redemption = pos[2] * int(market["redemption_num"]) // int(market["redemption_den"])
    method, arguments = call("0x7a250d5630b4cf539739df2c5dacb4c659f2488d","054d50d4",
                             redemption,reserve_susde,reserve_usdc)
    proceeds = words(rpc.read(method, arguments),1)[0]
    horizon = max(0,market["expiry"]-block["timestamp"])
    grown = math.ceil(debt * growth(rate/WAD * horizon))
    assert int(decision["hold_to_maturity_usdc"]) == cash + proceeds - grown - fixed
    return {"number":block["number"],"hash":block_hash,"debt_usdc":str(debt),"oracle_price":str(price),
            "gas_usdc":market["gas_usdc"],"upper_ltv":upper,"early_exit_usdc":decision["early_exit_usdc"],
            "collateral_pt":str(pos[2]),"quote_pairs":len(quote_points)}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("directory",type=Path)
    parser.add_argument("--partial",action="store_true")
    parser.add_argument("--rpc",action="append",default=[])
    parser.add_argument("--samples",type=int,default=10)
    parser.add_argument("--output",type=Path)
    options = parser.parse_args()
    snapshots, curves = recorded(options.directory,options.partial)
    with gzip.open(options.directory/"live.gz","rt") as source:
        header, *events = [json.loads(line) for line in source]
    proof = {}
    decision_events = [e for e in events if e["status"]=="reduction_infeasible"]
    assert decision_events
    for event in decision_events:
        h = event["block"]["hash"]
        proof[h] = prove(event,snapshots[h],curves[h])
    by_hash = {e["block"]["hash"]:e for e in decision_events}
    first = header["start_block"]
    chain = {first["number"]:first}
    for event in events:
        if event["kind"] not in ("end_block","recovered"):
            continue
        block = event["block"]
        assert chain.setdefault(block["number"],block) == block, "Этот сеанс содержит смену ветви"
    path = sorted(chain.values(),key=lambda b:b["number"])
    for previous,current in zip(path,path[1:]):
        assert current["parent_hash"] == previous["hash"] and current["number"] == previous["number"]+1
        assert current["timestamp"] > previous["timestamp"]
    data = {"events":len(events),"canonical_blocks":len(path),"all_canonical_heights_contiguous":True,
            "first_block":first,"last_block":path[-1],"chain_seconds":path[-1]["timestamp"]-first["timestamp"],
            "certified_blocks":len(proof),"certified_financial_outcomes":len(decision_events),
            "quote_pairs_in_certificates":sum(proof.values()),"chain_checks":[],
            "event_counts":dict(Counter(e["kind"]+"/"+e["status"] for e in events)),
            "paused_reasons":dict(Counter(e["reason"] for e in events if e["status"]=="paused")),
            "uncertified_block_numbers":[b["number"] for b in path if b["hash"] not in proof]}
    if not options.partial:
        timing = json.loads((options.directory/"session.json").read_text())
        assert timing["rc"] == 0 and timing["elapsed"] >= 3600 and timing["first"] < 288
        assert timing["events"] == len(events) and timing["decisions"] == len(decision_events)
        assert not (options.directory/"live.gz.source.sqlite").exists()
        assert not (options.directory/"live.gz.checkpoint.sqlite").exists()
        data["session"] = timing
        for name in ("live.gz","delivery.jsonl","defi-risk-engine"):
            with (options.directory/name).open("rb") as stream:
                data[name+"_sha256"] = hashlib.file_digest(stream,"sha256").hexdigest()
        assert data["defi-risk-engine_sha256"] == (options.directory/"binary.sha256").read_text().strip()
    n = min(len(by_hash),options.samples)
    selected = list(by_hash.values())
    for i in range(n if options.rpc else 0):
        event = selected[(len(selected)-1)*i//max(1,n-1)]
        h = event["block"]["hash"]
        failure=None
        for url in options.rpc:
            try:
                check=chain_check(Rpc(url),event["block"],header["settings"],snapshots[h],event,curves[h])
                check["rpc_host"] = urlparse(url).hostname
                data["chain_checks"].append(check)
                break
            except (ValueError,OSError) as exc:failure=exc
        else: raise RuntimeError(f"Недоступен блок {h}: {failure}")
    result = json.dumps(data,ensure_ascii=False,indent=2)
    if options.output: options.output.write_text(result+"\n",encoding="utf-8")
    print(result)

if __name__ == "__main__":
    main()
