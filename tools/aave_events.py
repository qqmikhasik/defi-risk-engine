"""FR-DATA-02. Логи Aave, оракулов и сделок Pendle в одном каноническом блоке."""
from protocol_oracle_history import calldata, words
from protocol_snapshot import address, hex_input

TRANSFER = "0xddf252ad1be2c89b69c2b068fc378daa952ba7f163c4a11628f55a4df523b3ef"
SWAP = "0x829000a5bc6a12d46e30cdcecd7c56b1efd88f6d7d059da6734a04f3764557c4"
UPGRADED = "0xbc7cd75a20ee27fd9adebab32041f755214dbc6bffa90cc0225b39da2e5c2d3b"
# Pendle Ethereum deployments/1-core.json, marketFactory и marketFactoryV3…V6.
FACTORIES = {"0x27b1dacd74688af24a64bd3c9c1b143118740784", "0x1a6fcc85557bc4fb7b534ed835a03ef056552d52",
             "0x3d75bd20c983edb5fd218a1b7e0024f1056c7a2f", "0x6fcf753f2c67b83f7b09746bbc4fa0047b35d050",
             "0x6d247b1c044fa1e22e6b04fa9f71baf99eb29a9f"}


def market_events(rpc, row, pt, usdc, pool, provider):
    block = hex_input(row["hash"], 32)
    pin = dict(blockHash=block, requireCanonical=True)

    def call(contract, selector, args=(), count=1):
        return words(rpc.read("eth_call", [{"to": contract, "data": calldata(selector, *args)}, pin]), count)

    def logs(**params):
        rows = rpc.read("eth_getLogs", [dict(blockHash=block, **params)])
        for log in rows:
            if (log.get("removed") or hex_input(log["blockHash"], 32) != block or
                    int(log["blockNumber"], 16) != row["number"]):
                raise ValueError("Лог Aave или Pendle не принадлежит запрошенному блоку")
        return rows

    oracle, pt_source, collateral_token, debt_token = row["event_sources"]
    debt_source = address(call(oracle, "92bf2be0", [int(usdc, 16)])[0])
    configurator = address(call(provider, "631adfca")[0])
    watches = {pool, configurator, provider, oracle, pt_source, debt_source, collateral_token, debt_token, pt}
    markets = {f"0x{int(token, 16):064x}" for token in (pt, usdc)}
    found = {}
    transfers = set()

    def remember(log):
        index = int(log["logIndex"], 16)
        if index < 0 or (index in found and found[index] != log):
            raise ValueError("Противоречивый индекс лога Aave или Pendle")
        found[index] = log

    for log in logs(address=sorted(watches)):
        emitter = hex_input(log["address"], 20)
        topics = [hex_input(topic, 32) for topic in log["topics"]]
        if emitter not in watches:
            raise ValueError("Узел вернул лог вне фильтра контрактов Aave")
        if emitter == pt:
            if len(topics) == 3 and topics[0] == TRANSFER:
                transfers.update((address(int(topics[1], 16)), address(int(topics[2], 16))))
        elif emitter in (pool, configurator):
            if len(topics) <= 1 or topics[0] == UPGRADED or markets.intersection(topics[1:]):
                remember(log)
        else:
            remember(log)
    if transfers:
        # Swap всегда переводит PT с рынка или на рынок. Проверяем ERC20 и реестр фабрики.
        for log in logs(topics=[SWAP]):
            emitter = hex_input(log["address"], 20)
            if emitter not in transfers:
                continue
            if not log["topics"] or hex_input(log["topics"][0], 32) != SWAP:
                raise ValueError("Получена неподтверждённая сигнатура сделки Pendle")
            # Произвольный получатель PT может эмитировать тот же topic0. До чтения его
            # контракта спрашиваем опубликованные фабрики; до развёртывания ответ равен 0x.
            registered = False
            for factory in sorted(FACTORIES):
                raw = rpc.read("eth_call", [dict(to=factory, data=calldata("58e6309f", int(emitter, 16))), pin])
                if raw != "0x" and words(raw, 1) == [1]:
                    registered = True
                    break
            if not registered:
                continue
            if address(call(emitter, "2c8ce6bc", count=3)[1]) != pt:
                continue
            remember(log)
    return [dict(index=index, address=hex_input(log["address"], 20),
                 topic=hex_input(log["topics"][0], 32) if log["topics"] else "-")
            for index, log in sorted(found.items())]
