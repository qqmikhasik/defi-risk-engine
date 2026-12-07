/// @file
/// @brief FR-MODE-01 и FR-DATA-06. Канонические блоки пользовательского периода UTC.
#pragma once
#include "ethereum_rpc.hpp"
#include "history_dates.hpp"
#include "event_engine.hpp"
#include <filesystem>
#include <string_view>

namespace defi_risk {
/// Границы фиксированной истории с первым заголовком после интервала.
struct HistoryRange {
    BlockRef first; ///< Первый блок внутри периода.
    BlockRef last;  ///< Последний блок внутри периода.
    BlockRef after; ///< Первый блок на исключённой правой границе или позже неё.
};

/// Создаёт клиент для списка узлов, разделённых запятыми.
EthereumRpc archive_endpoints(std::string_view endpoints);
/// Восстанавливает границы по каноническим заголовкам Ethereum mainnet.
HistoryRange locate_history(EthereumRpc& rpc, HistoryPeriod period);
/// Проверяет каждую высоту и обе временные границы через автономный источник.
void verify_history_chain(EthereumRpc& archived, const HistoryRange& range, HistoryPeriod period);
/// Проверяет по архивным чтениям на обеих границах, что выбранный рынок доступен.
void check_history_market(EthereumRpc& rpc, const HistoryRange& range, std::string_view market);
/// Проверяет запрос из обычного backtest-конфига, выводит UTC-границы и высоты.
int check_history(const std::filesystem::path& config);
}
