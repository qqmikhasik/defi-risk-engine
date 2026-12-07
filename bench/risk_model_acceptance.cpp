/// @file
/// @brief Независимая численная приёмка на синтетике (FR-RISK-07/К1 и К4).

#include "risk_model.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <iomanip>
#include <iostream>
#include <random>
#include <span>
#include <utility>
#include <vector>

namespace defi_risk {
namespace {

constexpr std::int64_t kDay = 86'400;
constexpr double kYear = 365.0 * kDay;
constexpr std::uint64_t kReferenceSeed = 0xb768172168a6e5f3ULL;
constexpr std::uint64_t kWorkingSeed = 0xc8b1d1e01ca1ce15ULL;
constexpr std::int64_t kReferencePaths = 1'000'000;
constexpr std::size_t kTrials = 300;

struct SyntheticCase {
    std::int64_t trades_per_day;
    std::int64_t window;
    std::int64_t days_to_maturity;
    double previous_rate;
    double current_rate;
    bool pareto = false;
};

struct SyntheticJump {
    double timestamp;
    double height;
};

double discount_at(double time, std::span<const SyntheticJump> jumps, double window,
                   double remaining, double current_rate) {
    double average = current_rate;
    for (const auto& jump : jumps) {
        average += jump.height * std::clamp((time - jump.timestamp) / window, 0.0, 1.0);
    }
    return average * (remaining - time) / kYear;
}

// Условно при заданном числе сделок времена равномерны на горизонте.
// В эталоне TWAP вычисляется непосредственно суммированием вкладов сделок.
double reference_threshold(std::span<const SyntheticJump> jumps, std::vector<double>& knots,
                           double window, double horizon, double remaining,
                           double current_rate, double lltv) {
    knots.clear();
    knots.push_back(0.0);
    knots.push_back(horizon);
    for (const auto& jump : jumps) {
        knots.push_back(jump.timestamp);
        if (jump.timestamp + window < horizon) {
            knots.push_back(jump.timestamp + window);
        }
    }
    std::sort(knots.begin(), knots.end());
    knots.erase(std::unique(knots.begin(), knots.end()), knots.end());
    const double initial_discount = current_rate * remaining / kYear;
    double longest_discount = initial_discount;
    double left = initial_discount;
    for (std::size_t i = 1; i < knots.size(); ++i) {
        const double right = discount_at(knots[i], jumps, window, remaining,
                                         current_rate);
        const double middle = discount_at((knots[i] + knots[i - 1]) / 2, jumps,
                                          window, remaining, current_rate);
        longest_discount = std::max(longest_discount, right);

        // Три значения дают квадратичный полином на участке, параметр от 0 до 1.
        const double quadratic = 2 * (left + right - 2 * middle);
        const double linear = right - left - quadratic;
        if (quadratic < 0) {
            const double vertex = -linear / (2 * quadratic);
            if (vertex > 0 && vertex < 1) {
                longest_discount = std::max(longest_discount,
                                            (quadratic * vertex + linear) * vertex + left);
            }
        }
        left = right;
    }
    return lltv * std::exp(initial_discount - longest_discount);
}

bool reference_segments_correct() {
    // При скачках в t=1 и t=3 максимум (t-2)(7-t)/2 равен 3,125 при t=4,5.
    const std::array ordered{SyntheticJump{1, 1}, SyntheticJump{3, 1}};
    const std::array reversed{ordered[1], ordered[0]};
    const double expected = 0.9 * std::exp(-3.125 / kYear);
    std::vector<double> knots;
    const double first = reference_threshold(ordered, knots, 4, 7, 7, 0, 0.9);
    const double second = reference_threshold(reversed, knots, 4, 7, 7, 0, 0.9);
    return std::abs(first - expected) <= 1e-15 && std::abs(second - expected) <= 1e-15;
}

std::pair<std::size_t, std::size_t> reference_ranks(long double epsilon) {
    // Двусторонний непараметрический 97,5%-й интервал для квантиля.
    // Выбираем порядковые статистики с массой не более 1,25% в каждом хвосте.
    constexpr long double kTailProbability = 0.0125L;
    long double probability = std::exp(kReferencePaths * std::log1p(-epsilon));
    long double cumulative = probability;
    std::size_t count = 0;
    while (cumulative <= kTailProbability) {
        probability *= (kReferencePaths - count) * epsilon / ((count + 1) * (1 - epsilon));
        cumulative += probability;
        ++count;
    }
    const std::size_t lower_rank = count;
    while (cumulative < 1 - kTailProbability) {
        probability *= (kReferencePaths - count) * epsilon / ((count + 1) * (1 - epsilon));
        cumulative += probability;
        ++count;
    }
    return {lower_rank, count + 1};
}

std::pair<double, double> reference_interval(const SyntheticCase& fixture, double horizon,
                                            double epsilon, double lltv) {
    // В хвостовом наборе 90% скачков нулевые. Удаление нулевых событий
    // даёт прореженный пуассоновский поток интенсивности 0,1 lambda.
    const double intensity = static_cast<double>(fixture.trades_per_day) / kDay
                           * (fixture.pareto ? 0.1 : 1.0);
    const double remaining = static_cast<double>(fixture.days_to_maturity * kDay);
    const double fixed_jump = fixture.current_rate - fixture.previous_rate;
    std::mt19937_64 generator(kReferenceSeed);
    std::poisson_distribution<int> event_count(intensity * horizon);
    std::uniform_real_distribution<double> event_time(0, horizon);
    std::uniform_real_distribution<double> unit(0, 1);
    std::vector<double> samples;
    samples.reserve(kReferencePaths);
    std::vector<SyntheticJump> jumps;
    std::vector<double> knots;
    for (std::int64_t path = 0; path < kReferencePaths; ++path) {
        jumps.resize(static_cast<std::size_t>(event_count(generator)));
        for (auto& jump : jumps) {
            // Для превышений 1/128, 2/128, 4/128 метод моментов даёт
            // shape = -5/4 и scale = 21/512. В эталоне эти параметры вычислены вручную.
            const double height = fixture.pareto
                ? (21.0 / 512) * (1 - std::pow(unit(generator), 1.25)) / 1.25
                : fixed_jump;
            jump = {event_time(generator), height};
        }
        samples.push_back(reference_threshold(jumps, knots, static_cast<double>(fixture.window),
                                              horizon, remaining, fixture.current_rate, lltv));
    }
    const auto [lower_rank, upper_rank] = reference_ranks(epsilon);
    auto lower = samples.begin() + static_cast<std::ptrdiff_t>(lower_rank - 1);
    auto upper = samples.begin() + static_cast<std::ptrdiff_t>(upper_rank - 1);
    std::nth_element(samples.begin(), lower, samples.end());
    const double lower_value = *lower;
    std::nth_element(lower + 1, upper, samples.end());
    return {lower_value, *upper};
}

bool run_case(const SyntheticCase& fixture) {
    constexpr double kLltv = 0.915;
    constexpr double kTolerance = 0.01;
    constexpr auto kEventId = 0xf215bb02ULL;
    // Две одинаковые сделки задают и интенсивность, и постоянную ставку
    // на всём окне оракула 900 с даже при 100 сделках в сутки.
    const std::int64_t count = fixture.pareto ? 30 : 2;
    const std::int64_t calibration_start = kDay - count * (kDay / fixture.trades_per_day);
    const std::int64_t last_trade = kDay - fixture.window - 1;
    const double fixed_jump = fixture.current_rate - fixture.previous_rate;
    const double starting_rate = fixture.pareto ? fixture.previous_rate : fixture.previous_rate - fixed_jump;
    std::vector<RateTrade> trades{{0, starting_rate}};
    if (fixture.pareto) {
        for (std::int64_t index = 1; index <= count; ++index) {
            const auto timestamp = calibration_start + (last_trade - calibration_start) * index / count;
            const double change = index >= 28 ? static_cast<double>(1 << (index - 28)) / 128 : 0;
            trades.push_back({timestamp, trades.back().log_implied_rate + change});
        }
    } else {
        trades.push_back({calibration_start + 1, fixture.previous_rate});
        trades.push_back({last_trade, fixture.current_rate});
    }
    const auto model = calibrate_twap_jumps(trades, calibration_start, kDay);
    if (model.pareto_probability() != (fixture.pareto ? 0.1 : 0.0)) {
        return false;
    }
    const TwapRiskInput input{trades, kDay, (fixture.days_to_maturity + 1) * kDay,
                              fixture.window, kLltv};
    TwapRiskConfig config;
    const auto [lower, upper] = reference_interval(
        fixture, static_cast<double>(config.horizon_seconds), config.epsilon, kLltv);

    std::cout << "synthetic_trades_per_day=" << fixture.trades_per_day
              << " jump_model=" << (fixture.pareto ? "pareto" : "fixed")
              << " twap_seconds=" << fixture.window
              << " paths=" << config.paths << " reference_paths=" << kReferencePaths
              << " reference_ltv=[" << lower << "," << upper << "]\n"
              << "seed,upper_ltv,seconds,within_tolerance\n";
    std::size_t accepted = 0;
    std::array<double, kTrials> durations{};
    for (std::size_t trial = 0; trial < kTrials; ++trial) {
        config.seed = kWorkingSeed + trial;
        const auto start = std::chrono::steady_clock::now();
        const double estimate = estimate_twap_risk(input, model, config, kEventId).upper_ltv;
        const std::chrono::duration<double> elapsed = std::chrono::steady_clock::now() - start;
        durations[trial] = elapsed.count();
        const bool within_tolerance = std::abs(estimate - lower) <= kTolerance
                                   && std::abs(estimate - upper) <= kTolerance;
        accepted += static_cast<std::size_t>(within_tolerance);
        std::cout << config.seed << ',' << estimate << ',' << elapsed.count()
                  << ',' << within_tolerance << '\n';
    }
    std::sort(durations.begin(), durations.end());
    std::cout << "accepted=" << accepted << "/" << kTrials << " p99_seconds="
              << durations[296] << " max_seconds=" << durations.back() << '\n';
    return upper - lower <= 0.02 && accepted >= 293 && durations.back() <= 4;
}

}  // namespace
}  // namespace defi_risk

int main() {
    if (!defi_risk::reference_segments_correct()) {
        std::cerr << "Независимый расчёт экстремума не прошёл контрольную задачу\n";
        return 2;
    }
    // Фиксированные параметры синтетических наборов и генераторов заданы до запуска.
    // Окно PT-sUSDe 31Jul2025 подтверждено архивом data/protocol_morpho/oracle-v1.jsonl.
    constexpr std::int64_t kTwapSeconds = 900;
    constexpr std::array cases{defi_risk::SyntheticCase{40, kTwapSeconds, 180, 0.06, 0.075},
                               defi_risk::SyntheticCase{100, kTwapSeconds, 90, 0.08, 0.10},
                               defi_risk::SyntheticCase{100, kTwapSeconds, 180, 0.125, 0.1796875, true}};
    std::cout << std::setprecision(10);
    bool passed = true;
    for (const auto& fixture : cases) {
        const bool accepted = defi_risk::run_case(fixture);
        passed = passed && accepted;
    }
    return passed ? 0 : 1;
}
