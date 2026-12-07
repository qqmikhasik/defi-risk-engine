/// @file
/// @brief FR-MODE-01, FR-DATA-06. Исторические RPC-запросы в SQLite, сжатие отдельных ответов.
#include "history_store.hpp"
#include "run_backtest.hpp"
#include <array>
#include <climits>
#include <charconv>
#include <fstream>
#include <iostream>
#include <optional>
#include <stdexcept>
#include <sys/stat.h>

/// @cond INTERNAL
extern "C" {
struct sqlite3;
struct sqlite3_stmt;
int sqlite3_open_v2(const char*, sqlite3**, int, const char*);
int sqlite3_close(sqlite3*);
const char* sqlite3_errmsg(sqlite3*);
int sqlite3_exec(sqlite3*, const char*, int (*)(void*, int, char**, char**), void*, char**);
int sqlite3_prepare_v2(sqlite3*, const char*, int, sqlite3_stmt**, const char**);
int sqlite3_bind_text(sqlite3_stmt*, int, const char*, int, void (*)(void*));
int sqlite3_bind_blob(sqlite3_stmt*, int, const void*, int, void (*)(void*));
int sqlite3_bind_int64(sqlite3_stmt*, int, long long);
int sqlite3_step(sqlite3_stmt*);
int sqlite3_changes(sqlite3*);
int sqlite3_finalize(sqlite3_stmt*);
int sqlite3_column_bytes(sqlite3_stmt*, int);
long long sqlite3_column_int64(sqlite3_stmt*, int);
const unsigned char* sqlite3_column_text(sqlite3_stmt*, int);
const void* sqlite3_column_blob(sqlite3_stmt*, int);
unsigned long compressBound(unsigned long);
int compress2(unsigned char*, unsigned long*, const unsigned char*, unsigned long, int);
int uncompress(unsigned char*, unsigned long*, const unsigned char*, unsigned long);
struct evp_md_ctx_st;
struct evp_md_st;
struct engine_st;
evp_md_ctx_st* EVP_MD_CTX_new();
void EVP_MD_CTX_free(evp_md_ctx_st*);
const evp_md_st* EVP_sha256();
int EVP_DigestInit_ex(evp_md_ctx_st*, const evp_md_st*, engine_st*);
int EVP_DigestUpdate(evp_md_ctx_st*, const void*, std::size_t);
int EVP_DigestFinal_ex(evp_md_ctx_st*, unsigned char*, unsigned int*);
}

/// @endcond

