/// @file
/// @brief FR-MODE-01…08, FR-DATA-01/03/06. Единый адаптер Aave для сети, записи и истории.
#include "aave_store.hpp"
#include "aave_quotes.hpp"
#include "checkpoint_journal.hpp"
#include "run_backtest.hpp"
#include "run_journal.hpp"
#include <chrono>
#include <iostream>
#include <sstream>
#include <set>
#include <thread>
#include <unistd.h>
#include <cstdlib>

namespace defi_risk {
namespace {
using namespace aave;
std::string height(std::uint64_t n) {
    std::ostringstream out;
    out << "0x" << std::hex << n;
    return out.str();
}
std::string block_json(EthereumRpc& read, std::uint64_t n) {
    auto raw = read.request("eth_getBlockByNumber", "[" + json_string(height(n)) + ",false]");
    if (header(JsonDocument(raw)).number != n)
        throw std::invalid_argument("Ethereum вернул другую высоту блока");
    return raw;
}
void wait_node() {
    for (int i = 0; i < 10 && !stop_requested(); ++i)
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
}
/// Ethereum mainnet, с повторным запросом к резервному узлу только по тому же хешу.
class Nodes {
    std::vector<std::unique_ptr<EthereumRpc>> nodes_;
    std::vector<std::optional<bool>> chain_;
    std::size_t current_{};

public:
    explicit Nodes(const std::string& urls) {
        std::istringstream list(urls);
        std::string url;
        while (std::getline(list, url, ',')) {
            const auto first = url.find_first_not_of(" \t"), last = url.find_last_not_of(" \t");
            if (first == std::string::npos)
                throw std::invalid_argument("Пустой адрес RPC Aave");
            nodes_.push_back(std::make_unique<EthereumRpc>(url.substr(first, last - first + 1)));
        }
        if (nodes_.empty())
            throw std::invalid_argument("Требуется узел Ethereum");
        chain_.resize(nodes_.size());
    }
    template <class Read> auto with_node(Read request) -> decltype(request(*nodes_.front())) {
        std::string issue;
        for (std::size_t i = 0; i < nodes_.size(); ++i) {
            auto k = (current_ + i) % nodes_.size();
            try {
                if (!chain_[k])
                    chain_[k] =
                        uint_hex(JsonDocument(nodes_[k]->request("eth_chainId", "[]")).text("$")) == 1;
                if (!*chain_[k])
                    continue;
                auto result = request(*nodes_[k]);
                current_ = k;
                return result;
            } catch (const RpcError& error) {
                issue = error.what();
            }
        }
        if (issue.empty())
            throw std::invalid_argument("Среди узлов Aave нет Ethereum mainnet");
        throw RpcError(issue);
    }
    std::string read(std::string_view m, std::string_view p) {
        return with_node([&](EthereumRpc& node) {
            return m == "eth_chainId" ? std::string("\"0x1\"") : node.request(m, p);
        });
    }
    using Calls = std::vector<std::pair<std::string, std::string>>;
    std::vector<std::string> batch(const Calls& calls) {
        try {
            return with_node([&](EthereumRpc& node) { return node.batch(calls); });
        } catch (const RpcError&) {
            // Узел может разрешать только одиночные запросы. Все параметры сохраняют исходный хеш.
            std::vector<std::string> out;
            for (const auto& [method, params] : calls)
                out.push_back(read(method, params));
            return out;
        }
    }
};
std::string quote_key(const QuoteRequest& q) {
    return q.block.hash + "/" + std::to_string(static_cast<unsigned>(q.leg)) + "/" + q.amount_in.str();
}
std::string encode_quote(const QuoteResponse& q) {
    auto field = [](const std::optional<U>& n) { return n ? json_string(n->str()) : "null"; };
    return "[" + field(q.amount_out) + "," + field(q.oracle_amount_out) + "," +
           (q.pool_missing ? "true" : "false") + "," + json_string(q.included_costs.protocol_fee.str()) +
           "," + json_string(q.included_costs.slippage.str()) + "]";
}
QuoteResponse decode_quote(const std::string& saved) {
    JsonDocument j(saved);
    QuoteResponse q;
    if (j.value("$[0]") != "null")
        q.amount_out = U(j.text("$[0]"));
    if (j.value("$[1]") != "null")
        q.oracle_amount_out = U(j.text("$[1]"));
    q.pool_missing = j.value("$[2]") == "true";
    q.included_costs.protocol_fee = U(j.text("$[3]"));
    q.included_costs.slippage = U(j.text("$[4]"));
    return q;
}
QuoteResponse checked_quote(Quotes& quotes, const QuoteRequest& request, const std::string& pt) {
    try {
        return quotes.get(request, pt);
    } catch (const std::exception& e) {
        std::cerr << "Котировка Aave недоступна на блоке " << request.block.number << ": " << e.what()
                  << '\n';
        return {};
    }
}
/// Перед сетевым продолжением воспроизводит сохранённый префикс на тех же входных данных.
class Stream {
    const RunSettings& s_;
    Store& db_;
    Nodes* nodes_;
    const std::string pt_;
    Store::Rows deliveries_;
    std::size_t pos_{};
    std::map<std::uint64_t, std::string> heads_;
    bool interrupted_{};
    EthereumRpc read_;
    Quotes quotes_;
    std::map<std::string, std::string> cache_;
    std::optional<std::string> saved(const std::string& key) {
        if (auto found = cache_.find(key); found != cache_.end())
            return found->second;
        auto old = db_.query("SELECT result FROM rpc WHERE key=?", {key});
        if (!old.empty())
            return cache_[key] = old[0][0];
        return {};
    }
    void remember(const std::string& key, const std::string& answer) {
        db_.query("INSERT INTO rpc VALUES (?,?)", {key, answer});
        cache_[key] = answer;
    }
    std::string read(std::string_view m, std::string_view p) {
        const auto key = db_.key(m, p);
        if (auto hit = saved(key))
            return *hit;
        if (!nodes_)
            throw std::invalid_argument("В записи Aave отсутствует ответ " + std::string(m));
        auto answer = nodes_->read(m, p);
        remember(key, answer);
        return answer;
    }
    std::vector<std::string> read_batch(const Nodes::Calls& calls) {
        Nodes::Calls missing;
        std::vector<std::string> keys;
        std::set<std::string> pending;
        for (const auto& [method, params] : calls) {
            keys.push_back(db_.key(method, params));
            const auto& key = keys.back();
            if (pending.contains(key) || saved(key))
                continue;
            if (!nodes_)
                throw std::invalid_argument("В записи Aave отсутствует ответ " + method);
            pending.insert(key);
            missing.emplace_back(method, params);
        }
        if (!missing.empty()) {
            auto replies = nodes_->batch(missing);
            for (std::size_t i = 0; i < missing.size(); ++i)
                remember(db_.key(missing[i].first, missing[i].second), replies[i]);
        }
        std::vector<std::string> answers;
        for (const auto& key : keys)
            answers.push_back(cache_.at(key));
        return answers;
    }
    AavePoint deliver(const std::string& kind, const std::string& raw, bool fresh) {
        const auto b = header(JsonDocument(raw));
        AavePoint p;
        p.block = b;
        if (kind == "block") {
            if (!heads_.empty() && (heads_.rbegin()->first + 1 != b.number ||
                                    header(JsonDocument(heads_.rbegin()->second)).hash != b.parent_hash))
                throw std::invalid_argument("Запись Aave содержит несмежные блоки");
            if (heads_.empty() && s_.mode != "live") {
                const auto reserve = call(read_, b.hash, kPool, "35ea6a75", {uint_hex(pt_)}, 15);
                if (reserve[8] == 0)
                    throw std::invalid_argument("Рынок " + s_.market + " не найден на блоке " +
                                                std::to_string(b.number));
                if (call(read_, b.hash, pt_, "e184c9be")[0] <= U(b.timestamp))
                    throw std::invalid_argument("Открытие Aave: срок погашения PT наступил на блоке " +
                                                std::to_string(b.number));
            }
            p = observe(read_, b, pt_, s_.account);
            heads_[b.number] = raw;
        } else {
            auto it = heads_.find(b.number);
            if (it == heads_.end() || header(JsonDocument(it->second)).hash != b.hash)
                throw std::invalid_argument("Отсутствует опорный блок сообщения Aave");
            if (kind == "reorg") {
                p.kind = EventKind::reorg;
                heads_.erase(std::next(it), heads_.end());
            } else if (kind == "interrupted")
                p.kind = EventKind::interrupted;
            else if (kind == "recovered")
                p.kind = EventKind::recovered;
            else
                throw std::invalid_argument("Неизвестное событие записи Aave");
            interrupted_ = kind != "recovered";
        }
        if (fresh)
            db_.query("INSERT INTO delivery(kind,header) VALUES (?,?)", {kind, raw});
        return p;
    }

public:
    Stream(const RunSettings& s, Store& db, Nodes* n)
        : s_(s), db_(db), nodes_(n), pt_(hex(s.market.substr(8), 20)),
          deliveries_(db_.query("SELECT kind,header FROM delivery ORDER BY id")),
          read_([this](auto m, auto p) { return read(m, p); },
                [this](const auto& calls) { return read_batch(calls); }),
          quotes_(read_) {}
    QuoteResponse quote(const QuoteRequest& q) {
        auto key = quote_key(q);
        auto old = db_.query("SELECT result FROM quotes WHERE key=?", {key});
        if (!old.empty())
            return decode_quote(old[0][0]);
        auto result = checked_quote(quotes_, q, pt_);
        if (nodes_)
            db_.query("INSERT INTO quotes VALUES (?,?)", {key, encode_quote(result)});
        return result;
    }
    std::optional<AavePoint> next() {
        cache_.clear();
        if (pos_ < deliveries_.size()) {
            auto& row = deliveries_[pos_++];
            return deliver(row[0], row[1], false);
        }
        if (!nodes_)
            return {};
        EthereumRpc network([&](auto m, auto p) { return nodes_->read(m, p); });
        while (!stop_requested()) {
            try {
                const auto head = u64(uint_hex(scalar(network, "eth_blockNumber", "[]")));
                const auto next = heads_.empty() ? head : std::min(head, heads_.rbegin()->first + 1);
                const auto raw = block_json(network, next);
                const auto b = header(JsonDocument(raw));
                if (heads_.empty())
                    return deliver("block", raw, true);
                const auto tip = header(JsonDocument(heads_.rbegin()->second));
                if (b.number == tip.number && b.hash == tip.hash) {
                    if (interrupted_)
                        return deliver("recovered", raw, true);
                    wait_node();
                    continue;
                }
                if (b.number == tip.number + 1 && b.parent_hash == tip.hash)
                    return deliver("block", raw, true);
                for (auto it = heads_.upper_bound(std::min(tip.number, next)); it != heads_.begin();) {
                    --it;
                    if (header(JsonDocument(block_json(network, it->first))).hash ==
                        header(JsonDocument(it->second)).hash)
                        return deliver("reorg", it->second, true);
                }
                throw std::invalid_argument("Реорганизация глубже начального снимка Aave");
            } catch (const RpcError& e) {
                if (stop_requested())
                    return {};
                if (!interrupted_ && !heads_.empty())
                    return deliver("interrupted", heads_.rbegin()->second, true);
                std::cerr << "Ожидание RPC Aave: " << e.what() << '\n';
                wait_node();
            }
        }
        return {};
    }
};
int legacy_run(const RunSettings& s, Store& db) {
    std::string version, digest, provenance;
    auto source = db.legacy(s, version, digest, provenance);
    const auto pt = hex(s.market.substr(8), 20);
    std::map<std::string, std::string> responses;
    EthereumRpc read([&](auto m, auto p) {
        auto key = db.key(m, p);
        auto i = responses.find(key);
        if (i == responses.end())
            throw std::invalid_argument("Нет запроса в архиве Aave: " + key);
        return i->second;
    });
    Quotes quotes(read);
    std::size_t idx = 0;
    std::optional<BlockRef> prior;
    const bool rpc = provenance == "fixed_aave_rpc";
    std::function<QuoteResponse(const QuoteRequest&)> quote;
    if (rpc)
        quote = [&](const auto& q) { return checked_quote(quotes, q, pt); };
    return run_aave_points(
        s, version, digest,
        [&]() -> std::optional<AavePoint> {
            if (idx == source.size())
                return {};
            JsonDocument row(source[idx++][1]);
            if (!rpc)
                return snapshot(row, s.mode == "live", provenance == "synthetic_aave");
            db.extend(row, responses);
            const auto b = header(JsonDocument(block_json(read, u64(U(row.value("$.number"))))));
            if (row.text("$.hash") != b.hash ||
                (prior && (b.number != prior->number + 1 || b.parent_hash != prior->hash)))
                throw std::invalid_argument("Непоследовательные блоки архива Aave");
            prior = b;
            return observe(read, b, pt, "");
        },
        provenance, quote);
}
} // namespace
int run_aave(const RunSettings& s) {
    if (s.period)
        throw std::invalid_argument("Архив Aave не подтверждает покрытие указанного периода UTC. Загрузите "
                                    "полную историю для этих дат.");
    const bool replay =
        s.mode == "backtest" || (!s.recording.empty() && std::filesystem::exists(s.recording));
    const auto source = s.journal.string() + ".source.sqlite";
    SourceLease lease(replay ? "" : source);
    const auto path =
        replay ? (s.recording.empty() ? s.dataset : s.recording) : std::filesystem::path(source);
    std::string digest, provenance = "ethereum_rpc", version = "ethereum-mainnet";
    int status{};
    bool captured = false;
    const bool fresh = !replay && std::filesystem::file_size(path) == 0;
    try {
        Store db(path, !replay);
        if (replay && !db.has("aave_tape"))
            return legacy_run(s, db);
        std::unique_ptr<Nodes> network;
        if (replay) {
            db.verify_tape(s);
            digest = db.query("SELECT digest FROM aave_tape")[0][0];
            provenance = "paper_recording";
        } else {
            db.initialize(s);
            network = std::make_unique<Nodes>(s.rpc);
        }
        Stream feed(s, db, network.get());
        status = run_aave_points(
            s, version, replay ? digest : "-", [&] { return feed.next(); }, provenance,
            [&](const auto& q) { return feed.quote(q); });
        captured = !replay && !db.query("SELECT 1 FROM delivery LIMIT 1").empty();
        if (captured && !s.recording.empty() && status == 0)
            db.seal();
    } catch (...) {
        // До подтверждения первой позиции новая БД не содержит возобновляемого прогона.
        if (fresh && !std::filesystem::exists(s.journal.string() + ".checkpoint.sqlite"))
            lease.finish();
        throw;
    }
    if (!replay && status == 0 && !std::filesystem::exists(s.journal.string() + ".checkpoint.sqlite")) {
        // Публикация не перезаписывает чужой файл и не оставляет частично записанный архив.
        if (captured && !s.recording.empty()) {
            auto temp = s.recording;
            temp += ".saving-XXXXXX";
            auto name = temp.string();
            int fd = mkstemp(name.data());
            if (fd < 0)
                throw std::runtime_error("Не удалось подготовить файл записи Aave");
            close(fd);
            try {
                std::filesystem::copy_file(source, name, std::filesystem::copy_options::overwrite_existing);
                std::filesystem::create_hard_link(name, s.recording);
                std::filesystem::remove(name);
            } catch (...) {
                std::filesystem::remove(name);
                throw;
            }
        }
        lease.finish();
    }
    return status;
}

int run_aave_history(const RunSettings& s, EthereumRpc& rpc, std::uint64_t first, std::uint64_t last,
                     const std::string& version, const std::string& digest) {
    // Для цены газа допускается архив с проекцией блока на поля транзакций, нужные для медианы.
    auto gas_block = [](std::string_view method, std::string_view params) {
        return method == "eth_getBlockByHash" && params.ends_with(",true]");
    };
    EthereumRpc read(
        [&](auto method, auto params) {
            return rpc.request(gas_block(method, params) ? "dre_gasBlock" : method, params);
        },
        [&](const Nodes::Calls& calls) {
            auto historical = calls;
            for (auto& [method, params] : historical)
                if (gas_block(method, params))
                    method = "dre_gasBlock";
            return rpc.batch(historical);
        });
    if (s.mode != "backtest" || first == 0 || last < first || last == UINT64_MAX ||
        uint_hex(scalar(read, "eth_chainId", "[]")) != 1)
        throw std::invalid_argument("Недопустимый диапазон истории Aave Ethereum");
    auto at = [&](std::uint64_t n) { return header(JsonDocument(block_json(read, n))); };
    auto left = at(first), right = at(last);
    if (s.period) {
        auto before = at(first - 1), after = at(last + 1);
        if (before.hash != left.parent_hash || after.parent_hash != right.hash ||
            before.timestamp >= s.period->begin || left.timestamp < s.period->begin ||
            right.timestamp >= s.period->end || after.timestamp < s.period->end)
            throw std::invalid_argument("Архив Aave не покрывает указанный период UTC");
    }
    const auto pt = hex(s.market.substr(8), 20);
    Quotes quotes(read);
    std::uint64_t n = first;
    std::optional<BlockRef> previous;
    return run_aave_points(
        s, version, digest,
        [&]() -> std::optional<AavePoint> {
            if (n > last)
                return {};
            const auto b = at(n++);
            if ((previous && b.parent_hash != previous->hash) || (b.number == first && b.hash != left.hash) ||
                (b.number == last && b.hash != right.hash))
                throw std::invalid_argument("Непоследовательные блоки истории Aave");
            previous = b;
            return observe(read, b, pt, "");
        },
        "fixed_aave_rpc", [&](const auto& q) { return checked_quote(quotes, q, pt); }, true);
}
} // namespace defi_risk
