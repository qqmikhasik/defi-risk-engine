/// @file
/// @brief Прогноз TWAP и граница LTV по FR-RISK-07 и FR-RISK-13.

#pragma once

#include <array>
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

/// @brief Распределение достижения LLTV по минимальной цене на каждом пути.
class EmpiricalLiquidationRisk {
public:
    /// @brief Строит эмпирическое распределение порогов начального LTV.
    /// @throws std::invalid_argument если путей нет или пороги не конечны либо отрицательны.
    explicit EmpiricalLiquidationRisk(std::vector<double> thresholds);

    /// @brief Наибольший представимый начальный LTV с долей достижений не выше epsilon.
    /// @throws std::invalid_argument если epsilon вне [0, 1).
    double upper_ltv(double epsilon) const;

    /// @brief Доля путей, на которых достигнут LLTV при начальном LTV.
    /// @throws std::invalid_argument если LTV отрицательный или не конечный.
    double liquidation_probability(double initial_ltv) const;

private:
    std::vector<double> thresholds_;
};

/// @brief Действующий компонент гибридного оракула Ojo PT Feed.
enum class HybridOracleComponent {
    kTwap,            ///< TWAP Pendle (FEED_1).
    kLinearDiscount,  ///< Линейный дисконт (FEED_2).
};

/// @brief Ответы и время обновления двух фидов на одном блоке (FR-RISK-13).
struct HybridOracleSnapshot {
    std::uint64_t twap_price;         ///< Целое значение первого фида в общей точности фидов.
    std::uint64_t linear_price;       ///< Целое значение второго фида в той же точности.
    std::int64_t twap_updated_at;     ///< Время обновления TWAP, Unix-секунды.
    std::int64_t linear_updated_at;   ///< Время обновления линейного фида, Unix-секунды.
};

/// @brief Значение Ojo PT Feed на текущем блоке.
struct HybridOraclePrice {
    std::uint64_t price;               ///< Минимум ответов в исходных целых единицах.
    HybridOracleComponent component;   ///< Действующий компонент. При равенстве побеждает FEED_1.
};

/// @brief Выбирает минимальный ответ с учётом проверки давности обоих фидов.
/// @details В Ojo нулевое время обновления исключено из проверки давности.
/// @throws std::invalid_argument если ответ нулевой, датирован будущим или обновлён более суток назад.
HybridOraclePrice hybrid_oracle_price(const HybridOracleSnapshot& oracle, std::int64_t as_of);

/// @brief Порог начального LTV для одного пути гибридного оракула.
/// @details Аргументы цены выражены в одной единице. Минимумы включают начальный момент.
/// @throws std::invalid_argument при недопустимых ценах или LLTV.
double hybrid_liquidation_threshold(double lltv, double current_price,
                                    double twap_minimum, double linear_minimum);

/// @brief Результат прогноза по гибридному оракулу.
struct HybridTwapRiskResult;

/// @brief Рыночный прогноз. Один результат используется для любой позиции рынка.
class TwapRiskResult {
    EmpiricalLiquidationRisk risk_;

public:
    double upper_ltv;      ///< Верхняя граница LTV по допустимой доле путей.
    double max_twap_q99;   ///< Эмпирический квантиль 0,99 максимума TWAP.
    double max_twap_q999;  ///< Эмпирический квантиль 0,999 максимума TWAP.

    /// @brief Доля путей, на которых начальный LTV приводит к достижению LLTV.
    /// @throws std::invalid_argument если LTV отрицательный или не конечный.
    double liquidation_probability(double initial_ltv) const;

private:
    TwapRiskResult(std::vector<double> thresholds, double epsilon, double q99, double q999);

    friend TwapRiskResult estimate_twap_risk(const TwapRiskInput&, const TwapJumpModel&,
                                           const TwapRiskConfig&, std::uint64_t);
    friend HybridTwapRiskResult estimate_hybrid_twap_risk(
        const TwapRiskInput&, const TwapJumpModel&, const TwapRiskConfig&, std::uint64_t,
        const HybridOracleSnapshot&, double);

};

