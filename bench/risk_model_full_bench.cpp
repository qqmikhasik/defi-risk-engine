/// @file
/// @brief Замер полного пересчёта риска на исторических блоках PT-sUSDe (НФТ-01).

#include "market_history.hpp"

#include <algorithm>
#include <chrono>
#include <exception>
#include <iomanip>
#include <iostream>
#include <stdexcept>
#include <vector>

namespace defi_risk {
namespace {

constexpr std::size_t kPaths = 200'000;
constexpr auto kTimeLimit = std::chrono::seconds(6);

const std::string& field(const DbRow& row, std::size_t index) {
    if (!row.at(index)) {
        throw std::invalid_argument("Неполная запись измерительного набора");
    }
    return *row[index];
}

bool measure(const Dataset& dataset) {
    if (dataset.meta("benchmark_inputs") != "ethereum_oracle_simulated_execution"
        || TwapRiskConfig{}.paths != kPaths) {
        throw std::invalid_argument("Набор или число путей не совпадает с профилем НФТ-01");
    }
    const auto rows = dataset.query(
        "SELECT b.number,b.hash,b.parent,b.timestamp,d.sequence,p.collateral,p.debt,p.positions,p.exit_quotes,"
        "o.fee,o.gas,o.slippage FROM perf_positions p JOIN blocks b ON b.hash=p.hash "
        "JOIN delivery d ON d.hash=b.hash JOIN observations o ON o.hash=b.hash ORDER BY b.number");
    if (rows.empty()) {
        throw std::invalid_argument("Нет блоков измерения");
    }

    RunSettings settings;
    settings.market = dataset.meta("market");
    settings.mode = "backtest";
    std::vector<double> durations;
    durations.reserve(rows.size());
    std::size_t fast = 0;
    std::size_t archived_exit_quotes = 0;
    SimulatedExecution simulated;
    std::cout << "profile=ethereum_oracle_simulated_execution"
              << " dataset=" << dataset.version << " sha256=" << dataset.digest
              << " historical_events=" << rows.size() << " paths=" << kPaths << '\n'
              << "block,hash,position_source,exit_quote_source,seconds,ltv,health_factor,lower,upper,"
              << "liquidation_probability,hold_usdc_minor\n";

    for (const auto& row : rows) {
        // Новый экземпляр источника сбрасывает кеш Монте-Карло. Источник и снимок
        // готовы перед замером. Разнесённые исторические блоки используются по отдельности.
        MarketHistory market(dataset, settings);
        Position position{UInt256(field(row, 5)), UInt256(field(row, 6)), {}, true};
        Event event;
        event.block = {std::stoull(field(row, 0)), field(row, 1), field(row, 2),
                       std::stoll(field(row, 3))};
        event.sequence = std::stoull(field(row, 4));
        event.costs = {UInt256(field(row, 9)), UInt256(field(row, 10)), UInt256(field(row, 11))};

        const auto risk = [&market, &settings](
                              const Position& current, const Event& input,
                              const std::optional<ExitQuote>& exit_quote) {
            const auto observed = market.observation(input.block);
            if (!observed) {
                return std::optional<RiskAssessment>{};
            }
            const auto forecast = market.forecast(current, input, *observed);
            if (!forecast) {
                return std::optional<RiskAssessment>{};
            }
            return market_risk(market, *observed, market.maturity(), settings, current, input,
                               exit_quote, forecast);
        };
        EventEngine engine(market, simulated, risk, position);
        const auto start = std::chrono::steady_clock::now();
        const auto result = engine.process(event);
        const std::chrono::duration<double> elapsed = std::chrono::steady_clock::now() - start;
        if (!result.decision || !result.exit_quote || !result.decision->risk.probability_available
            || !result.decision->risk.health_factor || !result.decision->risk.hold_usdc) {
            throw std::runtime_error("Не завершён полный пересчёт риска на блоке " + field(row, 0));
        }
        const auto& risk_values = result.decision->risk;
        durations.push_back(elapsed.count());
        fast += elapsed < kTimeLimit;
        archived_exit_quotes += field(row, 8) == "ethereum";
        std::cout << field(row, 0) << ',' << field(row, 1) << ',' << field(row, 7) << ','
                  << field(row, 8) << ',' << elapsed.count() << ',' << risk_values.ltv << ','
                  << *risk_values.health_factor << ',' << risk_values.lower << ',' << risk_values.upper
                  << ',' << risk_values.liquidation_probability << ',' << risk_values.hold_usdc->str() << '\n';
    }

    std::sort(durations.begin(), durations.end());
    const auto rank_99 = durations.size() - durations.size() / 100;
    std::cout << "below_6_seconds=" << fast << '/' << durations.size()
              << " p99_seconds=" << durations[rank_99 - 1] << " max_seconds=" << durations.back()
              << " archived_positions_and_exit_quotes=" << archived_exit_quotes
              << " all_costs_and_unobserved_quotes=synthetic\n";
    return fast >= rank_99;
}

}  // namespace
}  // namespace defi_risk

int main(int argc, char** argv) {
    if (argc != 2) {
        std::cerr << "Укажите манифест контрольного набора НФТ-01\n";
        return 2;
    }
    try {
        const defi_risk::Dataset dataset(argv[1]);
        std::cout << std::setprecision(12);
        return defi_risk::measure(dataset) ? 0 : 1;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 2;
    }
}
