/// @file
/// @brief FR-EXEC-03. Точные обмены PT/sUSDe/USDC с учётом расходов Aave.
#pragma once
#include "aave_contracts.hpp"
#include "morpho_reader.hpp"

namespace defi_risk::aave {
/// Общий маршрутизатор Pendle и привязанные к контрактам Aave цены и расходы.
class Quotes {
public:
    /// Все чтения, включая фактическую котировку, проходят через один источник.
    explicit Quotes(EthereumRpc& read);
    /// Для конкретного блока, направления и объёма возвращает результат и расходы.
    QuoteResponse get(const QuoteRequest& request, const std::string& pt);

private:
    EthereumRpc& read_;
    MorphoReader router_;
};
} // namespace defi_risk::aave
