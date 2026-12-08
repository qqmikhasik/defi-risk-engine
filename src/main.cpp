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

constexpr const char* kUsage = R"(DeFi Risk Engine | справка

Запуск
  defi-risk-engine --help
  defi-risk-engine --config run.conf [--step]
  defi-risk-engine --check-history run.conf
  defi-risk-engine --prepare-history run.conf [--reuse <готовый.manifest> | --reuse-cache <частичный.manifest.rpc.sqlite>]
  defi-risk-engine <количество PT> <цена одного PT в USDC> <долг в USDC> <LLTV>
  LLTV задаётся долей: 0.915 означает порог ликвидации при LTV 91,5 %.

Для прогона создайте файл run.conf. На каждой строке запишите имя=значение.
Обязательные поля для всех режимов:
  mode        Режим работы. Выберите один из трёх вариантов ниже.
  market      Идентификатор рынка Morpho (0x и 64 шестнадцатеричные цифры)
              или aave-v3:0x<адрес залогового PT>.

Что указать для выбранного режима:
  backtest      Виртуальная позиция на истории. Нужны capital и один из dataset или recording.
  paper-trading Виртуальная позиция на новых блоках. Нужны capital и rpc.
  live          Рекомендации для реальной позиции. Нужны account и rpc.

Деньги и данные:
  capital     Собственный начальный капитал в USDC. Число больше нуля, до 6 знаков после точки.
  account     Публичный Ethereum-адрес наблюдаемого счёта (0x и 40 шестнадцатеричных цифр).
  rpc         HTTPS-адрес узла Ethereum. Несколько адресов разделяются запятыми.
  dataset     Путь к манифесту исторического набора.
  recording   В backtest читает сохранённый поток. В сетевом режиме сюда записывается поток.
  journal     Путь выходного журнала решений. По умолчанию decisions.jsonl.gz.
              Пути dataset и recording отсчитываются от файла настроек, journal от рабочей папки.

Настройки риска (доли вводятся через точку):
  target      Целевой LTV: долг / стоимость залога. По умолчанию 0.80 (80 %).
  depeg       Сценарное падение цены базового актива. 0.05 означает 5 %.
              Для Morpho с линейным дисконтом это обязательное поле.
  epsilon     Предел вероятности ликвидации за горизонт TWAP. По умолчанию 0.0001 (0,01 %).
              Допустимы значения строго между 0 и 1.
  twap_horizon_seconds  Горизонт прогноза TWAP в секундах. По умолчанию 10800 (3 часа).
  twap_paths            Число траекторий Монте-Карло. По умолчанию 200000.
  twap_seed             Начальное число генератора для повторяемого прогноза. По умолчанию 0.
  interval_minutes      Период вывода состояния в paper-trading и live. По умолчанию 10 минут.

История за свой период:
  start_date, end_date  Начало включается, конец исключается. Обе границы в UTC.
                        Формат YYYY-MM-DD либо YYYY-MM-DDTHH:MM:SSZ.
  history_bulk=sqd      При сборе разрешает пакетную загрузку данных о газе через SQD.
  --check-history       Проверяет границы периода и наличие рынка через rpc.
  --prepare-history     Собирает локальный архив для автономного запуска с --config.
  --reuse               Использует чтения из архива, указанного готовым манифестом.
  --reuse-cache         Продолжает сбор с сохранённым кешем чтений .rpc.sqlite.
  --step                Пошаговый просмотр backtest на контрольном наборе SQLite Morpho.
)";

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
