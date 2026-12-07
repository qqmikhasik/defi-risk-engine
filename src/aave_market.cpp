/// @file
/// @brief FR-DATA-02, FR-POS-04/05, FR-EXEC-03. Рыночные события и стоимость исполнения Aave.
#include "aave_contracts.hpp"
#include "morpho_feed.hpp"
#include <algorithm>
#include <cmath>
#include <map>
#include <set>
#include <sstream>

namespace defi_risk::aave {
namespace {
const std::string kSwap = "0x829000a5bc6a12d46e30cdcecd7c56b1efd88f6d7d059da6734a04f3764557c4";
const std::string kTransfer = "0xddf252ad1be2c89b69c2b068fc378daa952ba7f163c4a11628f55a4df523b3ef";
const std::string kUpgrade = "0xbc7cd75a20ee27fd9adebab32041f755214dbc6bffa90cc0225b39da2e5c2d3b";
const std::string kEthFeed = "0x5f4ec3df9cbd43714fe2740f5e3616155c5b8419";
const std::string kUsdcFeed = "0x8fffffd4afb6115b954bd326cbe7b4ba576818f6";
std::vector<ViewCall> gas_feeds() {
    return {{kEthFeed, "feaf968c", {}, 5},
            {kEthFeed, "313ce567"},
            {kUsdcFeed, "feaf968c", {}, 5},
            {kUsdcFeed, "313ce567"}};
}
std::vector<ViewCall> trading_rates(const Route& r) {
    return {{kRouter, "09fa708a", {uint_hex(r.yt), kWad, uint_hex(kBase)}},
            {kPool, "386497fd", {uint_hex(kUsdc)}},
            {kPool, "d15e0053", {uint_hex(r.pt)}}};
}
/// Обе цены газа, индексы резервов, образец газа и курс выкупа обязательны для исполнения.
/// Вызов readTokens может вернуть EVM revert до создания пула и читается отдельно.
void prepare_trading(EthereumRpc& read, const BlockRef& b, const Route& route) {
    std::vector<RpcCall> calls = {{"eth_getTransactionReceipt", "[" + json_string(route.tx) + "]"},
                                  {"eth_getBlockByHash", "[" + json_string(route.block) + ",false]"},
                                  view_request(b.hash, {kProvider, "707cd716"})};
    if (b.hash != route.block)
        calls.emplace_back("eth_getBlockByHash", "[" + json_string(b.hash) + ",true]");
    for (const auto& c : gas_feeds())
        calls.push_back(view_request(b.hash, c));
    for (const auto& c : trading_rates(route))
        calls.push_back(view_request(b.hash, c));
    read.batch(calls);
}
U receipt_gas(EthereumRpc& read, const BlockRef& block, const Route& route) {
    JsonDocument receipt(read.request("eth_getTransactionReceipt", "[" + json_string(route.tx) + "]"));
    auto height = u64(uint_hex(receipt.text("$.blockNumber")));
    if (receipt.text("$.transactionHash") != route.tx || receipt.text("$.blockHash") != route.block ||
        uint_hex(receipt.text("$.status")) != 1 || block.number < height ||
        (block.number == height && block.hash != route.block))
        throw std::invalid_argument("Не подтверждён receipt открытия Aave для этого блока");
    const std::array<std::string, 4> topics{
        kSwap, "0x2b627736bca15cd5381dcf80b0bf11fd197d01a037c52b927a881a10fb73ba61",
        "0xb3d084820fb1a9decffb176436bd02558d15fac9b0ddfed8c465bc7359d7dce0",
        "0xefefaba5e921573100900a3ad9cf29f222d995fb3b6045797eaea7521bd8d6f0"};
    std::map<unsigned, JsonDocument> logs;
    for (const auto& log : items(receipt, "$.logs"))
        logs.emplace(static_cast<unsigned>(u64(uint_hex(log.text("$.logIndex")))), log);
    for (unsigned i = 0; i < 4; ++i) {
        const auto& log = logs.at(route.indices[i]);
        if (log.text("$.address") != (i ? kPool : route.market) || log.text("$.topics[0]") != topics[i] ||
            log.text("$.blockHash") != route.block || log.value("$.removed") != "false")
            throw std::invalid_argument("Не подтверждены события атомарного открытия Aave");
        if (i && address(uint_hex(log.text(i == 3 ? "$.topics[2]" : "$.topics[1]"))) !=
                     (i == 1 ? route.pt : kUsdc))
            throw std::invalid_argument("Актив receipt отличается от ожидаемого");
    }
    const auto& borrow = logs.at(route.indices[2]);
    const auto user = uint_hex(borrow.text("$.topics[2]"));
    const auto flash = words(logs.at(route.indices[3]).text("$.data"), 4);
    if (user != uint_hex(logs.at(route.indices[1]).text("$.topics[2]")) ||
        words(borrow.text("$.data"), 4)[1] != flash[1] || flash[2] != 0 || flash[3] != 0)
        throw std::invalid_argument("Расходится счёт или сумма займа в receipt");
    auto head =
        header(JsonDocument(read.request("eth_getBlockByHash", "[" + json_string(route.block) + ",false]")));
    if (head.hash != route.block)
        throw std::invalid_argument("Подмена блока исторического открытия");
    auto prior = call(read, head.parent_hash, kPool, "bf92857c", {user}, 6);
    if (prior[0] != 0 || prior[1] != 0)
        throw std::invalid_argument("Позиция существовала до открытия");
    const auto acl = address(call(read, block.hash, kProvider, "707cd716")[0]);
    if (call(read, block.hash, acl, "fa50f297", {flash[0]})[0] != 1)
        throw std::invalid_argument("Не подтверждена комиссия flash loan Aave");
    auto price = uint_hex(receipt.text("$.effectiveGasPrice"));
    if (block.hash != route.block) {
        JsonDocument full(read.request("eth_getBlockByHash", "[" + json_string(block.hash) + ",true]"));
        if (full.text("$.hash") != block.hash)
            throw std::invalid_argument("Подмена блока для цены газа");
        std::vector<U> prices;
        for (const auto& tx : items(full, "$.transactions"))
            prices.push_back(uint_hex(tx.text("$.gasPrice")));
        if (prices.empty())
            throw std::invalid_argument("В блоке нет наблюдений gasPrice");
        auto median = prices.begin() + static_cast<std::ptrdiff_t>((prices.size() - 1) / 2);
        std::nth_element(prices.begin(), median, prices.end());
        price = *median;
    }
    const auto feeds = call_batch(read, block.hash, gas_feeds());
    auto feed_price = [&](const Words& round, const U& decimals) {
        if (round[1] == 0 || word(round[1])[0] >= '8' || round[3] == 0 || round[3] > U(block.timestamp) ||
            round[4] < round[0] || decimals != 8)
            throw std::invalid_argument("Непригодный раунд цены газа Aave");
        return round[1];
    };
    const U cost_numerator =
        uint_hex(receipt.text("$.gasUsed")) * price * feed_price(feeds[0], feeds[1][0]) * 1000000;
    const U cost_denominator = kWad * feed_price(feeds[2], feeds[3][0]);
    return cost_numerator / cost_denominator + U(cost_numerator % cost_denominator != 0);
}
} // namespace
bool stale_round(EthereumRpc& read, const BlockRef& b, const std::string& proxy) {
    return chainlink_stale_round(read, b, proxy);
}
AaveTrading trading(EthereumRpc& read, const Route& r, const BlockRef& b, const U& rate,
                    std::int64_t maturity) {
    AaveTrading t;
    prepare_trading(read, b, r);
    Words tokens;
    try {
        tokens = call(read, b.hash, r.market, "2c8ce6bc", {}, 3);
    } catch (const std::exception&) {
        if (scalar(read, "eth_getCode", "[" + json_string(r.market) + "," + pin(b.hash) + "]") != "0x")
            throw;
    }
    if (!tokens.empty() && (tokens != Words{uint_hex(r.sy), uint_hex(r.pt), uint_hex(r.yt)} ||
                            call(read, b.hash, r.market, "e184c9be")[0] != U(maturity)))
        throw std::invalid_argument("Состав рынка Pendle или срок PT расходится с данными Aave");
    auto& m = t.market;
    m.costs.gas = receipt_gas(read, b, r);
    m.rebalance_cost = m.costs.gas;
    auto calls = trading_rates(r);
    t.has_pt_yield = !tokens.empty();
    if (t.has_pt_yield)
        calls.push_back({r.market, "794052f3", {0}, 9});
    const auto rates = call_batch(read, b.hash, calls);
    m.redemption_num = rates[0][0];
    m.redemption_den = kWad;
    t.borrow_index = rates[1][0];
    t.supply_index = rates[2][0];
    if (t.has_pt_yield)
        m.pt_yield = std::expm1(std::stod(rates[3][8].str()) / 1e18);
    m.borrow_apr = std::stod(rate.str()) / 1e27;
    return t;
}

std::vector<AaveLog> market_logs(EthereumRpc& read, const BlockRef& b, const std::string& pt,
                                 const std::array<std::string, 4>& sources) {
    const auto sources_data =
        call_batch(read, b.hash, {{kProvider, "631adfca"}, {sources[0], "92bf2be0", {uint_hex(kUsdc)}}});
    const auto configurator = address(sources_data[0][0]), debt_source = address(sources_data[1][0]);
    std::set<std::string> watch(sources.begin(), sources.end());
    watch.insert({kPool, configurator, kProvider, debt_source, pt});
    std::string addresses = "[";
    for (const auto& a : watch)
        addresses += (addresses.size() > 1 ? "," : "") + json_string(a);
    addresses += "]";
    auto logs = [&](std::string filter) {
        auto rows = items(JsonDocument(read.request("eth_getLogs", "[" + filter + "]")));
        for (const auto& l : rows)
            if (l.text("$.blockHash") != b.hash || l.value("$.removed") != "false" ||
                uint_hex(l.text("$.blockNumber")) != b.number)
                throw std::invalid_argument("Лог Aave или Pendle не принадлежит выбранному блоку");
        return rows;
    };
    std::map<std::uint64_t, JsonDocument> found;
    auto remember = [&](const JsonDocument& l) {
        auto [it, fresh] = found.emplace(u64(uint_hex(l.text("$.logIndex"))), l);
        if (!fresh && it->second.value("$") != l.value("$"))
            throw std::invalid_argument("Противоречивый индекс лога Aave");
    };
    std::set<std::string> transfers;
    for (const auto& l : logs("{\"address\":" + addresses + ",\"blockHash\":" + json_string(b.hash) + "}")) {
        const auto a = hex(l.text("$.address"), 20);
        if (!watch.contains(a))
            throw std::invalid_argument("Получен лог вне фильтра Aave");
        const auto topics = items(l, "$.topics");
        if (a == pt) {
            if (topics.size() == 3 && topics[0].text("$") == kTransfer)
                for (auto i : {1, 2})
                    transfers.insert(address(uint_hex(topics[i].text("$"))));
        } else if (a == kPool || a == configurator) {
            if (topics.size() <= 1 || topics[0].text("$") == kUpgrade ||
                std::any_of(topics.begin() + 1, topics.end(), [&](const JsonDocument& t) {
                    auto v = t.text("$");
                    return v == "0x" + word(uint_hex(pt)) || v == "0x" + word(uint_hex(kUsdc));
                }))
                remember(l);
        } else
            remember(l);
    }
    if (!transfers.empty()) {
        const std::array<std::string, 5> factories{
            "0x1a6fcc85557bc4fb7b534ed835a03ef056552d52", "0x27b1dacd74688af24a64bd3c9c1b143118740784",
            "0x3d75bd20c983edb5fd218a1b7e0024f1056c7a2f", "0x6d247b1c044fa1e22e6b04fa9f71baf99eb29a9f",
            "0x6fcf753f2c67b83f7b09746bbc4fa0047b35d050"};
        for (const auto& l :
             logs("{\"blockHash\":" + json_string(b.hash) + ",\"topics\":[" + json_string(kSwap) + "]}")) {
            const auto a = hex(l.text("$.address"), 20);
            if (!transfers.contains(a))
                continue;
            if (l.text("$.topics[0]") != kSwap)
                throw std::invalid_argument("Неподтверждённая сигнатура сделки");
            for (const auto& f : factories) {
                auto result = scalar(read, "eth_call",
                                     "[{\"data\":" + json_string("0x58e6309f" + word(uint_hex(a))) +
                                         ",\"to\":" + json_string(f) + "}," + pin(b.hash) + "]");
                if (result != "0x" && words(result, 1)[0] == 1) {
                    if (address(call(read, b.hash, a, "2c8ce6bc", {}, 3)[1]) == pt)
                        remember(l);
                    break;
                }
            }
        }
    }
    std::vector<AaveLog> out;
    for (const auto& [i, l] : found)
        out.push_back(
            {i, hex(l.text("$.address"), 20), l.size("$.topics") ? hex(l.text("$.topics[0]"), 32) : ""});
    return out;
}
} // namespace defi_risk::aave
