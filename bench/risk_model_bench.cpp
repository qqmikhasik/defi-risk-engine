/// @file
/// @brief Бенчмарк прогноза Монте-Карло на синтетических сделках (FR-RISK-07/К4).

#include "risk_model.hpp"

#include <benchmark/benchmark.h>

#include <cstdint>
#include <vector>

namespace defi_risk {
namespace {

void risk_model_benchmark(benchmark::State& state) {
    const std::int64_t trades_per_day = state.range(0);
    constexpr std::int64_t kDay = 86'400;
    std::vector<RateTrade> trades{{0, 0.06}};
    for (std::int64_t index = 1; index <= trades_per_day; ++index) {
        const double change = static_cast<double>((index * index) % 23 - 11) * 0.0002;
        trades.push_back({index * kDay / trades_per_day, trades.back().log_implied_rate + change});
    }
    const auto model = calibrate_twap_jumps(trades, 0, kDay);
    const TwapRiskInput input{trades, kDay, kDay * 90, 1800, 0.915};
    const TwapRiskConfig config;
    std::uint64_t event_id = 0;
    for (auto _ : state) {
        auto result = estimate_twap_risk(input, model, config, event_id++);
        benchmark::DoNotOptimize(result.upper_ltv);
    }
    state.counters["paths"] = static_cast<double>(config.paths);
}

BENCHMARK(risk_model_benchmark)->Arg(40)->Arg(100)->Unit(benchmark::kMillisecond)->UseRealTime();

}  // namespace
}  // namespace defi_risk
