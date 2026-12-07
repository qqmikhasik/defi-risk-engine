/// @file
/// @brief Калибровка скачков, моделирование TWAP и граница LTV (FR-RISK-07, FR-RISK-13).

#include "risk_model.hpp"

#include <algorithm>
#include <cmath>
#include <limits>
#include <stdexcept>
#include <utility>

namespace defi_risk {
namespace {

constexpr double kSecondsPerYear = 365.0 * 24 * 60 * 60;
constexpr std::int64_t kSecondsPerHour = 3600;
constexpr std::int64_t kSecondsPerDay = 24 * kSecondsPerHour;
constexpr std::int64_t kValidationHorizon = 3 * kSecondsPerHour;
constexpr std::array<std::int64_t, 4> kCalibrationDays{1, 3, 7, 14};
constexpr std::uint64_t kModelVersion = 1;
constexpr std::uint64_t kStreamIncrement = 0x9e3779b97f4a7c15ULL;

void validate_trades(std::span<const RateTrade> trades) {
    for (std::size_t index = 0; index < trades.size(); ++index) {
        if (trades[index].timestamp < 0 || !std::isfinite(trades[index].log_implied_rate)) {
            throw std::invalid_argument("Недопустимое время или ln implied rate сделки");
        }
        if (index > 0 && trades[index].timestamp < trades[index - 1].timestamp) {
            throw std::invalid_argument("Сделки должны идти по времени");
        }
    }
}

auto after_time(std::span<const RateTrade> trades, std::int64_t timestamp) {
    return std::upper_bound(trades.begin(), trades.end(), timestamp,
                            [](std::int64_t time, const RateTrade& trade) {
                                return time < trade.timestamp;
                            });
}

std::uint64_t mix(std::uint64_t value) {
    value = (value ^ (value >> 30)) * 0xbf58476d1ce4e5b9ULL;
    value = (value ^ (value >> 27)) * 0x94d049bb133111ebULL;
    return value ^ (value >> 31);
}

std::uint64_t stream_for_event(std::uint64_t seed, std::uint64_t event_id) {
    return mix(mix(kModelVersion) ^ mix(seed) ^ event_id);
}

std::uint64_t stream_for_path(std::uint64_t event_stream, std::size_t path) {
    return mix(event_stream + path * kStreamIncrement);
}

double uniform_open(std::uint64_t& state) {
    state += kStreamIncrement;
    return (static_cast<double>(mix(state) >> 12) + 0.5) * 0x1p-52;
}

struct RateChange {
    double timestamp;
    double rate;
};

struct PathMaxima {
    double twap;
    double log_discount_seconds;
};

double log_discount_seconds(double average, double remaining) {
    return average * std::max(remaining, 0.0);
}

// Между сделкой и выходом старой сделки из окна средняя ставка линейна.
// До погашения произведение средней ставки на остаток срока квадратично.
double max_log_discount_seconds(double average, double slope, double remaining,
                                double duration) {
    const double start = log_discount_seconds(average, remaining);
    const double end = log_discount_seconds(average + slope * duration, remaining - duration);
    if (slope <= 0 || remaining <= 0) {
        return std::max(start, end);
    }
    const double vertex = (remaining - average / slope) / 2;
    if (vertex > 0 && vertex < std::min(duration, remaining)) {
        return std::max({start, end, (average + slope * vertex) * (remaining - vertex)});
    }
    return std::max(start, end);
}

double empirical_quantile(std::vector<double>& values, std::size_t numerator,
                          std::size_t denominator) {
    // Ранг ceil(q N), вычисленный в целых числах без переполнения произведения q N.
    const auto count = values.size();
    const auto rank = (count / denominator) * numerator
                    + ((count % denominator) * numerator + denominator - 1) / denominator;
    const auto element = values.begin() + static_cast<std::ptrdiff_t>(rank - 1);
    std::nth_element(values.begin(), element, values.end());
    return *element;
}

}  // namespace

double TwapJumpModel::trades_per_second() const {
    return trades_per_second_;
}

double TwapJumpModel::pareto_probability() const {
    return pareto_probability_;
}

TwapJumpModel calibrate_twap_jumps(std::span<const RateTrade> trades,
                                  std::int64_t window_start, std::int64_t as_of) {
    if (window_start < 0 || as_of <= window_start) {
        throw std::invalid_argument("Окно калибровки должно иметь положительную длительность");
    }
    validate_trades(trades);
    const auto first = after_time(trades, window_start);
    if (first == trades.begin()) {
        throw std::invalid_argument("Нет ставки на начало окна калибровки");
    }
    const auto last = after_time(trades, as_of);
    TwapJumpModel model;
    const auto count = static_cast<std::size_t>(last - first);
    model.trades_per_second_ = static_cast<double>(count) / static_cast<double>(as_of - window_start);
    model.body_.reserve(count);
    for (auto trade = first; trade != last; ++trade) {
        const double jump = trade->log_implied_rate - (trade - 1)->log_implied_rate;
        if (!std::isfinite(jump)) {
            throw std::invalid_argument("Размер скачка ставки не конечен");
        }
        model.body_.push_back(jump);
    }

    // Отделяем наблюдения строго выше 90-го процентиля. При недостатке различных
    // превышений параметры хвоста не определяются, сохраняется эмпирическая выборка.
    const auto tail_capacity = count / 10;
    if (tail_capacity < 2) {
        return model;
    }
    auto threshold = model.body_.begin() + static_cast<std::ptrdiff_t>(count - tail_capacity - 1);
    std::nth_element(model.body_.begin(), threshold, model.body_.end());
    const double threshold_value = *threshold;
    const auto tail = std::partition(model.body_.begin(), model.body_.end(),
                                     [threshold_value](double jump) {
                                         return jump <= threshold_value;
                                     });
    const auto tail_count = static_cast<std::size_t>(model.body_.end() - tail);
    if (tail_count < 2) {
        return model;
    }
    double mean = 0;
    double sum_squares = 0;
    std::size_t observations = 0;
    for (auto jump = tail; jump != model.body_.end(); ++jump) {
        const double excess = *jump - threshold_value;
        const double delta = excess - mean;
        ++observations;
        mean += delta / static_cast<double>(observations);
        sum_squares += delta * (excess - mean);
    }
    const double variance = sum_squares / static_cast<double>(tail_count);
    if (variance <= 0 || !std::isfinite(variance)) {
        return model;
    }

    // Метод моментов для превышений обобщённого распределения Парето.
    const double shape = 0.5 * (1 - mean * (mean / variance));
    const double scale = mean * (1 - shape);
    if (scale <= 0 || !std::isfinite(scale)) {
        return model;
    }
    model.tail_threshold_ = threshold_value;
    model.tail_shape_ = shape;
    model.tail_scale_ = scale;
    model.pareto_probability_ = static_cast<double>(tail_count) / static_cast<double>(count);
    model.body_.erase(tail, model.body_.end());
    return model;
}

/// Моделирует траекторию оконной ставки на заданном горизонте.
class TwapSimulator {
public:
    /// Готовит начальную историю интеграла и параметры траектории.
    TwapSimulator(std::span<const RateTrade> trades, std::int64_t as_of,
                  std::int64_t window, const TwapJumpModel& model, double horizon,
                  std::int64_t seconds_to_maturity = 0)
        : model_(model), horizon_(horizon), window_(static_cast<double>(window)),
          remaining_(static_cast<double>(seconds_to_maturity)) {
        const auto first = after_time(trades, as_of - window);
        if (first == trades.begin()) {
            throw std::invalid_argument("Нет ставки на начало окна TWAP");
        }
        start_left_rate_ = (first - 1)->log_implied_rate;
        double rate = start_left_rate_;
        double time = -window_;
        double area = 0;
        for (auto trade = first; trade != trades.end(); ++trade) {
            const double timestamp = static_cast<double>(trade->timestamp - as_of);
            area += rate * (timestamp - time);
            time = timestamp;
            rate = trade->log_implied_rate;
            changes_.push_back({timestamp, rate});
        }
        start_right_rate_ = rate;
        start_average_ = (area - rate * time) / window_;
        history_size_ = changes_.size();
    }

