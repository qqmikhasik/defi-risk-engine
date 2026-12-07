/// @file
/// @brief Воспроизводимая проверка окна на открытой истории PT-sUSDe (FR-RISK-07/К3).

#include "risk_model.hpp"

#include <algorithm>
#include <array>
#include <charconv>
#include <chrono>
#include <cstdint>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <limits>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

namespace defi_risk {
namespace {

constexpr std::int64_t kHourSeconds = 3600;
constexpr std::int64_t kDaySeconds = 24 * kHourSeconds;
constexpr std::int64_t kTwapSeconds = 900;

constexpr std::int64_t utc_day(int year_number, unsigned month_number, unsigned day_number) {
    const std::chrono::sys_days date{std::chrono::year{year_number}
        / std::chrono::month{month_number} / std::chrono::day{day_number}};
    return std::chrono::duration_cast<std::chrono::seconds>(date.time_since_epoch()).count();
}

std::vector<std::int64_t> forecast_origins(std::int64_t first, std::int64_t stop, std::int64_t interval) {
    std::vector<std::int64_t> result;
    for (std::int64_t time = first; time < stop; time += interval) {
        result.push_back(time);
    }
    return result;
}

std::uint64_t unsigned_field(std::string_view& row) {
    const auto comma = row.find(',');
    if (comma == std::string_view::npos) {
        throw std::invalid_argument("Ожидался разделитель полей CSV");
    }
    std::uint64_t result = 0;
    const auto [end, error] = std::from_chars(row.data(), row.data() + comma, result);
    if (error != std::errc{} || end != row.data() + comma) {
        throw std::invalid_argument("Недопустимое целое число в истории сделок");
    }
    row.remove_prefix(comma + 1);
    return result;
}

std::vector<RateTrade> read_trades(const char* path) {
    std::ifstream input(path);
    std::string line;
    constexpr std::string_view kHeader =
        "block,swap_log_index,rate_log_index,timestamp,last_ln_implied_rate_wad,block_hash";
    if (!std::getline(input, line) || (line != kHeader && line != std::string(kHeader) + '\r')) {
        throw std::invalid_argument("Файл истории PT-sUSDe не найден или имеет неверный заголовок");
    }
    std::vector<RateTrade> trades;
    std::pair<std::uint64_t, std::uint64_t> previous{};
    while (std::getline(input, line)) {
        std::string_view fields(line);
        const auto block = unsigned_field(fields);
        const auto swap_log = unsigned_field(fields);
        const auto update_log = unsigned_field(fields);
        const auto timestamp = unsigned_field(fields);
        const auto rate_wad = unsigned_field(fields);
        const std::pair key{block, swap_log};
        if (key <= previous || update_log >= swap_log || !std::in_range<std::int64_t>(timestamp)
            || !fields.starts_with("0x") || (fields.size() != 66 && fields.size() != 67)) {
            throw std::invalid_argument("Нарушен порядок сделок или обновлений ставки");
        }
        previous = key;
        trades.push_back({static_cast<std::int64_t>(timestamp), static_cast<double>(rate_wad) / 1e18});
    }
    if (!input.eof() || trades.empty()) {
        throw std::invalid_argument("Не удалось прочитать историю сделок");
    }
    return trades;
}

void print_validation(std::string_view label, std::size_t exceedances, double probability,
                      std::size_t observations, std::optional<bool> compatible) {
    std::cout << label << " exceedances=" << exceedances << '/' << observations
              << " expected=" << probability * static_cast<double>(observations)
              << " binomial_5_percent=";
    if (compatible) {
        std::cout << (*compatible ? "compatible" : "incompatible");
    } else {
        std::cout << "unavailable";
    }
    std::cout << '\n';
}

bool run_history(const char* path, bool show_forecasts) {
    // Параметры определены до сравнения результатов. Участок выбора окна заканчивается
    // раньше первой проверочной точки. Все даты в UTC, история начинается 25.03.2025.
    const auto training = forecast_origins(utc_day(2025, 4, 14), utc_day(2025, 5, 12), kDaySeconds);
    const auto validation = forecast_origins(utc_day(2025, 5, 12),
                                              utc_day(2025, 7, 30) - 3 * kHourSeconds,
                                              3 * kHourSeconds);
    const auto trades = read_trades(path);
    const TwapRiskConfig config{.seed = 0x6bd1abfe89c55021ULL};
    std::cout << "market=0x4339ffe2b7592dc783ed13cce310531ab366deac"
              << " swaps=" << trades.size() << " twap_seconds=" << kTwapSeconds
              << " paths=" << config.paths << " seed=" << config.seed
              << " training_origins=" << training.size()
              << " validation_origins=" << validation.size() << '\n' << std::flush;

    const auto result = assess_twap_calibration_windows(
        trades, utc_day(2025, 7, 30) - 1, training, validation, kTwapSeconds, config);

    for (const auto& score : result.training_scores) {
        std::cout << "window_days=" << score.days << " mean_quantile_loss=" << score.mean_loss << '\n';
    }
    std::cout << "selected_days=" << result.selected_days << '\n';
    print_validation("q99", result.q99_exceedances, 0.01, result.validation_count,
                     result.q99_binomial_compatible);
    print_validation("q999", result.q999_exceedances, 0.001, result.validation_count,
                     result.q999_binomial_compatible);
    if (show_forecasts) {
        std::cout << "origin_utc,observed,q99,q999\n" << std::setprecision(std::numeric_limits<double>::max_digits10);
        for (const auto& forecast : result.validation_forecasts) {
            std::cout << forecast.origin << ',' << forecast.observed << ',' << forecast.q99 << ','
                      << forecast.q999 << '\n';
        }
    }
    return result.passed();
}

// Окно 14 суток выбрано на июльском PT. На новом рынке его фиксируем до расчёта прогнозов.
void february_holdout(const char* path) {
    const auto trades = read_trades(path);
    const auto start = utc_day(2026, 1, 10);
    const auto stop = utc_day(2026, 2, 5);
    constexpr std::int64_t horizon = 3 * kHourSeconds;
    constexpr std::int64_t calibration = 14 * kDaySeconds;
    constexpr std::int64_t maturity = 1770249600;
    const TwapRiskConfig config{.seed = 0x6bd1abfe89c55021ULL};
    if (trades.front().timestamp > start - calibration) {
        throw std::invalid_argument("Начальная история февраля короче выбранного окна");
    }
    std::cout << "origin_utc,q99,q999\n" << std::setprecision(std::numeric_limits<double>::max_digits10);
    for (auto origin = start; origin + horizon <= stop; origin += horizon) {
        const auto end = std::upper_bound(trades.begin(), trades.end(), origin,
            [](auto time, const RateTrade& row) { return time < row.timestamp; });
        const std::span<const RateTrade> prefix(trades.begin(), end);
        auto model = calibrate_twap_jumps(prefix, origin - calibration, origin);
        // Порог LLTV используется только для распределения LTV; оба квантили зависят
        // от пути ставки. Берём контрактное значение февральского рынка из архива.
        const TwapRiskInput input{prefix, origin, maturity, kTwapSeconds, 0.915};
        const auto result = estimate_twap_risk(input, model, config, static_cast<std::uint64_t>(origin));
        std::cout << origin << ',' << result.max_twap_q99 << ',' << result.max_twap_q999 << '\n';
    }
}
}  // namespace
}  // namespace defi_risk

int main(int argc, char** argv) {
    if (argc == 3 && std::string_view(argv[2]) == "--february-holdout") {
        try {
            defi_risk::february_holdout(argv[1]);
            return 0;
        } catch (const std::exception& error) {
            std::cerr << error.what() << '\n';
            return 2;
        }
    }
    const bool show_forecasts = argc == 3 && std::string_view(argv[2]) == "--forecasts";
    if (argc != 2 && !show_forecasts) {
        std::cerr << "Укажите CSV с событиями PT-sUSDe для проверки FR-RISK-07/К3 и при необходимости --forecasts\n";
        return 2;
    }
    try {
        std::cout << std::setprecision(12);
        return defi_risk::run_history(argv[1], show_forecasts) ? 0 : 1;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 2;
    }
}
