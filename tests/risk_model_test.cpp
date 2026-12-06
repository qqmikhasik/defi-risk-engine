/// @file
/// @brief Проверки калибровки, TWAP и границы LTV (FR-RISK-07).

#include "risk_model.hpp"

#include <gtest/gtest.h>

#include <array>
#include <cmath>
#include <limits>
#include <stdexcept>

namespace defi_risk {
namespace {

TEST(TwapCalibration, CountsTradesAfterTheStartWithSameSecondTradesSeparate) {
    constexpr std::array trades{RateTrade{0, 0.06}, RateTrade{10, 0.07},
                                RateTrade{20, 0.06}, RateTrade{20, 0.08},
                                RateTrade{21, 0.15}};
    const auto model = calibrate_twap_jumps(trades, 10, 20);
    EXPECT_DOUBLE_EQ(model.trades_per_second(), 0.2);
}

TEST(TwapCalibration, UsesParetoForDistinctUpperTailExcesses) {
    std::array<RateTrade, 31> trades{};
    for (std::size_t i = 1; i < trades.size(); ++i) {
        trades[i] = {static_cast<std::int64_t>(i), trades[i - 1].log_implied_rate + 0.001 * i};
    }
    const auto model = calibrate_twap_jumps(trades, 0, 30);
    EXPECT_DOUBLE_EQ(model.pareto_probability(), 0.1);
}

TEST(TwapCalibration, RequiresRateKnownBeforeTheWindow) {
    constexpr std::array trades{RateTrade{10, 0.06}, RateTrade{20, 0.07}};
    EXPECT_THROW(calibrate_twap_jumps(trades, 9, 20), std::invalid_argument);
}

TEST(TwapRisk, EvaluatesPriceMinimumInsideAnInterval) {
    constexpr double kSecondsPerYear = 365.0 * 24 * 3600;
    constexpr std::array trades{RateTrade{0, 0.0}, RateTrade{3600, 1.0}};
    const auto model = calibrate_twap_jumps(trades, 3600, 7200);
    const TwapRiskInput input{trades, 7200, 14400, 7200, 0.9};
    const TwapRiskConfig config{.horizon_seconds = 7200, .paths = 10};

    // В первый час средняя ставка растёт от 0,5 до 1, а срок до погашения
    // уменьшается от двух часов до одного. Произведение максимально через 0,5 ч.
    const double threshold = 0.9 * std::exp(-0.125 * 3600 / kSecondsPerYear);
    const auto result = estimate_twap_risk(input, model, config, 0);
    EXPECT_NEAR(result.upper_ltv, threshold, 1e-14);
    EXPECT_DOUBLE_EQ(result.max_twap_q99, 1.0);
    EXPECT_DOUBLE_EQ(result.liquidation_probability(result.upper_ltv), 0.0);
    EXPECT_DOUBLE_EQ(result.liquidation_probability(
                         std::nextafter(result.upper_ltv, 1.0)), 1.0);
}

TEST(TwapRisk, KnownFutureTradeCannotEnterForecastHistory) {
    constexpr std::array trades{RateTrade{0, 0.06}, RateTrade{7201, 0.07}};
    const auto model = calibrate_twap_jumps(trades, 0, 7200);
    const TwapRiskInput input{trades, 7200, 14400, 7200, 0.9};
    EXPECT_THROW(estimate_twap_risk(input, model, {}, 0), std::invalid_argument);
}

TEST(TwapRisk, HitsLimitAtStartEvenAfterMaturity) {
    constexpr std::array trades{RateTrade{0, 0.06}};
    const auto model = calibrate_twap_jumps(trades, 0, 7200);
    const TwapRiskInput input{trades, 7200, 7000, 7200, 0.9};
    const auto result = estimate_twap_risk(input, model, {.paths = 10}, 0);
    EXPECT_EQ(result.upper_ltv, std::nextafter(0.9, 0.0));
    EXPECT_DOUBLE_EQ(result.liquidation_probability(0.0), 0.0);
    EXPECT_DOUBLE_EQ(result.liquidation_probability(0.9), 1.0);
}

TEST(TwapRisk, ReplaysSameMarketEventWithIdenticalResult) {
    constexpr std::array trades{RateTrade{0, 0.05}, RateTrade{3600, 0.11},
                                RateTrade{4000, 0.10}, RateTrade{7200, 0.16}};
    const auto model = calibrate_twap_jumps(trades, 0, 7200);
    const TwapRiskInput input{trades, 7200, 31'536'000, 7200, 0.9};
    const TwapRiskConfig config{.epsilon = 0.1, .paths = 1250, .seed = 16};
    const auto first = estimate_twap_risk(input, model, config, 10);
    const auto second = estimate_twap_risk(input, model, config, 10);
    const auto later = estimate_twap_risk(input, model, config, 11);
    EXPECT_EQ(first.upper_ltv, second.upper_ltv);
    EXPECT_EQ(first.max_twap_q999, second.max_twap_q999);
    EXPECT_NE(first.max_twap_q999, later.max_twap_q999);
    EXPECT_LE(first.liquidation_probability(first.upper_ltv), 0.1);
    EXPECT_GT(first.liquidation_probability(std::nextafter(first.upper_ltv, 1.0)), 0.1);
}

TEST(TwapRisk, RejectsAnInvalidSamplingContract) {
    constexpr std::array trades{RateTrade{0, 0.06}};
    const auto model = calibrate_twap_jumps(trades, 0, 7200);
    const TwapRiskInput input{trades, 7200, 14400, 7200, 0.9};
    EXPECT_THROW(estimate_twap_risk(input, model, {.paths = 0}, 0), std::invalid_argument);
    EXPECT_THROW(estimate_twap_risk(input, model, {.epsilon = 1}, 0), std::invalid_argument);
}

TEST(TwapRiskSchedule, RecalculatesOnFirstEventTradeAndHourBoundary) {
    EXPECT_TRUE(twap_forecast_due(7200, std::nullopt, false));
    EXPECT_TRUE(twap_forecast_due(7200, 7199, true));
    EXPECT_FALSE(twap_forecast_due(7200, 3601, false));
    EXPECT_TRUE(twap_forecast_due(7200, 3600, false));
}

}  // namespace
}  // namespace defi_risk
