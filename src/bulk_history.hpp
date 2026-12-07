/// @file
/// @brief FR-DATA-01/06. Проверка массовой выборки цен газа финализированных блоков.
#pragma once
#include "ethereum_rpc.hpp"
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>

namespace defi_risk {
/// Проекция транзакций блока для расчёта газа. Хранится отдельно от полного JSON-RPC ответа.
class BulkHistory {
public:
    /// Тело finalized-stream (NDJSON) для включительного диапазона, либо исключение при недоступности.
    using Fetch = std::function<std::string(std::uint64_t, std::uint64_t)>;
    /// Клиент Ethereum служит независимой сверкой. По умолчанию выборку даёт публичный SQD Portal.
    BulkHistory(EthereumRpc& upstream, std::uint64_t first, std::uint64_t last, Fetch fetch = {});
    /// Освобождает текущее окно блоков.
    ~BulkHistory();
    /// Принимает заголовок Ethereum с упорядоченным списком хешей транзакций, полученный от RPC.
    void observe_header(std::uint64_t number, std::string_view raw);
    /// Для eth_getBlockByHash(hash,true) возвращает проверенную gas-transactions-v1 либо требует RPC.
    std::optional<std::string> read(std::string_view method, std::string_view params);
private:
    struct State;
    std::unique_ptr<State> state_;
};
}
