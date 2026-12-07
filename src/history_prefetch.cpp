/// @file
/// @brief FR-DATA-01/06. Прогрев по совпадающим обращениям на двух предшествующих блоках.
#include "history_prefetch.hpp"
#include "run_backtest.hpp"
#include <algorithm>
#include <deque>
#include <charconv>
#include <iterator>
#include <map>
#include <optional>
#include <set>

namespace defi_risk {
namespace {
using Call = std::pair<std::string, std::string>;
using Calls = std::vector<Call>;
constexpr std::size_t kMaxTemplates = 64;
constexpr std::size_t kGroup = 32;
constexpr std::uint64_t kWindow = 8;
constexpr std::size_t kMaxWarmBytes = 16 * 1024 * 1024;
std::string quantity(std::uint64_t n) {
    char text[16];
    const auto out = std::to_chars(text, text + sizeof text, n, 16);
    return "0x" + std::string(text, out.ptr);
}
struct Head {
    std::uint64_t number;
    std::string hash, parent;
};
struct Pattern {
    std::string method, prefix, suffix;
    auto operator<=>(const Pattern&) const = default;
    Call at(const std::string& hash) const {
        return {method, prefix + hash + suffix};
    }
};
struct Pinned {
    const Head* head;
    Pattern pattern;
};
}

/// @cond INTERNAL
struct HistoryPrefetch::Impl {
    EthereumRpc& node;
    std::uint64_t first, last;
    std::deque<Head> headers;
    std::optional<Head> current;
    std::set<Pattern> previous, used;
    std::map<Call, std::string> prefetched;
    std::uint64_t hits{};
    std::uint64_t retry_at{};
    std::uint64_t through{};

    Impl(EthereumRpc& source, std::uint64_t begin, std::uint64_t end)
        : node(source), first(begin), last(end) {}

    std::optional<Pinned> pin(const Call& call) const {
        const auto& [method, params] = call;
        if (method != "eth_call" && method != "eth_getCode" && method != "eth_getStorageAt")
            return {};
        constexpr std::string_view field = "\"blockHash\":\"";
        const auto key = params.rfind(field);
        if (key == params.npos || params.find("\"requireCanonical\":true") == params.npos)
            return {};
        const auto pos = key + field.size();
        if (params.size() <= pos + 66 || params[pos + 66] != '"')
            return {};
        const auto hash = std::string_view(params).substr(pos, 66);
        const auto found =
            std::find_if(headers.begin(), headers.end(), [&](const Head& h) { return h.hash == hash; });
        if (found == headers.end())
            return {};
        return Pinned{&*found, {method, params.substr(0, pos), params.substr(pos + 66)}};
    }

    void collect_window(const Head& start, const std::vector<Pattern>& common) {
        const auto end = start.number + std::min(kWindow - 1, last - start.number);
        Calls headers_to_read;
        for (auto n = start.number + 1; n <= end; ++n)
            headers_to_read.emplace_back("eth_getBlockByNumber", "[" + json_string(quantity(n)) + ",false]");
        std::vector<std::string> hashes{start.hash};
        std::size_t bytes{};
        if (!headers_to_read.empty()) {
            auto rows = node.batch(headers_to_read);
            for (std::size_t i = 0; i < rows.size(); ++i) {
                JsonDocument block(rows[i]);
                if (block.text("$.number") != quantity(start.number + 1 + i) ||
                    block.text("$.parentHash") != hashes.back())
                    throw RpcError(
                        "Нарушена каноническая последовательность блоков для предварительных запросов");
                hashes.push_back(block.text("$.hash"));
                bytes += rows[i].size();
                if (bytes > kMaxWarmBytes)
                    return;
                prefetched.emplace(headers_to_read[i], std::move(rows[i]));
            }
        }
        Calls work;
        for (const auto& hash : hashes)
            for (const auto& pattern : common)
                work.push_back(pattern.at(hash));
        for (std::size_t start_index = 0; start_index < work.size(); start_index += kGroup) {
            Calls packet(work.begin() + start_index,
                         work.begin() + std::min(start_index + kGroup, work.size()));
            auto replies = node.batch(packet);
            for (std::size_t i = 0; i < packet.size(); ++i) {
                bytes += packet[i].second.size() + replies[i].size();
                if (bytes > kMaxWarmBytes)
                    return;
                prefetched.emplace(std::move(packet[i]), std::move(replies[i]));
            }
        }
        through = end;
    }

