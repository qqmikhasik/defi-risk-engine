/// @file
/// @brief FR-RISK-04/07. Калибровочное окно ставок Pendle перед событием.
#include "morpho_reader.hpp"
#include "morpho_abi.hpp"
#include "morpho_stream.hpp"
#include "run_backtest.hpp"
#include <set>
namespace defi_risk {
using namespace morpho;
namespace {
using Filter = std::array<unsigned, 3>;
bool bloom_match(std::string_view bloom, const Filter& bits) {
    for (auto bit : bits) {
        auto byte = static_cast<unsigned char>(bloom[255 - bit / 8]);
        if (!(byte & (1u << (bit % 8))))
            return false;
    }
    return true;
}
void prove_empty(EthereumRpc& rpc, const std::string& market, std::uint64_t first, std::uint64_t last) {
    // Три 11-битных индекса Keccak-256 для topic0 UpdateImpliedRate и адресов рынков.
    const std::map<std::string, Filter> markets{{current_market, {1257, 1467, 1241}},
                                                {july_market, {891, 574, 47}},
                                                {early_market, {1049, 1517, 571}}};
    std::string previous;
    for (auto n = first; n <= last;) {
        if (stop_requested())
            throw MorphoStopped{};
        std::vector<std::pair<std::string, std::string>> requests;
        for (auto h = n; h <= last && h - n < 12; ++h)
            requests.emplace_back("eth_getBlockByNumber", "[" + json_string(tag(h)) + ",false]");
        auto heads = batch(rpc, requests);
        for (auto& raw : heads) {
            JsonDocument h(raw);
            auto hash = hex(h.text("$.hash"), 32);
            require(quantity(h.text("$.number")) == n++ &&
                        (previous.empty() || hex(h.text("$.parentHash"), 32) == previous),
                    "Разрыв канонической цепи при проверке пустого окна");
            previous = hash;
            auto bloom = bytes(hex(h.text("$.logsBloom"), 256));
            if (!bloom_match(bloom, {1182, 109, 663}) ||
                (markets.contains(market) && !bloom_match(bloom, markets.at(market))))
                continue;
            // Положительный Bloom допускает ложные совпадения. Каждая транзакция должна иметь квитанцию.
            auto transactions = h.texts("$.transactions", "$");
            for (std::size_t offset = 0; offset < transactions.size(); offset += 20) {
                requests.clear();
                for (auto i = offset; i < std::min(offset + 20, transactions.size()); ++i)
                    requests.emplace_back("eth_getTransactionReceipt",
                                          "[" + json_string(hex(transactions[i], 32)) + "]");
                auto receipts = batch(rpc, requests);
                for (std::size_t i = 0; i < receipts.size(); ++i) {
                    JsonDocument receipt(receipts[i]);
                    require(hex(receipt.text("$.blockHash"), 32) == hash &&
                                hex(receipt.text("$.transactionHash"), 32) ==
                                    hex(transactions[offset + i], 32),
                            "Квитанция относится к другой транзакции или ветви");
                    for (std::size_t j = 0, count = receipt.size("$.logs"); j < count; ++j) {
                        JsonDocument log(receipt.value("$.logs[" + std::to_string(j) + "]"));
                        require(hex(log.text("$.blockHash"), 32) == hash &&
                                    (!log.contains("$.removed") || log.value("$.removed") == "false"),
                                "Лог квитанции относится к другой ветви");
                        if (hex(log.text("$.address"), 20) == market && log.size("$.topics") &&
                            hex(log.text("$.topics[0]"), 32) == rate_event)
                            throw std::invalid_argument(
                                "Неполная история ставок: eth_getLogs пропустил подтверждённое событие");
                    }
                }
            }
        }
    }
}
}
namespace {
std::string block_params(std::uint64_t n) {
    return "[" + json_string(tag(n)) + ",false]";
}

BlockRef checked_header(const JsonDocument& json, std::uint64_t height) {
    require(quantity(json.text("$.number")) == height, "Другой блок при чтении истории");
    auto timestamp = quantity(json.text("$.timestamp"));
    require(timestamp <= INT64_MAX, "Недопустимое время блока");
    return {height, hex(json.text("$.hash"), 32), hex(json.text("$.parentHash"), 32),
            static_cast<std::int64_t>(timestamp)};
}

using Trades = std::map<std::pair<std::uint64_t, std::uint64_t>, std::string>;

void collect_rates(EthereumRpc& rpc, const std::string& market, std::uint64_t first, std::uint64_t last,
                   Trades& trades) {
    const auto filter = "[{\"address\":" + json_string(market) + ",\"topics\":[" + json_string(rate_event) +
                        "],\"fromBlock\":" + json_string(tag(first)) +
                        ",\"toBlock\":" + json_string(tag(last)) + "}]";
    JsonDocument logs(rpc.request("eth_getLogs", filter));
    const auto count = logs.size("$");
    if (count == 0) {
        prove_empty(rpc, market, first, last);
        return;
    }
    // Один канонический заголовок подтверждает все события на его высоте.
    const auto heights = logs.texts("$", "$.blockNumber");
    std::map<std::uint64_t, BlockRef> headers;
    for (const auto& height : heights) {
        const auto n = quantity(height);
        require(n >= first && n <= last, "Событие ставки вне диапазона");
        headers.try_emplace(n);
    }
    for (auto it = headers.begin(); it != headers.end();) {
        auto slot = it;
        std::vector<std::pair<std::string, std::string>> requests;
        while (it != headers.end() && requests.size() < 12)
            requests.emplace_back("eth_getBlockByNumber", block_params((it++)->first));
        for (const auto& raw : batch(rpc, requests)) {
            slot->second = checked_header(JsonDocument(raw), slot->first);
            ++slot;
        }
    }
    for (std::size_t i = 0; i < count; ++i) {
        JsonDocument log(logs.value("$[" + std::to_string(i) + "]"));
        const auto& block = headers.at(quantity(heights[i]));
        require((!log.contains("$.removed") || log.value("$.removed") == "false") &&
                    hex(log.text("$.address"), 20) == market && log.size("$.topics") == 2 &&
                    hex(log.text("$.topics[0]"), 32) == rate_event &&
                    hex(log.text("$.blockHash"), 32) == block.hash &&
                    number(hex(log.text("$.topics[1]"), 32).substr(2)) == UInt256(block.timestamp),
                "Событие ставки относится к другой ветви или контракту");
        const auto rate = decode(log.text("$.data"), 1)[0].str();
        const auto entry = std::to_string(block.timestamp) + ":" + rate + ":" + block.hash;
        const auto index = quantity(log.text("$.logIndex"));
        auto [it, inserted] = trades.emplace(std::make_pair(block.number, index), entry);
        require(inserted || it->second == entry, "Два значения ставки одного лога");
    }
}
}

std::vector<std::string> MorphoReader::history(const BlockRef& tip, const std::string& market, int seconds) {
    require(seconds > 0 && tip.timestamp >= seconds, "Недопустимое окно ставок");
    auto header = [&](std::uint64_t n) {
        return checked_header(JsonDocument(rpc_.request("eth_getBlockByNumber", block_params(n))), n);
    };
    const auto cutoff = tip.timestamp - seconds;
    const bool overlaps = rate_market_ == market && rate_tip_ && rate_anchor_ &&
                          tip.number >= rate_tip_->number && cutoff >= rate_anchor_->timestamp &&
                          cutoff < rate_tip_->timestamp && header(rate_tip_->number) == *rate_tip_;
    // Верхняя оценка ближайшего блока по 12-секундным слотам ускоряет последовательные
    // окна. Выбор якоря всё равно определяется временем фактически прочитанных заголовков.
    auto left = overlaps ? rate_anchor_->number : std::uint64_t{};
    auto right = tip.number;
    if (overlaps) {
        const auto slots = static_cast<std::uint64_t>((cutoff - rate_anchor_->timestamp) / 12) + 1;
        const auto candidate = left + std::min(slots, right - left);
        if (header(candidate).timestamp > cutoff)
            right = candidate;
    }
    while (left + 1 < right) {
        if (stop_requested())
            throw MorphoStopped{};
        const auto mid = left + (right - left) / 2;
        if (header(mid).timestamp <= cutoff)
            left = mid;
        else
            right = mid;
    }
    const auto anchor = header(left);
    require(anchor.timestamp <= cutoff, "Нет базовой ставки до окна");
    std::map<std::string, std::string> cache;
    std::string active;
    Pinned base(rpc_, cache, active, anchor.hash);
    const auto opening = base.call({market, "794052f3", {"0"}, 9})[8];
    Trades additions;
    auto first = (overlaps ? std::max(left, rate_tip_->number) : left) + 1;
    while (first <= tip.number) {
        if (stop_requested())
            throw MorphoStopped{};
        const auto last = first + std::min<std::uint64_t>(4999, tip.number - first);
        collect_rates(rpc_, market, first, last, additions);
        first = last + 1;
    }
    require(header(tip.number) == tip && header(anchor.number) == anchor,
            "Ветвь изменилась во время чтения ставок");
    if (!overlaps)
        rate_trades_.clear();
    rate_trades_.erase(rate_trades_.begin(), rate_trades_.lower_bound({left + 1, 0}));
    rate_trades_.merge(additions);
    rate_anchor_ = anchor;
    rate_tip_ = tip;
    rate_market_ = market;
    Row result{"HISTORY", std::to_string(cutoff) + ":" + opening.str() + ":" + anchor.hash};
    result.reserve(rate_trades_.size() + 2);
    for (const auto& [key, entry] : rate_trades_)
        result.push_back(entry);
    return result;
}
}
