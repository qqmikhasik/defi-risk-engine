/// @file
/// @brief FR-DATA-06. Кеш закреплённых чтений Ethereum для исторического набора.
#pragma once
#include "ethereum_rpc.hpp"
#include <filesystem>
#include <memory>
#include <optional>
#include <string>

namespace defi_risk {
/// Необязательный источник полей транзакций для расчёта газа на подтверждённом блоке.
struct HistoryGasSource {
    /// Получает номер и исходный ответ eth_getBlockByNumber с хешами транзакций.
    std::function<void(std::uint64_t, std::string_view)> observe_header;
    /// Возвращает данные газа для закреплённого хеша или запрашивает обычный путь через RPC.
    std::function<std::optional<std::string>(std::string_view)> read;
};
/// Записывает успешные чтения, при автономном запуске предоставляет только сохранённые ответы.
class HistoryStore {
public:
    /// Новая база получает формат DRE3. Существующая база должна иметь тот же формат.
    HistoryStore(const std::filesystem::path& file, bool capture);
    ~HistoryStore();
    HistoryStore(const HistoryStore&) = delete;
    HistoryStore& operator=(const HistoryStore&) = delete;
    /// Привязывает кеш к одному рынку, версии кодека и диапазону дат.
    void identify(const std::string& key, const std::string& value);
    /// Читает обязательное значение метаданных.
    std::string meta(const std::string& key) const;
    /// Фиксирует ещё не записанные чтения.
    void flush();
    /// Клиент с кешированием. Без upstream любое отсутствующее чтение вызывает ошибку.
    EthereumRpc reader(EthereumRpc* upstream, const HistoryStore* prior = nullptr, HistoryGasSource gas = {});
    /// Выявляет обращения за отсутствующими данными, даже если вызывающий адаптер обработал ошибку.
    void check_offline_reads() const;
    /// Сколько ответов было получено по сети за этот запуск.
    std::uint64_t downloads() const;
    /// Число запросов, покрытых переданным неизменяемым набором Ethereum.
    std::uint64_t reused() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};
/// Потоковая проверка SHA-256 для многогигабайтных файлов.
std::string history_file_digest(const std::filesystem::path& file);
}
