/// @file
/// @brief FR-RISK-18, FR-DEC-01. Минимальная продажа при ограничениях основной и резервной цены.
#pragma once
#include "event_engine.hpp"
namespace defi_risk {
/// Ищет наименьший вход PT, который финансирует погашение. Обе функции монотонны по входу.
std::optional<UInt256> minimum_sale(EventSource& market, const BlockRef& block, const UInt256& collateral,
                                    const UInt256& cash, const UInt256& fixed_cost,
                                    const std::function<UInt256(const UInt256&)>& repayment,
                                    bool* infeasible = nullptr);
}
