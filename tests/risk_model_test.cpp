/// @file
/// @brief Проверки калибровки, TWAP и границы LTV (FR-RISK-07, FR-RISK-13).

#include "risk_model.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <limits>
#include <random>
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

TEST(TwapWindowAssessment, ComparesFourWindowsOnOneHistoryAndChecksLaterOrigins) {
    constexpr std::int64_t kDay = 86'400;
    // Синтетическая ставка постоянна, все квантильные потери и превышения равны нулю.
    constexpr std::array trades{RateTrade{0, 0.125}};
    constexpr std::array training{14 * kDay, 15 * kDay};
    constexpr std::array validation{16 * kDay, 17 * kDay};
    const auto result = assess_twap_calibration_windows(
        trades, 18 * kDay, training, validation, 1800, {.paths = 4});
    EXPECT_EQ(result.selected_days, 1);
    EXPECT_EQ(result.validation_count, 2U);
    EXPECT_EQ(result.q99_exceedances, 0U);
    EXPECT_EQ(result.q999_exceedances, 0U);
    constexpr std::array<std::int64_t, 4> days{1, 3, 7, 14};
    for (std::size_t index = 0; index < days.size(); ++index) {
        EXPECT_EQ(result.training_scores[index].days, days[index]);
        EXPECT_DOUBLE_EQ(result.training_scores[index].mean_loss, 0.0);
    }
}

TEST(TwapWindowAssessment, VerifiesAgainstTheObservedFutureRate) {
    constexpr std::int64_t kDay = 86'400;
    constexpr std::array trades{RateTrade{0, 0.125}, RateTrade{16 * kDay + 60, 0.5}};
    constexpr std::array training{14 * kDay, 15 * kDay};
    constexpr std::array validation{16 * kDay};
    const auto result = assess_twap_calibration_windows(
        trades, 17 * kDay, training, validation, 1800, {.paths = 4});
    EXPECT_EQ(result.q99_exceedances, 1U);
    EXPECT_EQ(result.q999_exceedances, 1U);
    EXPECT_EQ(result.q99_binomial_compatible, false);
    EXPECT_EQ(result.q999_binomial_compatible, false);
    EXPECT_FALSE(result.passed());
    ASSERT_EQ(result.validation_forecasts.size(), 1U);
    const auto& forecast = result.validation_forecasts.front();
    EXPECT_EQ(forecast.origin, validation.front());
    EXPECT_DOUBLE_EQ(forecast.observed, 0.5);
    EXPECT_DOUBLE_EQ(forecast.q99, 0.125);
    EXPECT_DOUBLE_EQ(forecast.q999, 0.125);
}

TEST(TwapWindowAssessment, RequiresBothAvailableLevelsToPass) {
    TwapCalibrationAssessment assessment{};
    EXPECT_FALSE(assessment.passed());
    assessment.q99_binomial_compatible = true;
    EXPECT_FALSE(assessment.passed());
    assessment.q999_binomial_compatible = false;
    EXPECT_FALSE(assessment.passed());
    assessment.q999_binomial_compatible = true;
    EXPECT_TRUE(assessment.passed());
    assessment.q99_binomial_compatible = false;
    EXPECT_FALSE(assessment.passed());
}

TEST(TwapWindowAssessment, RequiresLaterCompleteValidationHistory) {
    constexpr std::int64_t kDay = 86'400;
    constexpr std::array trades{RateTrade{0, 0.125}};
    constexpr std::array training{14 * kDay, 15 * kDay};
    constexpr std::array overlapped{15 * kDay + 1};
    constexpr std::array validation{16 * kDay};
    EXPECT_THROW(assess_twap_calibration_windows(trades, 17 * kDay, training, overlapped,
                                                 1800, {.paths = 4}), std::invalid_argument);
    EXPECT_THROW(assess_twap_calibration_windows(trades, 16 * kDay, training, validation,
                                                 1800, {.paths = 4}), std::invalid_argument);
}

TEST(TwapRiskReference, MatchesArchivedBrownianFirstPassageWithoutTwap) {
    // Синтетические параметры. Аналитические числа получены запуском функций
    // first_passage_probability_from_ltv и solve_max_ltv_for_budget проекта Pendle PT-Loop.
    constexpr double kLltv = 0.915;
    constexpr double kHorizon = 3.0 / (365 * 24);
    constexpr double kDrift = 0.15;
    constexpr double kVolatility = 0.4;
    constexpr std::size_t kPaths = 200'000;
    constexpr double kReferenceProbability = 0.07359914476625726;
    constexpr std::array references{std::pair{0.05, 0.901859555275391},
                                    std::pair{0.0001, 0.8890674449808822}};
    std::mt19937_64 random(0xcbd09a8b7486c5d1ULL);
    std::normal_distribution<double> normal;
    std::exponential_distribution<double> exponential;
    const double variance = kVolatility * kVolatility * kHorizon;
    std::vector<double> thresholds;
    thresholds.reserve(kPaths);
    for (std::size_t path = 0; path < kPaths; ++path) {
        const double endpoint = kDrift * kHorizon + std::sqrt(variance) * normal(random);
        // Условное распределение минимума броуновского моста с заданным концом.
        const double minimum = (endpoint - std::sqrt(endpoint * endpoint
                                                     + 2 * variance * exponential(random))) / 2;
        thresholds.push_back(kLltv * std::exp(minimum));
    }
    const EmpiricalLiquidationRisk risk(std::move(thresholds));
    const auto sampling_error = [](double probability) {
        return 4 * std::sqrt(probability * (1 - probability) / kPaths);
    };
    EXPECT_NEAR(risk.liquidation_probability(0.903), kReferenceProbability,
                sampling_error(kReferenceProbability));
    for (const auto& [epsilon, reference] : references) {
        const double error = sampling_error(epsilon);
        EXPECT_LE(risk.upper_ltv(epsilon - error), reference);
        EXPECT_LE(reference, risk.upper_ltv(epsilon + error));
    }
}

