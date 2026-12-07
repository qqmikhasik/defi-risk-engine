/// @file
/// @brief FR-DATA-03/06, FR-MODE-08. Версия, происхождение и неизменность входов Aave.
#include "aave_store.hpp"
#include <array>
#include <limits>
#include <memory>

/// @cond INTERNAL
extern "C" {
struct sqlite3_stmt;
int sqlite3_open_v2(const char*, sqlite3**, int, const char*);
int sqlite3_close(sqlite3*);
const char* sqlite3_errmsg(sqlite3*);
int sqlite3_prepare_v2(sqlite3*, const char*, int, sqlite3_stmt**, const char**);
int sqlite3_bind_text(sqlite3_stmt*, int, const char*, int, void (*)(void*));
int sqlite3_step(sqlite3_stmt*);
int sqlite3_column_count(sqlite3_stmt*);
const unsigned char* sqlite3_column_text(sqlite3_stmt*, int);
int sqlite3_column_bytes(sqlite3_stmt*, int);
int sqlite3_finalize(sqlite3_stmt*);
struct evp_md_ctx_st;
struct evp_md_st;
evp_md_ctx_st* EVP_MD_CTX_new();
void EVP_MD_CTX_free(evp_md_ctx_st*);
const evp_md_st* EVP_sha256();
int EVP_DigestInit_ex(evp_md_ctx_st*, const evp_md_st*, void*);
int EVP_DigestUpdate(evp_md_ctx_st*, const void*, std::size_t);
int EVP_DigestFinal_ex(evp_md_ctx_st*, unsigned char*, unsigned*);
}
/// @endcond
namespace defi_risk::aave {
namespace {
using Stmt = std::unique_ptr<sqlite3_stmt, decltype(&sqlite3_finalize)>;
Stmt prepare(sqlite3* db, const char* sql, const std::vector<std::string>& args = {}) {
    sqlite3_stmt* raw{};
    auto status = sqlite3_prepare_v2(db, sql, -1, &raw, nullptr);
    Stmt s(raw, sqlite3_finalize);
    if (status)
        throw std::invalid_argument("SQLite Aave: " + std::string(sqlite3_errmsg(db)));
    for (std::size_t i = 0; i < args.size(); ++i) {
        const auto& a = args[i];
        if (a.size() > std::numeric_limits<int>::max() ||
            sqlite3_bind_text(raw, static_cast<int>(i + 1), a.data(), static_cast<int>(a.size()), nullptr))
            throw std::runtime_error("Не передан параметр SQLite Aave");
    }
    return s;
}
std::string_view column(sqlite3_stmt* s, int i) {
    const auto* p = reinterpret_cast<const char*>(sqlite3_column_text(s, i));
    if (!p)
        throw std::invalid_argument("Неожиданный NULL в архиве Aave");
    return {p, static_cast<std::size_t>(sqlite3_column_bytes(s, i))};
}
class Digest {
    std::unique_ptr<evp_md_ctx_st, decltype(&EVP_MD_CTX_free)> state_{EVP_MD_CTX_new(), EVP_MD_CTX_free};

public:
    Digest() {
        if (!state_ || !EVP_DigestInit_ex(state_.get(), EVP_sha256(), nullptr))
            throw std::runtime_error("SHA-256 Aave");
    }
    void add(std::string_view s) {
        if (!EVP_DigestUpdate(state_.get(), s.data(), s.size()))
            throw std::runtime_error("SHA-256 Aave");
    }
    std::string finish() {
        unsigned n{};
        std::array<unsigned char, 32> bytes{};
        if (!EVP_DigestFinal_ex(state_.get(), bytes.data(), &n) || n != 32)
            throw std::runtime_error("SHA-256 Aave");
        std::string out;
        for (auto b : bytes) {
            out += "0123456789abcdef"[b / 16];
            out += "0123456789abcdef"[b % 16];
        }
        return out;
    }
};
std::string tape_identity(const RunSettings& s) {
    const auto market = "aave-v3:" + hex(s.market.substr(8), 20);
    const auto owner = s.mode == "live" ? "live/" + hex(s.account, 20) : "paper";
    return "aave-tape-v1/" + market + "/" + owner;
}
} // namespace
Store::Store(const std::filesystem::path& path, bool write) {
    if (sqlite3_open_v2(path.c_str(), &db_, (write ? 2 : 1) | 0x01000000, nullptr) != 0) {
        if (db_)
            sqlite3_close(db_);
        throw std::invalid_argument("Не удалось открыть SQLite Aave " + path.string());
    }
    try {
        query("PRAGMA trusted_schema=OFF");
        if (!write) {
            query("PRAGMA query_only=ON");
            query("BEGIN");
        }
    } catch (...) {
        sqlite3_close(db_);
        throw;
    }
}
Store::~Store() {
    sqlite3_close(db_);
}
Store::Rows Store::query(const char* sql, const std::vector<std::string>& args) const {
    auto s = prepare(db_, sql, args);
    Rows rows;
    int rc;
    while ((rc = sqlite3_step(s.get())) == 100) {
        auto& r = rows.emplace_back();
        for (int i = 0; i < sqlite3_column_count(s.get()); ++i)
            r.emplace_back(column(s.get(), i));
    }
    if (rc != 101)
        throw std::invalid_argument("SQLite Aave: " + std::string(sqlite3_errmsg(db_)));
    return rows;
}
bool Store::has(const std::string& table) const {
    return !query("SELECT 1 FROM sqlite_master WHERE type='table' AND name=?", {table}).empty();
}
void Store::initialize(const RunSettings& s) {
    if (!has("aave_tape")) {
        if (!query("SELECT name FROM sqlite_master LIMIT 1").empty())
            throw std::invalid_argument("Неизвестная контрольная точка Aave");
        query("BEGIN IMMEDIATE");
        query("CREATE TABLE aave_tape(identity TEXT NOT NULL,digest TEXT NOT NULL)");
        query("CREATE TABLE delivery(id INTEGER PRIMARY KEY,kind TEXT NOT NULL,header TEXT NOT NULL)");
        query("CREATE TABLE rpc(key TEXT PRIMARY KEY,result TEXT NOT NULL) WITHOUT ROWID");
        query("CREATE TABLE quotes(key TEXT PRIMARY KEY,result TEXT NOT NULL) WITHOUT ROWID");
        query("INSERT INTO aave_tape VALUES (?,'')", {tape_identity(s)});
        query("COMMIT");
    }
    if (query("SELECT identity FROM aave_tape") != Rows{{tape_identity(s)}})
        throw std::invalid_argument("Контрольная точка Aave относится к другому счёту или рынку");
}
std::string Store::fingerprint() const {
    Digest digest;
    for (auto sql :
         {"SELECT identity FROM aave_tape", "SELECT id,kind,header FROM delivery ORDER BY id",
          "SELECT key,result FROM rpc ORDER BY key", "SELECT key,result FROM quotes ORDER BY key"}) {
        digest.add(sql);
        auto s = prepare(db_, sql);
        int rc;
        while ((rc = sqlite3_step(s.get())) == 100) {
            for (int i = 0; i < sqlite3_column_count(s.get()); ++i) {
                auto v = column(s.get(), i);
                digest.add(std::to_string(v.size()));
                digest.add(":");
                digest.add(v);
            }
        }
        if (rc != 101)
            throw std::invalid_argument("Ошибка чтения записи Aave");
    }
    return digest.finish();
}
void Store::seal() {
    query("UPDATE aave_tape SET digest=?", {fingerprint()});
}
void Store::verify_tape(const RunSettings& s) {
    auto rows = query("SELECT identity,digest FROM aave_tape");
    if (rows.size() != 1 || rows[0][0] != tape_identity(s) || rows[0][1] != fingerprint())
        throw std::invalid_argument("Рынок, счёт или SHA-256 записи Aave не совпадает");
}
std::string Store::key(std::string_view m, std::string_view params) const {
    // В параметрах Ethereum объекты EIP-1898, фильтры и вызовы имеют только скалярные
    // значения и массивы. Верхний массив оставляем в исходном порядке, ключи объектов сортируем.
    static const char* sql = R"(SELECT CASE p.type WHEN 'object' THEN
      (SELECT '{'||coalesce(group_concat(json_quote(k)||':'||v,','),'')||'}' FROM
       (SELECT e.key AS k, p.value -> e.fullkey AS v FROM json_each(p.value) e ORDER BY e.key))
      ELSE ?1 -> p.fullkey END FROM json_each(?1) p ORDER BY p.key)";
    auto parts = query(sql, {std::string(params)});
    std::string result = "[" + json_string(m) + ",[";
    for (std::size_t i = 0; i < parts.size(); ++i) {
        if (i)
            result += ",";
        result += parts[i][0];
    }
    return result + "]]";
}
void Store::extend(const JsonDocument& envelope, std::map<std::string, std::string>& cache) const {
    const auto rows = query(
        "SELECT key,CASE type WHEN 'text' THEN json_quote(value) ELSE json(value) END FROM json_each(?)",
        {envelope.value("$.responses")});
    for (const auto& r : rows) {
        const auto [i, added] = cache.emplace(r[0], r[1]);
        if (!added && i->second != r[1])
            throw std::invalid_argument("Противоречивый ответ архива Ethereum");
    }
}
Store::Rows Store::legacy(const RunSettings& s, std::string& version, std::string& digest,
                          std::string& provenance) {
    std::map<std::string, std::string> meta;
    for (auto r : query("SELECT name,value FROM aave_meta"))
        meta.emplace(r[0], r[1]);
    const bool ordered = has("aave_events");
    auto records = query(ordered ? "SELECT sequence,record FROM aave_events ORDER BY sequence"
                                 : "SELECT number,snapshot FROM aave_blocks ORDER BY number");
    if (records.empty())
        throw std::invalid_argument("Набор Aave пуст");
    const auto first = JsonDocument(records[0][1]).value("$.number");
    if (meta["market"] != hex(s.market.substr(8), 20))
        throw std::invalid_argument("Рынок " + s.market + " не найден на блоке " + first);
    version = meta["version"];
    digest = meta["sha256"];
    provenance = meta.contains("provenance") ? meta["provenance"] : "fixed_aave_snapshot";
    if (meta["chain_id"] != "1" || version.empty())
        throw std::invalid_argument("Сеть или версия набора Aave не совпадают");
    Digest sha;
    for (std::size_t i = 0; i < records.size(); ++i) {
        auto& r = records[i];
        const auto expected = ordered ? std::to_string(i + 1) : JsonDocument(r[1]).value("$.number");
        if (r[0] != expected)
            throw std::invalid_argument("Нарушена последовательность входов Aave");
        sha.add(r[1]);
        sha.add("\n");
    }
    auto actual = sha.finish();
    if (actual != digest)
        throw std::invalid_argument("Набор Aave " + version + ": ожидается " + digest + ", получен " +
                                    actual);
    if (provenance == "fixed_aave_rpc") {
        if (s.mode != "backtest" || ordered)
            throw std::invalid_argument("Архив RPC Aave требует backtest");
        auto prefix = "aave-rpc-" + first;
        if (meta["schema"] == "2")
            prefix += "-" + meta["market"] + "-v2-" + digest;
        else if (meta["schema"].empty() || meta["schema"] == "1") {
            prefix += "-v1";
            if (first == "22470514" &&
                (meta["market"] != "0x3b3fb9c57858ef816833dc91565efcd85d96f634" ||
                 (digest != "af7af43864c7f10ac5e901c68e0df9918c734efe2c4b6ca12ea4b26312801d32" &&
                  digest != "16aa5cbc2c99b84b46450b4079d35eebb939c8332908e27bfec2fb44f3636556")))
                throw std::invalid_argument("Содержимое не соответствует версии " + prefix);
        } else
            throw std::invalid_argument("Неизвестная схема Aave");
        if (version != prefix)
            throw std::invalid_argument("Ожидается версия " + prefix);
    } else if (provenance != "fixed_aave_snapshot" && provenance != "synthetic_aave")
        throw std::invalid_argument("Неизвестное происхождение данных Aave");
    return records;
}
} // namespace defi_risk::aave