    /// Возвращает начальный логарифмический дисконт в единицах ставка × секунды.
    double start_log_discount_seconds() const {
        return log_discount_seconds(start_average_, remaining_);
    }

    /// Вычисляет максимумы одной траектории для заданного состояния генератора.
    PathMaxima run(std::uint64_t state) {
        changes_.resize(history_size_);
        double time = 0;
        double average = start_average_;
        double left_rate = start_left_rate_;
        double right_rate = start_right_rate_;
        auto maxima = PathMaxima{average, start_log_discount_seconds()};
        std::size_t leaving_index = 0;
        double next_trade = wait_time(state);

        while (time < horizon_) {
            const double next_exit = leaving_index < changes_.size()
                ? changes_[leaving_index].timestamp + window_
                : std::numeric_limits<double>::infinity();
            const double end = std::min({next_trade, next_exit, horizon_});
            const double slope = (right_rate - left_rate) / window_;
            const double duration = end - time;
            maxima.log_discount_seconds = std::max(
                maxima.log_discount_seconds,
                max_log_discount_seconds(average, slope, remaining_ - time, duration));
            average += duration * slope;
            maxima.twap = std::max(maxima.twap, average);
            time = end;
            if (time == horizon_) {
                break;
            }
            if (time == next_exit) {
                left_rate = changes_[leaving_index++].rate;
            }
            if (time == next_trade) {
                right_rate += draw_jump(state);
                changes_.push_back({time, right_rate});
                next_trade = time + wait_time(state);
                if (next_trade <= time) {
                    throw std::invalid_argument("Неразличимые моменты модельных сделок");
                }
            }
        }
        if (!std::isfinite(maxima.twap) || !std::isfinite(maxima.log_discount_seconds)) {
            throw std::invalid_argument("Модель дала не конечное значение TWAP или цены");
        }
        return maxima;
    }

private:
    double wait_time(std::uint64_t& state) const {
        if (model_.trades_per_second_ == 0) {
            return std::numeric_limits<double>::infinity();
        }
        return -std::log(uniform_open(state)) / model_.trades_per_second_;
    }

