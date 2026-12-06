/// @file
/// @brief Прогноз TWAP и граница LTV по FR-RISK-07.

#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <vector>

namespace defi_risk {

/// @brief Сделка с новой величиной ln implied rate в годовом выражении.
struct RateTrade {
    std::int64_t timestamp;   ///< Время сделки в секундах.
    double log_implied_rate;  ///< Значение сразу после сделки.
};

/// @brief Калибровка пуассоновского потока и распределения скачков.
class TwapJumpModel {
public:
    /// @brief Интенсивность потока в сделках в секунду.
    double trades_per_second() const;

    /// @brief Доля наблюдений, при моделировании которых используется хвост Парето.
    double pareto_probability() const;

private:
    TwapJumpModel() = default;

    friend TwapJumpModel calibrate_twap_jumps(
        std::span<const RateTrade>, std::int64_t, std::int64_t);
    friend class TwapSimulator;

    double trades_per_second_ = 0;
    std::vector<double> body_;
    double tail_threshold_ = 0;
    double tail_shape_ = 0;
    double tail_scale_ = 0;
    double pareto_probability_ = 0;
};

/// @brief Калибровка по сделкам после window_start до as_of включительно.
/// @details Нужна исходная котировка на window_start или раньше. Сделки упорядочены
/// по времени. Сделки в одну секунду следуют в порядке рыночных событий.
/// @throws std::invalid_argument если окно или его история непригодны.
TwapJumpModel calibrate_twap_jumps(std::span<const RateTrade> trades,
                                  std::int64_t window_start, std::int64_t as_of);

/// @brief Снимок входов рынка для прогноза. Все времена даны в секундах.
struct TwapRiskInput {
    std::span<const RateTrade> trades;  ///< История до as_of включительно.
    std::int64_t as_of;                ///< Момент начала прогноза.
    std::int64_t maturity;             ///< Время погашения PT.
    std::int64_t twap_seconds;         ///< Длина окна оракула из контракта.
    double lltv;                       ///< Порог ликвидации рынка, доля из (0, 1).
};

/// @brief Настройки Монте-Карло и максимальная допустимая вероятность.
struct TwapRiskConfig {
    std::int64_t horizon_seconds = 10'800;  ///< Горизонт прогноза в секундах.
    double epsilon = 0.0001;                ///< Допустимая доля путей с достижением LLTV.
    std::size_t paths = 200'000;            ///< Число траекторий.
    std::uint64_t seed = 0;                 ///< Начальное состояние генератора.
};

/// @brief Рыночный прогноз. Один результат используется для любой позиции рынка.
class TwapRiskResult {
public:
    double upper_ltv;      ///< Верхняя граница LTV по допустимой доле путей.
    double max_twap_q99;   ///< Эмпирический квантиль 0,99 максимума TWAP.
    double max_twap_q999;  ///< Эмпирический квантиль 0,999 максимума TWAP.

    /// @brief Доля путей, на которых начальный LTV приводит к достижению LLTV.
    /// @throws std::invalid_argument если LTV отрицательный или не конечный.
    double liquidation_probability(double initial_ltv) const;

private:
    TwapRiskResult() = default;

    friend TwapRiskResult estimate_twap_risk(const TwapRiskInput&, const TwapJumpModel&,
                                           const TwapRiskConfig&, std::uint64_t);

    std::vector<double> path_thresholds_;
};

/// @brief Прогноз из рыночного снимка. Поток зависит от seed, event_id и номера пути.
/// @details TWAP требует исходной котировки на as_of - twap_seconds или раньше.
/// В прогнозе долг, объём залога и цена учётного актива фиксированы.
/// @throws std::invalid_argument если снимок или настройки непригодны.
TwapRiskResult estimate_twap_risk(const TwapRiskInput& input, const TwapJumpModel& model,
                                const TwapRiskConfig& config, std::uint64_t event_id);

/// @brief Требуется ли расчёт на событии сделки или по прошествии часа.
bool twap_forecast_due(std::int64_t as_of, std::optional<std::int64_t> last_forecast,
                       bool is_trade);

}  // namespace defi_risk
