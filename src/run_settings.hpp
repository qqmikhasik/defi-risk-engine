/// @file
/// @brief FR-MODE-05. Проверка настроек прогона.
#pragma once
#include "history_dates.hpp"
#include "protocol_uint.hpp"
#include <optional>
#include "risk_model.hpp"
#include <filesystem>
#include <map>
#include <string>

namespace defi_risk {
/// Пары имя=значение из одного файла; неизвестные и повторные поля проверяет вызывающий код.
std::map<std::string, std::string> read_fields(const std::filesystem::path& path);

/// Отклоняет совпадающие пути входных и выходных файлов, включая жёсткие ссылки.
void require_distinct_paths(const std::filesystem::path& input, const std::filesystem::path& output);

/// Настройки после проверки обязательных полей и диапазонов.
struct RunSettings {
    std::string mode;  ///< Режим из файла настроек.
    std::string market;  ///< Идентификатор кредитного рынка.
    std::string account;  ///< Адрес наблюдаемого счёта в live.
    std::string rpc;  ///< Адреса источников Ethereum.
    std::optional<HistoryPeriod> period;  ///< Запрошенный полуоткрытый интервал UTC в backtest.
    /// Канонические крайние блоки архивного прогона, разрешённые из UTC при загрузке.
    std::optional<std::pair<std::uint64_t, std::uint64_t>> historical_blocks;
    bool bulk_history{};  ///< При сетевом сборе разрешена пакетная загрузка цен газа из публичного SQD.
    std::filesystem::path dataset;  ///< Манифест исторического набора.
    std::filesystem::path journal;  ///< Выходной gzip-журнал решений.
    std::filesystem::path recording;  ///< Файл записи или повтора сетевой доставки.
    UInt256 capital;  ///< Минимальные единицы USDC (6 знаков).
    double target{.8};  ///< Целевой LTV при открытии и ребалансировке.
    double epsilon{TwapRiskConfig{}.epsilon};  ///< Допустимая вероятность ликвидации на горизонте прогноза.
    double depeg{};  ///< Стрессовое относительное падение цены базового актива.
    bool has_depeg{};  ///< Пользователь задал сценарий depeg.
    unsigned interval_minutes{10};  ///< Период вывода состояния позиции в минутах.
    std::int64_t twap_horizon_seconds{TwapRiskConfig{}.horizon_seconds};  ///< Горизонт Монте-Карло.
    std::size_t twap_paths{TwapRiskConfig{}.paths};  ///< Число траекторий на один прогноз.
    std::uint64_t twap_seed{TwapRiskConfig{}.seed};  ///< Начальное состояние генератора.

    /// Параметры, общие для расчёта TWAP и заголовка журнала.
    TwapRiskConfig twap_config() const { return {twap_horizon_seconds, epsilon, twap_paths, twap_seed}; }
};

/// Читает конфигурацию и разрешает пути входных файлов относительно неё.
RunSettings read_settings(const std::filesystem::path& path);

/// Число без пробелов и посторонних символов в конце.
double finite_number(const std::string& value, const std::string& parameter,
                     const std::string& expectation = "требуется конечное число");
}