    void advance(const Head& next) {
        if (current && current->hash == next.hash)
            return;
        std::vector<Pattern> common;
        if (current && current->number + 1 == next.number && current->hash == next.parent) {
            std::set_intersection(previous.begin(), previous.end(), used.begin(), used.end(),
                                  std::back_inserter(common));
            previous = std::move(used);
        } else {
            prefetched.clear();
            previous.clear();
            through = 0;
        }
        used.clear();
        current = next;
        if (next.number <= through || next.number < retry_at || common.empty())
            return;
        prefetched.clear();
        try {
            collect_window(next, common);
        } catch (const std::exception&) {
            if (stop_requested())
                throw;
            // После перегрузки узла временно выключаем упреждающие чтения. Отсутствие
            // прогрева не мешает потребителю затребовать конкретный хеш обычным путём.
            retry_at = next.number + 16;
        }
    }

    std::optional<std::string> take(const Call& call) {
        if (call.first == "eth_getBlockByNumber") {
            auto it = prefetched.find(call);
            if (it == prefetched.end())
                return {};
            auto raw = std::move(it->second);
            prefetched.erase(it);
            ++hits;
            return raw;
        }
        const auto pinned = pin(call);
        if (!pinned)
            return {};
        advance(*pinned->head);
        if (used.size() < kMaxTemplates)
            used.insert(pinned->pattern);
        auto hit = prefetched.find(call);
        if (hit == prefetched.end())
            return {};
        auto value = std::move(hit->second);
        prefetched.erase(hit);
        ++hits;
        return value;
    }
};
/// @endcond

HistoryPrefetch::HistoryPrefetch(EthereumRpc& node, std::uint64_t first, std::uint64_t last)
    : impl_(std::make_unique<Impl>(node, first, last)) {}
HistoryPrefetch::~HistoryPrefetch() = default;
void HistoryPrefetch::observe(std::uint64_t n, std::string_view raw) {
    auto& p = *impl_;
    if (n < p.first || n > p.last)
        return;
    JsonDocument block(raw);
    const auto hash = block.text("$.hash");
    if (std::any_of(p.headers.begin(), p.headers.end(), [&](const auto& head) { return head.hash == hash; }))
        return;
    if (p.headers.size() == 16)
        p.headers.pop_front();
    p.headers.push_back({n, hash, block.text("$.parentHash")});
}
std::string HistoryPrefetch::request(std::string_view method, std::string_view params) {
    if (auto value = impl_->take({std::string(method), std::string(params)}))
        return std::move(*value);
    return impl_->node.request(method, params);
}
std::vector<std::string> HistoryPrefetch::batch(const Calls& calls) {
    std::vector<std::string> values(calls.size());
    std::vector<std::size_t> slots;
    Calls remaining;
    for (std::size_t i = 0; i < calls.size(); ++i) {
        if (auto value = impl_->take(calls[i]))
            values[i] = std::move(*value);
        else {
            slots.push_back(i);
            remaining.push_back(calls[i]);
        }
    }
    if (!remaining.empty()) {
        auto replies = impl_->node.batch(remaining);
        for (std::size_t i = 0; i < slots.size(); ++i)
            values[slots[i]] = std::move(replies[i]);
    }
    return values;
}
std::uint64_t HistoryPrefetch::hits() const {
    return impl_->hits;
}
}