    double draw_jump(std::uint64_t& state) const {
        const double u = uniform_open(state);
        const double body_weight = 1 - model_.pareto_probability_;
        if (u < body_weight) {
            const auto size = model_.body_.size();
            const auto index = static_cast<std::size_t>(u / body_weight * static_cast<double>(size));
            return model_.body_[std::min(index, size - 1)];
        }
        const double exponential = -std::log((1 - u) / model_.pareto_probability_);
        const double shape = model_.tail_shape_;
        const double excess = shape == 0
            ? model_.tail_scale_ * exponential
            : model_.tail_scale_ * (std::expm1(shape * exponential) / shape);
        return model_.tail_threshold_ + excess;
    }

    const TwapJumpModel& model_;
    const double horizon_;
    const double window_;
    const double remaining_;
    std::vector<RateChange> changes_;
    std::size_t history_size_ = 0;
    double start_left_rate_ = 0;
    double start_right_rate_ = 0;
    double start_average_ = 0;
};

EmpiricalLiquidationRisk::EmpiricalLiquidationRisk(std::vector<double> thresholds)
    : thresholds_(std::move(thresholds)) {
    if (thresholds_.empty() || std::any_of(thresholds_.begin(), thresholds_.end(), [](double value) {
            return value < 0 || !std::isfinite(value);
        })) {
        throw std::invalid_argument("Нет порогов ликвидации или отдельные пороги недопустимы");
    }
    std::sort(thresholds_.begin(), thresholds_.end());
}

double EmpiricalLiquidationRisk::upper_ltv(double epsilon) const {
    if (!(epsilon >= 0 && epsilon < 1)) {
        throw std::invalid_argument("Допустимая вероятность должна быть в интервале [0, 1)");
    }
    const auto count = thresholds_.size();
    const auto paths = static_cast<double>(count);
    auto allowed_hits = std::min(count - 1, static_cast<std::size_t>(epsilon * paths));
    if (allowed_hits + 1 < count && static_cast<double>(allowed_hits + 1) / paths <= epsilon) {
        ++allowed_hits;
    }
    if (static_cast<double>(allowed_hits) / paths > epsilon) {
        --allowed_hits;
    }
    // Равенство порогу уже считается достижением; берём предыдущий представимый LTV.
    return std::nextafter(thresholds_[allowed_hits], 0.0);
}

double EmpiricalLiquidationRisk::liquidation_probability(double initial_ltv) const {
    if (!std::isfinite(initial_ltv) || initial_ltv < 0) {
        throw std::invalid_argument("Начальный LTV должен быть конечным и неотрицательным");
    }
    if (initial_ltv == 0) {
        return 0;
    }
    const auto hits = std::upper_bound(thresholds_.begin(), thresholds_.end(), initial_ltv)
                    - thresholds_.begin();
    return static_cast<double>(hits) / static_cast<double>(thresholds_.size());
}

TwapRiskResult::TwapRiskResult(std::vector<double> thresholds, double epsilon,
                               double q99, double q999)
    : risk_(std::move(thresholds)), upper_ltv(risk_.upper_ltv(epsilon)),
      max_twap_q99(q99), max_twap_q999(q999) {}

double TwapRiskResult::liquidation_probability(double initial_ltv) const {
    return risk_.liquidation_probability(initial_ltv);
}

HybridOraclePrice hybrid_oracle_price(const HybridOracleSnapshot& oracle, std::int64_t as_of) {
    const auto valid_time = [as_of](std::int64_t updated) {
        return updated >= 0 && updated <= as_of
            && (updated == 0 || as_of - updated <= kSecondsPerDay);
    };
    if (oracle.twap_price == 0 || oracle.linear_price == 0) {
        throw std::invalid_argument("Фид гибридного оракула вернул нулевую цену");
    }
    if (!valid_time(oracle.twap_updated_at) || !valid_time(oracle.linear_updated_at)) {
        throw std::invalid_argument("Недопустимое время обновления фида гибридного оракула");
    }
    if (oracle.twap_price <= oracle.linear_price) {
        return {oracle.twap_price, HybridOracleComponent::kTwap};
    }
    return {oracle.linear_price, HybridOracleComponent::kLinearDiscount};
}

double hybrid_liquidation_threshold(double lltv, double current_price,
                                    double twap_minimum, double linear_minimum) {
    if (!(lltv > 0 && lltv < 1) || !(current_price > 0 && std::isfinite(current_price))
        || !(twap_minimum >= 0 && std::isfinite(twap_minimum))
        || !(linear_minimum >= 0 && std::isfinite(linear_minimum))) {
        throw std::invalid_argument("Недопустимые цены прогноза гибридного оракула или LLTV");
    }
    // На каждом t обе цены не меньше своих минимумов. В момент, когда
    // достигается меньший из двух минимумов, достигается и минимум гибрида.
    const double minimum_price = std::min(twap_minimum, linear_minimum);
    if (minimum_price > current_price) {
        throw std::invalid_argument("Минимум гибридной цены должен учитывать начальный момент");
    }
    return lltv * (minimum_price / current_price);
}

namespace {

struct HybridNormalization {
    double twap_at_start;
    double linear_at_start;
    double hybrid_at_start;
};

struct SimulatedRisk {
    std::vector<double> thresholds;
    double q99;
    double q999;
};

SimulatedRisk simulate_twap_risk(const TwapRiskInput& input, const TwapJumpModel& model,
                                const TwapRiskConfig& config, std::uint64_t event_id,
                                const std::optional<HybridNormalization>& hybrid) {
    if (input.twap_seconds <= 0 || input.as_of < input.twap_seconds || input.maturity < 0
        || !(input.lltv > 0 && input.lltv < 1) || config.paths == 0
        || config.horizon_seconds <= 0 || !(config.epsilon >= 0 && config.epsilon < 1)) {
        throw std::invalid_argument("Недопустимый снимок рынка или настройки прогноза");
    }
    validate_trades(input.trades);
    if (input.trades.empty() || input.trades.back().timestamp > input.as_of) {
        throw std::invalid_argument("История TWAP пуста или содержит будущую сделку");
    }

    TwapSimulator simulator(input.trades, input.as_of, input.twap_seconds, model,
                            static_cast<double>(config.horizon_seconds), input.maturity - input.as_of);
    std::vector<double> thresholds;
    thresholds.reserve(config.paths);
    std::vector<double> max_twap;
    max_twap.reserve(config.paths);

    // Для пуска с LTV = L максимум LTV на пути равен L * price(0) / min(price).
    // Сохраняем первое значение начального LTV, при котором каждый путь достигает LLTV.
    const auto market_stream = stream_for_event(config.seed, event_id);
    const double initial_discount = simulator.start_log_discount_seconds();
    for (std::size_t path = 0; path < config.paths; ++path) {
        const auto maxima = simulator.run(stream_for_path(market_stream, path));
        const double twap_ratio = std::exp(
            (initial_discount - maxima.log_discount_seconds) / kSecondsPerYear);
        // При фиксированной цене учётного актива и d >= 0 линейная цена
        // 1 - d tau возрастает до погашения, а затем постоянна. Её минимум в t=0.
        const double threshold = hybrid
            ? hybrid_liquidation_threshold(input.lltv, hybrid->hybrid_at_start,
                                           hybrid->twap_at_start * twap_ratio,
                                           hybrid->linear_at_start)
            : input.lltv * twap_ratio;
        thresholds.push_back(threshold);
        max_twap.push_back(maxima.twap);
    }

    const double q99 = empirical_quantile(max_twap, 99, 100);
    const double q999 = empirical_quantile(max_twap, 999, 1000);
    return {std::move(thresholds), q99, q999};
}

}  // namespace

TwapRiskResult estimate_twap_risk(const TwapRiskInput& input, const TwapJumpModel& model,
                                const TwapRiskConfig& config, std::uint64_t event_id) {
    auto [thresholds, q99, q999] = simulate_twap_risk(input, model, config, event_id, std::nullopt);
    return TwapRiskResult(std::move(thresholds), config.epsilon, q99, q999);
}

HybridTwapRiskResult estimate_hybrid_twap_risk(
    const TwapRiskInput& input, const TwapJumpModel& model, const TwapRiskConfig& config,
    std::uint64_t event_id, const HybridOracleSnapshot& oracle, double annual_linear_discount) {
    const auto current = hybrid_oracle_price(oracle, input.as_of);
    if (input.maturity < 0 || !(annual_linear_discount >= 0 && std::isfinite(annual_linear_discount))) {
        throw std::invalid_argument("Недопустимые срок погашения или годовой линейный дисконт");
    }
    const double remaining = static_cast<double>(std::max(input.maturity - input.as_of, std::int64_t{0}));
    if (annual_linear_discount * (remaining / kSecondsPerYear) >= 1) {
        throw std::invalid_argument("Прогноз линейной цены требует положительной начальной цены");
    }

    const HybridNormalization normalization{
        static_cast<double>(oracle.twap_price), static_cast<double>(oracle.linear_price),
        static_cast<double>(current.price)};
    auto [thresholds, q99, q999] = simulate_twap_risk(input, model, config, event_id, normalization);
    return {TwapRiskResult(std::move(thresholds), config.epsilon, q99, q999), current};
}

namespace {

double observed_twap_max(std::span<const RateTrade> trades, std::int64_t origin,
                         std::int64_t window_seconds) {
    const auto left = after_time(trades, origin - window_seconds);
    const auto end = after_time(trades, origin + kValidationHorizon);
    const auto window = static_cast<double>(window_seconds);
    std::vector<RateChange> curve{{-window, (left - 1)->log_implied_rate}};
    std::vector<double> integrals{0};
    std::vector<double> knots{0, kValidationHorizon};
    for (auto trade = left; trade != end; ++trade) {
        const auto offset = static_cast<double>(trade->timestamp - origin);
        integrals.push_back(integrals.back() + curve.back().rate * (offset - curve.back().timestamp));
        curve.push_back({offset, trade->log_implied_rate});
        if (offset > 0) {
            knots.push_back(offset);
        }
        if (offset + window < kValidationHorizon) {
            knots.push_back(offset + window);
        }
    }

    const auto integral = [&curve, &integrals](double time) {
        const auto point = std::upper_bound(curve.begin(), curve.end(), time,
                                            [](double offset, const RateChange& change) {
                                                return offset < change.timestamp;
                                            }) - 1;
        const auto index = static_cast<std::size_t>(point - curve.begin());
        return integrals[index] + point->rate * (time - point->timestamp);
    };
    double maximum = -std::numeric_limits<double>::infinity();
    for (const double time : knots) {
        maximum = std::max(maximum, (integral(time) - integral(time - window)) / window);
    }
    return maximum;
}

struct RateQuantiles {
    double q99;
    double q999;
};

RateQuantiles predict_twap_quantiles(std::span<const RateTrade> trades, std::int64_t origin,
                                     std::int64_t twap_seconds, std::int64_t calibration_days,
                                     const TwapRiskConfig& config) {
    const auto known_count = static_cast<std::size_t>(after_time(trades, origin) - trades.begin());
    const auto known = trades.first(known_count);
    const auto model = calibrate_twap_jumps(known, origin - calibration_days * kSecondsPerDay, origin);
    TwapSimulator simulator(known, origin, twap_seconds, model, kValidationHorizon);
    const auto event_stream = stream_for_event(config.seed, static_cast<std::uint64_t>(origin));
    std::vector<double> maxima;
    maxima.reserve(config.paths);
    for (std::size_t path = 0; path < config.paths; ++path) {
        maxima.push_back(simulator.run(stream_for_path(event_stream, path)).twap);
    }
    return {empirical_quantile(maxima, 99, 100), empirical_quantile(maxima, 999, 1000)};
}

double quantile_loss(double observed, double predicted, double quantile) {
    const double residual = observed - predicted;
    return residual >= 0 ? quantile * residual : (quantile - 1) * residual;
}

// Два точных биномиальных хвоста для двусторонней проверки уровня 5%.
bool binomial_compatible(std::size_t trials, std::size_t successes, double probability) {
    const double log_p = std::log(probability);
    const double log_complement = std::log1p(-probability);
    double log_mass = static_cast<double>(trials) * log_complement;
    double cdf_before = -std::numeric_limits<double>::infinity();
    double cdf_at = log_mass;
    for (std::size_t count = 1; count <= successes; ++count) {
        cdf_before = cdf_at;
        log_mass += std::log(static_cast<double>(trials - count + 1))
                  - std::log(static_cast<double>(count)) + log_p - log_complement;
        const double scale = std::max(cdf_before, log_mass);
        cdf_at = scale + std::log1p(std::exp(std::min(cdf_before, log_mass) - scale));
    }
    constexpr double kTailLimit = 0.025;
    return std::exp(cdf_at) >= kTailLimit && -std::expm1(cdf_before) >= kTailLimit;
}

}  // namespace

TwapCalibrationAssessment assess_twap_calibration_windows(
    std::span<const RateTrade> trades, std::int64_t observed_through,
    std::span<const std::int64_t> training_origins,
    std::span<const std::int64_t> validation_origins, std::int64_t twap_seconds,
    const TwapRiskConfig& config) {
    validate_trades(trades);
    if (twap_seconds <= 0 || config.paths == 0 || trades.empty()
        || observed_through < kValidationHorizon || trades.back().timestamp > observed_through) {
        throw std::invalid_argument("Недопустимые данные для сравнения окон");
    }
    const auto min_origin = std::max(twap_seconds, kCalibrationDays.back() * kSecondsPerDay);
    const auto valid_origins = [trades, min_origin, observed_through](
                                   std::span<const std::int64_t> origins) {
        return !origins.empty() && std::is_sorted(origins.begin(), origins.end())
            && std::adjacent_find(origins.begin(), origins.end()) == origins.end()
            && origins.front() >= min_origin && origins.front() - min_origin >= trades.front().timestamp
            && origins.back() <= observed_through - kValidationHorizon;
    };
    if (!valid_origins(training_origins) || !valid_origins(validation_origins)
        || training_origins.back() + kValidationHorizon > validation_origins.front()) {
        throw std::invalid_argument("Для выбора окна нужны полные непересекающиеся участки истории");
    }

    TwapCalibrationAssessment result{};
    for (std::size_t index = 0; index < kCalibrationDays.size(); ++index) {
        result.training_scores[index].days = kCalibrationDays[index];
    }
    for (const auto origin : training_origins) {
        const auto observed = observed_twap_max(trades, origin, twap_seconds);
        for (auto& score : result.training_scores) {
            const auto [q99, q999] = predict_twap_quantiles(trades, origin, twap_seconds, score.days, config);
            score.mean_loss += (quantile_loss(observed, q99, 0.99)
                              + quantile_loss(observed, q999, 0.999)) / 2;
        }
    }
    for (auto& score : result.training_scores) {
        score.mean_loss /= static_cast<double>(training_origins.size());
    }
    const auto selected = std::min_element(result.training_scores.begin(), result.training_scores.end(),
                                           [](const TwapWindowScore& lhs, const TwapWindowScore& rhs) {
                                               return lhs.mean_loss < rhs.mean_loss;
                                           });
    result.selected_days = selected->days;
    result.validation_count = validation_origins.size();
    result.validation_forecasts.reserve(validation_origins.size());
    for (const auto origin : validation_origins) {
        const auto observed = observed_twap_max(trades, origin, twap_seconds);
        const auto [q99, q999] = predict_twap_quantiles(trades, origin, twap_seconds,
                                                       result.selected_days, config);
        result.validation_forecasts.push_back({origin, observed, q99, q999});
        result.q99_exceedances += observed > q99;
        result.q999_exceedances += observed > q999;
    }
    const auto overlap = std::adjacent_find(
        validation_origins.begin(), validation_origins.end(), [](std::int64_t earlier, std::int64_t later) {
            return later - earlier < kValidationHorizon;
        });
    if (overlap == validation_origins.end()) {
        result.q99_binomial_compatible = binomial_compatible(result.validation_count,
                                                              result.q99_exceedances, 0.01);
        result.q999_binomial_compatible = binomial_compatible(result.validation_count,
                                                               result.q999_exceedances, 0.001);
    }
    return result;
}

bool twap_forecast_due(std::int64_t as_of, std::optional<std::int64_t> last_forecast,
                       bool is_trade) {
    if (as_of < 0 || (last_forecast && (*last_forecast < 0 || *last_forecast > as_of))) {
        throw std::invalid_argument("Недопустимое время последнего прогноза");
    }
    return is_trade || !last_forecast || as_of - *last_forecast >= kSecondsPerHour;
}

}  // namespace defi_risk