/// @brief Прогноз из рыночного снимка. Поток зависит от seed, event_id и номера пути.
/// @details TWAP требует исходной котировки на as_of - twap_seconds или раньше.
/// В прогнозе долг, объём залога и цена учётного актива фиксированы.
/// @throws std::invalid_argument если снимок или настройки непригодны.
TwapRiskResult estimate_twap_risk(const TwapRiskInput& input, const TwapJumpModel& model,
                                const TwapRiskConfig& config, std::uint64_t event_id);

/// @brief Прогноз гибридного оракула и его ответ на текущем блоке.
struct HybridTwapRiskResult {
    TwapRiskResult risk;           ///< Распределение достижения LLTV и единая граница LTV.
    HybridOraclePrice current;     ///< Текущая цена и действующий компонент.
};

/// @brief Моделирует минимум TWAP и линейного дисконта по FR-RISK-13.
/// @details Дисконт неотрицателен, учётный актив имеет постоянную цену. Сценарии TWAP
/// нормируются по наблюдённой цене TWAP. Каждая ветвь начинается от своего показания.
/// @throws std::invalid_argument если снимок, параметры модели либо годовая ставка недопустимы.
HybridTwapRiskResult estimate_hybrid_twap_risk(
    const TwapRiskInput& input, const TwapJumpModel& model, const TwapRiskConfig& config,
    std::uint64_t event_id, const HybridOracleSnapshot& oracle, double annual_linear_discount);

/// @brief Средняя квантильная потеря на участке выбора окна.
struct TwapWindowScore {
    std::int64_t days;   ///< Длина окна сделок в днях.
    double mean_loss;    ///< Среднее по прогнозам и двум уровням квантилей.
};

/// @brief Прогноз и наблюдавшийся максимум на одном отложенном горизонте (FR-RISK-07/К3).
struct TwapValidationForecast {
    std::int64_t origin;  ///< Начало трёхчасового прогноза, Unix-секунды.
    double observed;      ///< Фактический максимум средней ставки за следующие три часа.
    double q99;           ///< Предсказанный квантиль уровня 0,99.
    double q999;          ///< Предсказанный квантиль уровня 0,999.
};

/// @brief Результаты выбора окна и проверки превышений на более позднем участке.
struct TwapCalibrationAssessment {
    std::array<TwapWindowScore, 4> training_scores;  ///< Потери для окон 1, 3, 7 и 14 суток.
    std::int64_t selected_days;                      ///< Выбранная длина окна, при равенстве меньшая.
    std::size_t validation_count;                    ///< Число проверенных прогнозов.
    std::size_t q99_exceedances;                     ///< Число превышений квантиля 0,99.
    std::size_t q999_exceedances;                    ///< Число превышений квантиля 0,999.
    std::optional<bool> q99_binomial_compatible;     ///< Двусторонняя проверка уровня 5% для 0,01.
    std::optional<bool> q999_binomial_compatible;    ///< Двусторонняя проверка уровня 5% для 0,001.
    std::vector<TwapValidationForecast> validation_forecasts;  ///< Отложенные прогнозы для сверки.

    /// @brief Оба уровня прошли проверку на непересекающихся прогнозах.
    bool passed() const {
        return q99_binomial_compatible.value_or(false) && q999_binomial_compatible.value_or(false);
    }
};

/// @brief Сравнение окон на одинаковых моментах и проверка на отдельном участке (К3).
/// @details История подтверждена до observed_through. Для каждого прогноза нужны
/// 14 суток прошлых данных и следующие 3 часа. История будущего не входит в прогноз.
/// Биномиальная проверка выполняется для непересекающихся трёхчасовых прогнозов
/// при допущении, что превышения независимы.
/// @throws std::invalid_argument если участки пересекаются или данных недостаточно.
TwapCalibrationAssessment assess_twap_calibration_windows(
    std::span<const RateTrade> trades, std::int64_t observed_through,
    std::span<const std::int64_t> training_origins,
    std::span<const std::int64_t> validation_origins, std::int64_t twap_seconds,
    const TwapRiskConfig& config);

/// @brief Требуется ли расчёт на событии сделки или по прошествии часа.
bool twap_forecast_due(std::int64_t as_of, std::optional<std::int64_t> last_forecast,
                       bool is_trade);

}  // namespace defi_risk
