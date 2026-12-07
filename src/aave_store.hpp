/// @file
/// @brief FR-DATA-03/06, FR-MODE-04/08. SQLite-архив входов Aave.
#pragma once
#include "aave_contracts.hpp"
#include <map>
struct sqlite3;
namespace defi_risk::aave {
/// SQLite с предварительной проверкой логического содержимого выпущенных наборов.
class Store {
public:
    /// Результат запроса SQLite с сохранением значения каждого столбца.
    using Rows = std::vector<std::vector<std::string>>;
    /// Только чтение для архивов, для текущей записи имя уже удерживает SourceLease.
    Store(const std::filesystem::path& path, bool writable);
    ~Store();
    Store(const Store&) = delete;
    Store& operator=(const Store&) = delete;
    /// Выполняет статический SQL с текстовыми параметрами.
    Rows query(const char* sql, const std::vector<std::string>& params = {}) const;
    /// Создаёт или сверяет идентичность текущей записи.
    void initialize(const RunSettings& s);
    /// Проверяет fingerprint завершённой записи перед автономным повтором.
    void verify_tape(const RunSettings& s);
    /// Закрепляет fingerprint событий и входов.
    void seal();
    /// Проверяет старый SQLite, возвращает записи в исходном порядке доставки.
    Rows legacy(const RunSettings& s, std::string& version, std::string& digest, std::string& provenance);
    /// Заполняет карту ответов локального RPC по исходным ключам архива.
    void extend(const JsonDocument& envelope, std::map<std::string, std::string>& cache) const;
    /// Ключ JSON-RPC с каноническим порядком полей объектов.
    std::string key(std::string_view method, std::string_view params) const;
    /// Состояние таблицы без изменения архива.
    bool has(const std::string& table) const;

private:
    sqlite3* db_{};
    std::string fingerprint() const;
};
} // namespace defi_risk::aave