namespace defi_risk {
namespace {
using Db = std::unique_ptr<sqlite3, decltype(&sqlite3_close)>;
using Stmt = std::unique_ptr<sqlite3_stmt, decltype(&sqlite3_finalize)>;
constexpr int kRow = 100, kDone = 101;
constexpr long long kMaxSize = 32 * 1024 * 1024;
void fail(sqlite3* db) {
    throw std::runtime_error(std::string("Ошибка SQLite архива: ") + sqlite3_errmsg(db));
}
void exec(sqlite3* db, const char* sql) {
    if (sqlite3_exec(db, sql, nullptr, nullptr, nullptr) != 0)
        fail(db);
}
Stmt prepare(sqlite3* db, const char* sql) {
    sqlite3_stmt* s{};
    const auto result = sqlite3_prepare_v2(db, sql, -1, &s, nullptr);
    Stmt statement(s, sqlite3_finalize);
    if (result != 0)
        fail(db);
    return statement;
}
void bind_text(sqlite3* db, sqlite3_stmt* s, int i, std::string_view text) {
    if (text.size() > INT_MAX ||
        sqlite3_bind_text(s, i, text.data(), static_cast<int>(text.size()), nullptr) != 0)
        fail(db);
}
std::string compact_value(std::string_view value) {
    if (value.size() < 512)
        return std::string(value);
    unsigned long size = compressBound(value.size());
    std::string out(size, '\0');
    if (compress2(reinterpret_cast<unsigned char*>(out.data()), &size,
                  reinterpret_cast<const unsigned char*>(value.data()), value.size(), 1) != 0)
        throw std::runtime_error("Не удалось сжать ответ Ethereum");
    if (size >= value.size())
        return std::string(value);
    out.resize(size);
    return out;
}

std::string gas_view(std::string_view raw, std::string_view params) {
    JsonDocument block(raw), request(params);
    const auto hash = block.text("$.hash");
    if (hash != request.text("$[0]"))
        throw RpcError("Блок для цены газа относится к другому хешу");
    const auto hashes = block.texts("$.transactions", "$.hash");
    const auto prices = block.texts("$.transactions", "$.gasPrice");
    const auto indices = block.texts("$.transactions", "$.transactionIndex");
    std::string view = "{\"_dre_projection\":\"gas-transactions-v1\",\"hash\":" + json_string(hash);
    for (const std::string field : {"number", "timestamp", "parentHash"})
        view += "," + json_string(field) + ":" + json_string(block.text("$." + field));
    view += ",\"transactions\":[";
    for (std::size_t i = 0; i < hashes.size(); ++i) {
        char hex[2 * sizeof(std::size_t)];
        auto [end, error] = std::to_chars(hex, hex + sizeof hex, i, 16);
        if (error != std::errc{} || indices.at(i) != "0x" + std::string(hex, end))
            throw RpcError("Нарушен порядок транзакций в блоке для стоимости газа");
        if (i)
            view += ',';
        view += "{\"hash\":" + json_string(hashes[i]) + ",\"transactionIndex\":" + json_string(indices[i]) +
                ",\"gasPrice\":" + json_string(prices.at(i)) + "}";
    }
    return view + "]}";
}

void observe_gas_header(const HistoryGasSource& gas, std::string_view method, std::string_view raw) {
    if (!gas.observe_header || method != "eth_getBlockByNumber")
        return;
    const auto number = JsonDocument(raw).text("$.number");
    std::uint64_t height{};
    if (!number.starts_with("0x"))
        throw RpcError("Нет Ethereum-высоты для проверки цен газа");
    const auto [end, ec] = std::from_chars(number.data() + 2, number.data() + number.size(), height, 16);
    if (ec != std::errc{} || end != number.data() + number.size())
        throw RpcError("Некорректная высота Ethereum");
    gas.observe_header(height, raw);
}

std::string immutable_uri(const std::filesystem::path& path) {
    constexpr char hex[] = "0123456789ABCDEF";
    std::string result = "file:";
    for (unsigned char c : std::filesystem::absolute(path).string()) {
        if (c == '/' || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
            c == '-' || c == '_' || c == '.')
            result += static_cast<char>(c);
        else {
            result += '%';
            result += hex[c >> 4];
            result += hex[c & 15];
        }
    }
    return result + "?immutable=1";
}
}

/// @cond INTERNAL
struct HistoryStore::Impl {
    Db db{nullptr, sqlite3_close};
    bool writable{};
    std::uint64_t downloads{};
    unsigned pending{};
    std::uint64_t reused{};
    std::string first_missing_method;