TEST(HybridOracle, SelectsTwapWhenItsPriceIsLower) {
    const auto result = hybrid_oracle_price({96, 98, 100, 100}, 100);
    EXPECT_EQ(result.price, 96U);
    EXPECT_EQ(result.component, HybridOracleComponent::kTwap);
}

TEST(HybridOracle, SelectsLinearDiscountWhenItsPriceIsLower) {
    const auto result = hybrid_oracle_price({99, 98, 100, 100}, 100);
    EXPECT_EQ(result.price, 98U);
    EXPECT_EQ(result.component, HybridOracleComponent::kLinearDiscount);
}

TEST(HybridOracle, RejectsStaleDataInEitherFeed) {
    EXPECT_THROW(hybrid_oracle_price({99, 98, 99, 100}, 100 + 86'400), std::invalid_argument);
    EXPECT_THROW(hybrid_oracle_price({99, 98, 100, 99}, 100 + 86'400), std::invalid_argument);
    EXPECT_NO_THROW(hybrid_oracle_price({99, 98, 100, 100}, 100 + 86'400));
    EXPECT_NO_THROW(hybrid_oracle_price({99, 98, 100, 0}, 100 + 86'400));
}

TEST(HybridOracle, UsesFeedOneOnExactTieAndKeepsOneUnitDifferences) {
    constexpr std::uint64_t kPrice = 980'000'000'000'000'000ULL;
    EXPECT_EQ(hybrid_oracle_price({kPrice, kPrice, 100, 100}, 100).component,
              HybridOracleComponent::kTwap);
    EXPECT_EQ(hybrid_oracle_price({kPrice + 1, kPrice, 100, 100}, 100).component,
              HybridOracleComponent::kLinearDiscount);
}

TEST(HybridRisk, UsesInitialHybridPriceWhenTheActiveComponentChangesAlongThePath) {
    constexpr double kSecondsPerYear = 365.0 * 24 * 3600;
    constexpr std::array trades{RateTrade{0, 0.0}, RateTrade{3600, kSecondsPerYear / 3600}};
    const auto model = calibrate_twap_jumps(trades, 3600, 7200);
    const TwapRiskInput input{trades, 7200, 14400, 7200, 0.9};
    const TwapRiskConfig config{.horizon_seconds = 7200, .paths = 10};
    const auto result = estimate_hybrid_twap_risk(
        input, model, config, 0, {99, 98, 7200, 7200}, 0.2);
    EXPECT_EQ(result.current.component, HybridOracleComponent::kLinearDiscount);
    // Через полчаса цена TWAP пересекает линейную и достигает своего минимума.
    EXPECT_NEAR(result.risk.upper_ltv, 0.9 * (99.0 / 98.0) * std::exp(-0.125), 1e-14);
}

TEST(HybridRisk, MatchesIndependentPathwiseMinimumAndProbabilityOnGrid) {
    constexpr std::array twap_paths{
        std::array{0.99, 0.96, 0.99}, std::array{0.99, 0.97, 0.99},
        std::array{0.99, 0.99, 0.992}};
    constexpr std::array linear{0.98, 0.981, 0.982};
    constexpr double kCurrent = 0.98;
    constexpr double kLltv = 0.9;
    constexpr double kEpsilon = 1.0 / 3.0;

    std::vector<double> thresholds;
    for (const auto& path : twap_paths) {
        thresholds.push_back(hybrid_liquidation_threshold(
            kLltv, kCurrent, *std::min_element(path.begin(), path.end()),
            *std::min_element(linear.begin(), linear.end())));
    }
    const EmpiricalLiquidationRisk estimate(std::move(thresholds));
    double expected_limit = 0;
    double estimated_limit = 0;
    for (const double initial : {0.88, 0.885, 0.89, 0.895, 0.9}) {
        std::size_t liquidations = 0;
        for (const auto& path : twap_paths) {
            bool liquidated = false;
            for (std::size_t step = 0; step < path.size(); ++step) {
                const double ltv = initial * kCurrent / std::min(path[step], linear[step]);
                liquidated = liquidated || ltv >= kLltv;
            }
            liquidations += liquidated;
        }
        const double expected_probability = static_cast<double>(liquidations) / twap_paths.size();
        EXPECT_DOUBLE_EQ(estimate.liquidation_probability(initial), expected_probability);
        if (expected_probability <= kEpsilon) {
            expected_limit = initial;
        }
        if (initial <= estimate.upper_ltv(kEpsilon)) {
            estimated_limit = initial;
        }
    }
    EXPECT_DOUBLE_EQ(estimated_limit, expected_limit);
}

TEST(TwapRiskSchedule, RecalculatesOnFirstEventTradeAndHourBoundary) {
    EXPECT_TRUE(twap_forecast_due(7200, std::nullopt, false));
    EXPECT_TRUE(twap_forecast_due(7200, 7199, true));
    EXPECT_FALSE(twap_forecast_due(7200, 3601, false));
    EXPECT_TRUE(twap_forecast_due(7200, 3600, false));
}

}  // namespace
}  // namespace defi_risk
