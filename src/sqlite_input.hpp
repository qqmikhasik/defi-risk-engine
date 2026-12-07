/// @file
/// @brief FR-DATA-06. Проверенный локальный образ SQLite с неизменяемым содержимым.
#pragma once
#include <filesystem>
#include <optional>
#include <string>
#include <vector>

struct sqlite3;
namespace defi_risk {
/// Одна строка результата, SQL NULL отличается от пустого значения.
using DbRow = std::vector<std::optional<std::string>>;
/// Проверяет SHA-256 именно того образа, который передаётся SQLite.
class Dataset {
public:
    explicit Dataset(const std::filesystem::path& manifest, const std::filesystem::path& output = {});
    ~Dataset();
    Dataset(const Dataset&) = delete;
    Dataset& operator=(const Dataset&) = delete;
    /// Выполняет параметризованный запрос к зафиксированному снимку.
    std::vector<DbRow> query(const char* sql, const std::vector<std::string>& params = {}) const;
    /// Обязательное значение метаданных.
    std::string meta(const std::string& key) const;
    std::string version, digest;
private:
    std::vector<unsigned char> image_;
    sqlite3* database_{};
};
}