    std::optional<std::string> lookup(std::string_view method, std::string_view params) const {
        auto s = prepare(db.get(), "SELECT size,payload FROM responses WHERE method=? AND params=?");
        bind_text(db.get(), s.get(), 1, method);
        bind_text(db.get(), s.get(), 2, params);
        const auto rc = sqlite3_step(s.get());
        if (rc == kDone)
            return {};
        if (rc != kRow)
            fail(db.get());
        const auto n = sqlite3_column_int64(s.get(), 0);
        const auto bytes = sqlite3_column_bytes(s.get(), 1);
        const auto* data = static_cast<const unsigned char*>(sqlite3_column_blob(s.get(), 1));
        if (n <= 0 || n > kMaxSize || bytes <= 0 || bytes > n || !data)
            throw std::invalid_argument("Повреждён размер ответа в историческом архиве");
        if (bytes == n) {
            std::string value(reinterpret_cast<const char*>(data), bytes);
            if (value == "!revert")
                throw ContractRevert("eth_call: в архиве зафиксирован EVM revert");
            return value;
        }
        unsigned long expanded = static_cast<unsigned long>(n);
        std::string out(expanded, '\0');
        if (uncompress(reinterpret_cast<unsigned char*>(out.data()), &expanded, data, bytes) != 0 ||
            expanded != static_cast<unsigned long>(n))
            throw std::invalid_argument("Повреждено содержимое исторического архива");
        return out;
    }
    void put(std::string_view method, std::string_view params, const std::string& value) {
        if (!writable || value.empty() || value.size() > kMaxSize)
            throw std::invalid_argument("Непригодный ответ для архива");
        if (value != "!revert")
            validate_pinned_reply(method, params, value);
        const auto packed = compact_value(value);
        if (!pending)
            exec(db.get(), "BEGIN IMMEDIATE");
        auto s =
            prepare(db.get(), "INSERT INTO responses VALUES(?,?,?,?) ON CONFLICT(method,params) DO NOTHING");
        bind_text(db.get(), s.get(), 1, method);
        bind_text(db.get(), s.get(), 2, params);
        if (sqlite3_bind_int64(s.get(), 3, static_cast<long long>(value.size())) != 0 ||
            sqlite3_bind_blob(s.get(), 4, packed.data(), static_cast<int>(packed.size()), nullptr) != 0 ||
            sqlite3_step(s.get()) != kDone)
            fail(db.get());
        const bool inserted = sqlite3_changes(db.get()) != 0;
        if (inserted)
            ++downloads;
        if (++pending >= 128)
            flush();
        if (inserted && downloads % 1000 == 0)
            std::cerr << "Сохранено ответов RPC за этот запуск: " << downloads << '\n';
    }
    void flush() {
        if (pending) {
            exec(db.get(), "COMMIT");
            pending = 0;
        }
    }
};

/// @endcond

HistoryStore::HistoryStore(const std::filesystem::path& path, bool capture)
    : impl_(std::make_unique<Impl>()) {
    const bool exists = std::filesystem::exists(path);
    if (std::filesystem::is_symlink(std::filesystem::symlink_status(path)))
        throw std::invalid_argument("Путь к базе архива должен указывать на обычный файл");
    if (exists &&
        (!std::filesystem::is_regular_file(path) || (capture && std::filesystem::hard_link_count(path) != 1)))
        throw std::invalid_argument("Кеш должен быть отдельным обычным файлом");
    const auto name = capture ? path.string() : immutable_uri(path);
    sqlite3* raw{};
    const auto opened = sqlite3_open_v2(name.c_str(), &raw, capture ? 6 : 65, nullptr);
    impl_->db.reset(raw);
    if (opened != 0)
        throw std::runtime_error("Не удалось открыть архив " + path.string());
    impl_->writable = capture;
    exec(raw, "PRAGMA trusted_schema=OFF");
    if (capture && !exists) {
        exec(raw,
             "BEGIN; PRAGMA application_id=1146242355;"
             "CREATE TABLE metadata(key TEXT PRIMARY KEY,value TEXT NOT NULL) WITHOUT ROWID;"
             "CREATE TABLE responses(method TEXT,params TEXT,size INTEGER NOT NULL,payload BLOB NOT NULL,"
             "PRIMARY KEY(method,params)) WITHOUT ROWID; COMMIT;");
    }
    auto id = prepare(raw, "PRAGMA application_id");
    if (sqlite3_step(id.get()) != kRow || sqlite3_column_int64(id.get(), 0) != 1146242355)
        throw std::invalid_argument("Файл не является архивом истории DeFi Risk Engine");
}
HistoryStore::~HistoryStore() = default;
void HistoryStore::flush() {
    impl_->flush();
}
std::uint64_t HistoryStore::downloads() const {
    return impl_->downloads - impl_->reused;
}

void HistoryStore::identify(const std::string& key, const std::string& value) {
    auto* db = impl_->db.get();
    if (impl_->writable) {
        auto s = prepare(db, "INSERT INTO metadata VALUES(?,?) ON CONFLICT(key) DO NOTHING");
        bind_text(db, s.get(), 1, key);
        bind_text(db, s.get(), 2, value);
        if (sqlite3_step(s.get()) != kDone)
            fail(db);
    }
    if (meta(key) != value)
        throw std::invalid_argument("Архив относится к другим параметрам: " + key);
}
std::string HistoryStore::meta(const std::string& key) const {
    auto* db = impl_->db.get();
    auto s = prepare(db, "SELECT value FROM metadata WHERE key=?");
    bind_text(db, s.get(), 1, key);
    const auto rc = sqlite3_step(s.get());
    if (rc != kRow)
        throw std::invalid_argument("В архиве нет обязательного поля " + key);
    const auto* val = sqlite3_column_text(s.get(), 0);
    if (!val)
        throw std::invalid_argument("Пустое значение метаданных " + key);
    return std::string(reinterpret_cast<const char*>(val), sqlite3_column_bytes(s.get(), 0));
}

void HistoryStore::check_offline_reads() const {
    if (!impl_->first_missing_method.empty())
        throw RpcError("В автономном архиве отсутствует обязательное чтение " + impl_->first_missing_method);
}

std::uint64_t HistoryStore::reused() const {
    return impl_->reused;
}

EthereumRpc HistoryStore::reader(EthereumRpc* upstream, const HistoryStore* prior, HistoryGasSource gas) {
    if (prior && (!upstream || prior->impl_->writable))
        throw std::logic_error("Повторное использование требует финализированного архива");
    auto lookup = [this, prior, gas, upstream](std::string_view method,
                                               std::string_view params) -> std::optional<std::string> {
        // Ранее подготовленные базы содержат полные блоки. Они покрывают проекцию
        // gas, обратная подстановка частичного блока на место полного запрещена.
        auto from = [&](const Impl& store) {
            auto hit = store.lookup(method, params);
            if (!hit && method == "dre_gasBlock")
                hit = store.lookup("eth_getBlockByHash", params);
            return hit;
        };
        auto current = from(*impl_);
        if (current) {
            try {
                validate_pinned_reply(method, params, *current);
                return current;
            } catch (const std::exception&) {
                if (!upstream)
                    throw;
                // В прежней незавершённой базе мог оказаться ответ другой высоты.
                // Исправляем только свой staging под блокировкой, эталонный источник неизменяем.
                auto s = prepare(impl_->db.get(), "DELETE FROM responses WHERE method=? AND params=?");
                bind_text(impl_->db.get(), s.get(), 1, method);
                bind_text(impl_->db.get(), s.get(), 2, params);
                if (sqlite3_step(s.get()) != kDone)
                    fail(impl_->db.get());
            }
        }
        if (!prior && !(method == "dre_gasBlock" && gas.read))
            return {};
        std::optional<std::string> previous;
        try {
            if (prior)
                previous = from(*prior->impl_);
        } catch (const ContractRevert&) {
            impl_->put(method, params, "!revert");
            ++impl_->reused;
            throw;
        }
        if (previous) {
            impl_->put(method, params, *previous);
            ++impl_->reused;
        }
        if (!previous && method == "dre_gasBlock" && gas.read) {
            previous = gas.read(params);
            if (previous)
                impl_->put(method, params, *previous);
        }
        return previous;
    };
    if (upstream && !impl_->writable)
        throw std::logic_error("Архив открыт только для чтения");
    auto require_source = [this, upstream](std::string_view method) {
        if (upstream)
            return;
        if (impl_->first_missing_method.empty())
            impl_->first_missing_method = method;
        throw RpcError("В архиве нет чтения " + std::string(method) +
                       " для выбранных параметров. Подготовьте архив для этого периода, капитала и LTV.");
    };
    auto single = [this, upstream, require_source, lookup, gas](std::string_view method,
                                                                std::string_view params) {
        if (auto hit = lookup(method, params)) {
            observe_gas_header(gas, method, *hit);
            return *hit;
        }
        require_source(method);
        try {
            auto value = upstream->request(method, params);
            if (method == "dre_gasBlock")
                value = gas_view(value, params);
            observe_gas_header(gas, method, value);
            impl_->put(method, params, value);
            return value;
        } catch (const ContractRevert&) {
            impl_->put(method, params, "!revert");
            throw;
        }
    };
    auto group = [this, upstream, require_source, lookup, gas,
                  single](const std::vector<std::pair<std::string, std::string>>& calls) {
        std::vector<std::string> values(calls.size());
        std::vector<std::size_t> misses;
        std::vector<std::pair<std::string, std::string>> outbound;
        for (std::size_t i = 0; i < calls.size(); ++i) {
            const auto& [m, p] = calls[i];
            if (auto hit = lookup(m, p))
                values[i] = std::move(*hit);
            else {
                require_source(m);
                misses.push_back(i);
                outbound.push_back(calls[i]);
            }
        }
        if (!misses.empty()) {
            std::vector<std::string> replies;
            try {
                replies = upstream->batch(outbound);
            } catch (const RpcError&) {
                if (stop_requested())
                    throw;
                // У пакетной ошибки нет полного набора результатов. Записываем каждый
                // запрос отдельно, чтобы автономный повтор воспроизвёл и EVM revert.
                for (std::size_t j = 0; j < outbound.size(); ++j)
                    values[misses[j]] = single(outbound[j].first, outbound[j].second);
            }
            for (std::size_t j = 0; j < replies.size(); ++j) {
                const auto i = misses[j];
                if (calls[i].first == "dre_gasBlock")
                    replies[j] = gas_view(replies[j], calls[i].second);
                impl_->put(calls[i].first, calls[i].second, replies[j]);
                values[i] = std::move(replies[j]);
            }
        }
        for (std::size_t i = 0; i < calls.size(); ++i)
            observe_gas_header(gas, calls[i].first, values[i]);
        return values;
    };
    return EthereumRpc(std::move(single), std::move(group));
}

std::string history_file_digest(const std::filesystem::path& path) {
    std::ifstream input(path, std::ios::binary);
    if (!input)
        throw std::invalid_argument("Не найден архив истории " + path.string());
    std::unique_ptr<evp_md_ctx_st, decltype(&EVP_MD_CTX_free)> hash(EVP_MD_CTX_new(), EVP_MD_CTX_free);
    if (!hash || EVP_DigestInit_ex(hash.get(), EVP_sha256(), nullptr) != 1)
        throw std::runtime_error("Ошибка SHA-256");
    std::array<char, 64 * 1024> buffer;
    while (input) {
        input.read(buffer.data(), buffer.size());
        if (EVP_DigestUpdate(hash.get(), buffer.data(), static_cast<std::size_t>(input.gcount())) != 1)
            throw std::runtime_error("Ошибка SHA-256 архива");
    }
    if (!input.eof() || input.bad())
        throw std::runtime_error("Не удалось прочитать весь архив");
    unsigned char digest[32];
    unsigned int count{};
    if (EVP_DigestFinal_ex(hash.get(), digest, &count) != 1 || count != 32)
        throw std::runtime_error("Ошибка SHA-256");
    constexpr char hex[] = "0123456789abcdef";
    std::string out;
    for (auto byte : digest) {
        out += hex[byte >> 4];
        out += hex[byte & 15];
    }
    return out;
}
}
