/// @file
/// @brief FR-DATA-06. Публичный C ABI системных SQLite и OpenSSL в Linux.
#include "sqlite_input.hpp"
#include "run_settings.hpp"
#include <array>
#include <fstream>
#include <memory>
#include <stdexcept>

// Поддерживаются runtime-пакеты Ubuntu без установки dev-заголовков.
/// @cond INTERNAL
extern "C" {
struct sqlite3_stmt;
int sqlite3_open(const char*, sqlite3**);
int sqlite3_close(sqlite3*);
const char* sqlite3_errmsg(sqlite3*);
int sqlite3_deserialize(sqlite3*, const char*, unsigned char*, long long, long long, unsigned);
int sqlite3_prepare_v2(sqlite3*, const char*, int, sqlite3_stmt**, const char**);
int sqlite3_bind_text(sqlite3_stmt*, int, const char*, int, void(*)(void*));
int sqlite3_step(sqlite3_stmt*);
int sqlite3_column_count(sqlite3_stmt*);
const unsigned char* sqlite3_column_text(sqlite3_stmt*, int);
int sqlite3_column_bytes(sqlite3_stmt*,int);
int sqlite3_finalize(sqlite3_stmt*);
unsigned char* SHA256(const unsigned char*, std::size_t, unsigned char*);
}
/// @endcond
namespace defi_risk {
Dataset::Dataset(const std::filesystem::path& manifest, const std::filesystem::path& output) {
    const auto fields = read_fields(manifest);
    for (auto key : {"file","schema","version","sha256"})
        if (!fields.contains(key)) throw std::invalid_argument(std::string("Манифест: отсутствует ") + key);
    const auto& schema = fields.at("schema");
    if (schema != "1" && schema != "2") throw std::invalid_argument("Неизвестная схема набора");
    const auto path = manifest.parent_path() / fields.at("file");
    require_distinct_paths(path, output);
    std::ifstream in(path, std::ios::binary | std::ios::ate);
    if (!in || in.tellg() <= 0) throw std::invalid_argument("Набор пуст или недоступен: " + path.string());
    image_.resize(static_cast<std::size_t>(in.tellg()));
    in.seekg(0);
    if (!in.read(reinterpret_cast<char*>(image_.data()), static_cast<std::streamsize>(image_.size())))
        throw std::runtime_error("Ошибка чтения " + path.string());
    std::array<unsigned char,32> bytes{};
    if (!SHA256(image_.data(), image_.size(), bytes.data())) throw std::runtime_error("Ошибка SHA-256");
    constexpr char hex[] = "0123456789abcdef";
    for (auto b : bytes) { digest += hex[b >> 4]; digest += hex[b & 15]; }
    version = fields.at("version");
    const bool historical_v2 = version.starts_with("historical-morpho-v2-") ||
        (version.starts_with("morpho-history-") && version.find("-v2-") != std::string::npos);
    if (schema == "1" && historical_v2)
        throw std::invalid_argument("Для исторической версии " + version + " требуется схема 2");
    const auto& expected = fields.at("sha256");
    // Выпущенная в репозитории версия сохраняет привязку даже при одновременной
    // правке файла и его локального манифеста.
    constexpr auto control_digest = "8eee9f010b9d16ac5d66a127d1c3b99f371f7c445d88de9e53d4cb9f8cc3a697";
    if (version == "control-v1" && expected != control_digest)
        throw std::invalid_argument(path.string() + ": для версии " + version + " ожидаемый SHA-256 " +
                                    control_digest + ", фактический " + digest + ". Требуется новая версия");
    if (digest != expected) throw std::invalid_argument(path.string() + ": ожидаемый SHA-256 "
                                                         + expected + ", фактический " + digest);
    try {
        if (sqlite3_open(":memory:", &database_) != 0 ||
            sqlite3_deserialize(database_, "main", image_.data(), image_.size(), image_.size(), 4) != 0)
            throw std::runtime_error("Не удалось открыть образ SQLite");
        query("PRAGMA trusted_schema=OFF");
        query("PRAGMA query_only=ON");
        if (meta("schema") != schema) throw std::invalid_argument("Схема манифеста расходится с SQLite");
        auto expected_version = meta("version");
        if (schema == "2") expected_version += "-" + digest;
        if (expected_version != version)
            throw std::invalid_argument("Набор требует версию " + expected_version + ", в манифесте " + version);
    } catch (...) {
        sqlite3_close(database_);
        throw;
    }
}
Dataset::~Dataset() { sqlite3_close(database_); }
std::vector<DbRow> Dataset::query(const char* sql, const std::vector<std::string>& params) const {
    sqlite3_stmt* raw{};
    int rc = sqlite3_prepare_v2(database_, sql, -1, &raw, nullptr);
    std::unique_ptr<sqlite3_stmt, decltype(&sqlite3_finalize)> statement(raw, sqlite3_finalize);
    if (rc != 0) throw std::runtime_error(sqlite3_errmsg(database_));
    for (std::size_t i=0; i<params.size(); ++i)
        if (sqlite3_bind_text(raw, static_cast<int>(i+1), params[i].c_str(), -1, nullptr) != 0)
            throw std::runtime_error("Ошибка параметра SQLite");
    std::vector<DbRow> rows;
    while ((rc = sqlite3_step(raw)) == 100) {
        auto& row = rows.emplace_back();
        for (int i = 0; i < sqlite3_column_count(raw); ++i) {
            const auto* text = reinterpret_cast<const char*>(sqlite3_column_text(raw,i));
            if (text) row.emplace_back(std::string(text,sqlite3_column_bytes(raw,i)));
            else row.emplace_back(std::nullopt);
        }
    }
    if (rc != 101) throw std::runtime_error(sqlite3_errmsg(database_));
    return rows;
}
std::string Dataset::meta(const std::string& key) const {
    const auto rows = query("SELECT value FROM metadata WHERE key=?", {key});
    if (rows.size()!=1 || !rows.front().at(0)) throw std::invalid_argument("Набор: отсутствует " + key);
    return *rows[0][0];
}
}
