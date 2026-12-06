/// @file
/// @brief FR-RISK-06, 08, 15, 18. Расчёт сценариев по подготовленному снимку.
#include "risk_corridor.hpp"

#include <algorithm>
#include <cmath>
#include <stdexcept>

namespace defi_risk {
namespace {
void require(bool condition, const char* message) {
    if (!condition) throw std::invalid_argument(message);
}
bool fraction(double value) {
    return value >= 0 && value < 1;
}
}

double lower_ltv(double target, double equity, double rebalance_cost,
                 double pt_yield, double borrow_rate, double horizon_years) {
    require(fraction(target) && std::isfinite(equity) && equity > 0 &&
            std::isfinite(rebalance_cost) && rebalance_cost >= 0 &&
            std::isfinite(horizon_years) && horizon_years > 0 &&
            std::isfinite(pt_yield) && std::isfinite(borrow_rate), "Входные данные нижней границы LTV");
    if (pt_yield <= borrow_rate) return 0;
    const double spread_income = equity * (pt_yield - borrow_rate) * horizon_years;
    return std::max(0.0, target - rebalance_cost * (1 - target) * (1 - target) / spread_income);
}

double linear_upper_ltv(double lltv, double depeg, double debt_growth) {
    require(fraction(lltv) && lltv > 0 && fraction(depeg) && std::isfinite(debt_growth)
            && debt_growth >= 1, "Входные данные верхней границы Morpho");
    return lltv * (1 - depeg) / debt_growth;
}

double linear_pt_price(double annual_discount, double years_to_maturity) {
    require(std::isfinite(annual_discount) && annual_discount >= 0 &&
            std::isfinite(years_to_maturity), "Ставка дисконта и срок должны быть конечными");
    const double price = 1 - annual_discount * std::max(0.0, years_to_maturity);
    require(price > 0, "Дисконт даёт неположительную цену PT");
    return price;
}

double discount_shock_ltv(double liquidation_threshold, double current_discount,
                          double stressed_discount, double years_to_maturity) {
    require(fraction(liquidation_threshold) && liquidation_threshold > 0 &&
            stressed_discount >= current_discount, "Параметры стресс-сценария Aave");
    return liquidation_threshold * linear_pt_price(stressed_discount, years_to_maturity)
         / linear_pt_price(current_discount, years_to_maturity);
}

double borrow_growth(double per_second_rate, double seconds) {
    require(std::isfinite(per_second_rate) && per_second_rate >= 0 &&
            std::isfinite(seconds) && seconds >= 0, "Входные данные прогноза роста долга");
    const double x = per_second_rate * seconds;
    const double growth = 1 + x * (1 + x * (0.5 + x / 6));
    require(std::isfinite(growth), "Переполнение прогноза роста долга");
    return growth;
}
}
