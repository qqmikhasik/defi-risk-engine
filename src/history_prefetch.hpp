/// @file
/// @brief FR-DATA-01/06. Пакеты повторяющихся вызовов на новом каноническом хеше.
#pragma once
#include "ethereum_rpc.hpp"
#include <cstdint>

namespace defi_risk {
/// Прогревает часто используемые представления контракта, выполняя каждый вызов на его новом хеше.
class HistoryPrefetch {
public:
    /// Принимает только состояния в выбранном диапазоне и передаёт чтения указанному узлу.
    HistoryPrefetch(EthereumRpc& node, std::uint64_t first, std::uint64_t last);
    ~HistoryPrefetch();
    /// Сопоставляет закреплённые запросы с номером и родителем подтверждённого заголовка.
    void observe(std::uint64_t number, std::string_view header);
    /// Пакет сохраняет порядок исходных запросов и поведение исходного RPC при отказе.
    std::vector<std::string> batch(const std::vector<std::pair<std::string, std::string>>& requests);
    /// Берёт уже запрошенный на этом блоке результат либо делает обычное чтение.
    std::string request(std::string_view method, std::string_view params);
    /// Сколько запросов движка получили результат из предварительного пакета.
    std::uint64_t hits() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};
}
