"""FR-EXEC-03/К2. Обе ступени выхода Aave на точном объёме из предшествующего блока."""
import json
from pathlib import Path
import sys
import tempfile

from aave_cli_test import execution, virtual_case
from aave_source_test import KNOWN
from check_aave_resume import TwoBlocks, exercise
from check_aave_paper_archive import GAS_BLOCK, HEIGHT, SY, identifier
from protocol_quotes import BAL_QUERIES, MARKET, ROUTER, STABLE_POOLS, SUSDE, USDC, VAULT


class MissingPool(TwoBlocks):
    """Два архива Ethereum. Только во втором блоке меняем ответы о существовании выбранного пула."""
    def __init__(self, leg, corrupt):
        super().__init__()
        self.leg = leg
        self.corrupt = corrupt
        self.head = self.followup[identifier("eth_getBlockByNumber", [hex(HEIGHT+1),False])]["hash"]

    def read(self, method, params):
        if (self.leg == "pt_to_base" and not self.corrupt and method == "eth_getLogs" and
                params[0].get("blockHash") == self.head):
            return [log for log in super().read(method, params) if log["address"].lower() != MARKET]
        if method not in ("eth_call", "eth_getCode") or params[-1].get("blockHash") != self.head:
            return super().read(method, params)
        if method == "eth_getCode":
            affected = (MARKET,) if self.leg == "pt_to_base" else STABLE_POOLS
            if params[0] in affected:
                # Повреждённый RPC-ответ одного из четырёх адресов оставляет наличие пула неизвестным.
                return "0xxy" if self.corrupt and params[0] == affected[-1] else "0x"
        else:
            target, data = params[0]["to"], params[0]["data"]
            if self.leg == "pt_to_base":
                if ((target == MARKET and not self.corrupt) or
                        (target == ROUTER and data.startswith(("0x31562d05", "0x26e44ccf")))):
                    return "0x"
                if target == BAL_QUERIES and identifier(method, params) not in self.followup:
                    # Линейный контрольный пул для нового объёма после скидки.
                    volume = int(data[10+9*64:10+10*64], 16)
                    return f"0x{volume//10**12:064x}"
            else:
                if target in STABLE_POOLS or (target == VAULT and data.startswith("0xf94d4668")):
                    return "0x"
                if target in (USDC, SUSDE) and data.startswith("0x70a08231"):
                    return "0x"
                if target in (ROUTER, SY):
                    # Одинаковая котировка PT обеспечивает буквально одинаковый вход второго обмена.
                    prior = identifier(method, [params[0], {"blockHash":GAS_BLOCK,"requireCanonical":True}])
                    if prior in self.cache:
                        return self.cache[prior]
        return super().read(method, params)


def network(binary, folder, leg, corrupt):
    folder.mkdir()
    records, report = exercise(binary, folder, False, node_factory=lambda _: MissingPool(leg, corrupt))
    before, after = [r for r in records[1:] if r["kind"] == "end_block"]
    assert before["exit_quote"] and before["block"]["number"] == HEIGHT
    result = after["exit_quote"]
    if corrupt:
        assert result is None and not after["operations"], after
        return
    fallback, = result["fallbacks"]
    assert fallback["leg"] == leg and fallback["prior_block"]["hash"] == GAS_BLOCK
    earlier = before["exit_quote"]["base_amount" if leg == "pt_to_base" else "usdc_amount"]
    assert fallback["prior_pool_amount_out"] == earlier
    oracle = int(fallback["prior_oracle_amount_out"])
    expected = int(fallback["oracle_amount_out"])*min(oracle,int(earlier))//oracle
    assert int(fallback["amount_out"]) == expected
    amount = before["position"]["collateral_pt"] if leg == "pt_to_base" else before["exit_quote"]["base_amount"]
    assert fallback["amount_in"] == amount


def check(binary, directory, leg, prior, with_history, mode):
    base = 10**18
    usdc = 10**6
    volume = 200*base if leg == "pt_to_base" else 160*base
    unit = base if leg == "pt_to_base" else usdc
    def transform(row, index):
        row.update(pt_price=10**8, maturity=31536000, execution=execution(), implementation=KNOWN[12], revision=12)
        quotes = row["execution"]["quotes"]
        if index == 2:
            quotes.append(dict(kind="pool_missing", leg=leg, amount_in=volume, oracle_amount_out=180*unit))
        else:
            recorded_volume = volume if with_history or index > 2 else volume + 1
            quotes.append(dict(kind="exact", leg=leg, amount_in=recorded_volume,
                               amount_out=prior*unit, oracle_amount_out=200*unit))
    result, log = virtual_case(binary, directory, transform, 100, .5, mode)
    assert not result.returncode, result.stderr
    import gzip
    _, *events = map(json.loads, gzip.decompress(log.read_bytes()).splitlines())
    second = next(event for event in events if event["block"]["number"] == 2)
    exit_quote = second["exit_quote"]
    if not with_history:
        assert exit_quote is None and not second["operations"], second
        return
    fallback, = exit_quote["fallbacks"]
    assert fallback["leg"] == leg and int(fallback["amount_in"]) == volume
    assert fallback["prior_block"]["number"] == 1
    assert int(fallback["prior_pool_amount_out"]) == prior*unit
    assert int(fallback["prior_oracle_amount_out"]) == 200*unit and int(fallback["oracle_amount_out"]) == 180*unit
    discounted = 180 * min(200, prior) // 200
    assert int(fallback["amount_out"]) == discounted*unit
    assert int(exit_quote["usdc_amount"]) == discounted*usdc
    assert int(fallback["discount_numerator"]) == max(0, 200-prior)*unit


if __name__ == "__main__":
    with tempfile.TemporaryDirectory() as work:
        for leg in ("pt_to_base", "base_to_usdc"):
            for corrupt in (False, True):
                network(Path(sys.argv[1]).resolve(), Path(work)/f"network-{leg}-{corrupt}", leg, corrupt)
        for mode in ("backtest", "paper-trading"):
            for leg in ("pt_to_base", "base_to_usdc"):
                for prior, available in ((160, True), (200, True), (160, False)):
                    case = f"{mode}-{leg}-{prior}-{available}"
                    check(Path(sys.argv[1]).resolve(), Path(work)/case, leg, prior, available, mode)
