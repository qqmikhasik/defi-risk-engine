/// @file
/// @brief FR-RISK-05, 06, 08, 15, 18. Сценарные границы и доходность позиции.
#pragma once

namespace defi_risk {

/// Нижняя граница по стоимости ребалансировки, ставкам в долях года и горизонту в годах.
double lower_ltv(double target, double equity, double rebalance_cost,
                 double pt_yield, double borrow_rate, double horizon_years);

/// Верхняя граница Morpho после depeg и роста долга (множитель >= 1).
double linear_upper_ltv(double lltv, double depeg, double debt_growth);

/// Цена одного PT в учётном активе на линейном оракуле до и после погашения.
double linear_pt_price(double annual_discount, double years_to_maturity);

/// Верхняя граница при увеличении дисконта Aave до заданного уровня.
double discount_shock_ltv(double liquidation_threshold, double current_discount,
                          double stressed_discount, double years_to_maturity);

/// Множитель долга Morpho по трём членам wTaylorCompounded за интервал.
double borrow_growth(double per_second_rate, double seconds);
}
