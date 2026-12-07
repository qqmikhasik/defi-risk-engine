/// @file
/// @brief FR-MODE-01…06, FR-POS-01. Запуск режима работы или расчёт метрик Morpho.

#include <charconv>
#include <iostream>
#include <optional>
#include <stdexcept>
#include <string_view>
#include <system_error>

#include "aave_run.hpp"
#include "history_period.hpp"
#include "history_archive.hpp"
#include "morpho_position.hpp"
#include "run_backtest.hpp"
#include "network_run.hpp"

namespace {

constexpr const char* kUsage =
    "defi-risk-engine --config <файл.conf> [--step]\n"
    "defi-risk-engine --check-history <файл.conf>\n"
    "defi-risk-engine --prepare-history <файл.conf> [--reuse <готовый.manifest> | --reuse-cache <частичный.manifest.rpc.sqlite>]\n"
    "defi-risk-engine <залог PT> <цена PT в USDC> <долг USDC> <LLTV>\n"
    "defi-risk-engine --help\n\n"
    "В файле .conf задайте режим (mode) и один рынок (market).\n"
    "  backtest       Виртуальная позиция на истории. Укажите capital и dataset или recording.\n"
    "  paper-trading  Виртуальная позиция на новых блоках Ethereum. Укажите capital и rpc.\n"
    "  live           Наблюдение за публичной позицией. Укажите account и rpc.\n"
    "target задаёт целевой LTV в долях единицы, например 0.60.\n"
    "journal задаёт путь выходного журнала относительно текущей папки (decisions.jsonl.gz).\n"
    "--step включает пошаговый просмотр backtest на наборе SQLite Morpho.\n"
    "Для истории укажите rpc, start_date и end_date в UTC: YYYY-MM-DD либо YYYY-MM-DDTHH:MM:SSZ.\n"
    "Момент end_date исключается.\n"
    "--check-history проверяет доступность рынка на границах периода.\n"
    "--prepare-history собирает архив; затем --config запускает его офлайн.\n";

/// Разбирает число целиком; строку с лишними символами не принимает.
std::optional<double> parse_number(std::string_view text) {
    double value = 0.0;
    const char* const end = text.data() + text.size();
    const auto [stop, error] = std::from_chars(text.data(), end, value);
    if (error != std::errc{} || stop != end) {
        return std::nullopt;
    }
    return value;
}

}  // namespace

/// @brief Запускает расчёт по настройкам или печатает LTV и health factor.
/// @return 0 при успехе, 1 при недопустимых величинах, 2 при неверных аргументах.
int main(int argc, char* argv[]) {
    if (argc == 2 && std::string_view(argv[1]) == "--help") {
        std::cout << kUsage;
        return 0;
    }
    if (argc >= 2 && std::string_view(argv[1]) == "--prepare-history") {
        try {
            if (argc != 3 && !(argc == 5 && (std::string_view(argv[3]) == "--reuse" || std::string_view(argv[3]) == "--reuse-cache")))
                throw std::invalid_argument("--prepare-history <файл.conf> [--reuse <готовый.manifest> | --reuse-cache <частичный.manifest.rpc.sqlite>]");
            defi_risk::install_stop_signals();
            return defi_risk::prepare_history(argv[2], argc == 5 ? argv[4] : "", argc == 5 && std::string_view(argv[3]) == "--reuse-cache");
        } catch (const std::exception& error) {
            std::cerr << "Ошибка: " << error.what() << '\n';
            return 1;
        }
    }
    if (argc >= 2 && std::string_view(argv[1]) == "--check-history") {
        try {
            if (argc != 3) throw std::invalid_argument("--check-history требует путь к конфигурации backtest");
            return defi_risk::check_history(argv[2]);
        } catch (const std::exception& error) {
            std::cerr << "Ошибка: " << error.what() << '\n';
            return 1;
        }
    }
    if (argc >= 2 && std::string_view(argv[1]) == "--config") {
        try {
            if (argc != 3 && !(argc == 4 && std::string_view(argv[3]) == "--step"))
                throw std::invalid_argument("Использование: defi-risk-engine --config <файл> [--step]");
            const auto settings = defi_risk::read_settings(argv[2]);
            defi_risk::install_stop_signals();
            if (settings.period) {
                if (argc == 4) throw std::invalid_argument("--step доступен для контрольного SQLite");
                return defi_risk::run_history(settings);
            }
            if (defi_risk::is_aave_market(settings.market)) {
                if (argc == 4) throw std::invalid_argument("--step недоступен для источника Aave");
                return defi_risk::run_aave(settings);
            }
            if (settings.mode == "backtest" && settings.recording.empty())
                return defi_risk::run_backtest(settings, argc == 4);
            if (argc == 4) throw std::invalid_argument("--step доступен для фиксированного SQLite");
            if (settings.mode == "backtest") return defi_risk::replay_recording(settings);
            return defi_risk::run_network(settings);
        } catch (const std::exception& error) {
            std::cerr << "Ошибка: " << error.what() << '\n';
            return 1;
        }
    }
    if (argc != 5) {
        std::cerr << kUsage;
        return 2;
    }
    double values[4];
    for (int i = 0; i < 4; ++i) {
        const std::optional<double> value = parse_number(argv[i + 1]);
        if (!value) {
            std::cerr << "Не число: " << argv[i + 1] << '\n' << kUsage;
            return 2;
        }
        values[i] = *value;
    }
    const defi_risk::MorphoPosition position{values[0], values[1], values[2], values[3]};
    try {
        const double ltv = defi_risk::ltv(position);
        const double health_factor = defi_risk::health_factor(position);
        std::cout << "LTV: " << ltv << '\n' << "Health factor: " << health_factor << '\n';
    } catch (const std::invalid_argument& error) {
        std::cerr << "Ошибка: " << error.what() << '\n';
        return 1;
    }
    return 0;
}
