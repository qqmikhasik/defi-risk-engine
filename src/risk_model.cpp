/// @file
/// @brief Калибровка скачков, моделирование TWAP и граница LTV (FR-RISK-07).

#include "risk_model.hpp"

#include <algorithm>
#include <cmath>
#include <limits>
#include <stdexcept>

namespace defi_risk {
namespace {

constexpr double kSecondsPerYear = 365.0 * 24 * 60 * 60;
constexpr std::int64_t kSecondsPerHour = 3600;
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

class TwapSimulator {
public:
    TwapSimulator(const TwapRiskInput& input, const TwapJumpModel& model, double horizon)
        : model_(model), horizon_(horizon), window_(static_cast<double>(input.twap_seconds)),
          remaining_(static_cast<double>(input.maturity - input.as_of)) {
        const auto first = after_time(input.trades, input.as_of - input.twap_seconds);
        if (first == input.trades.begin()) {
            throw std::invalid_argument("Нет ставки на начало окна TWAP");
        }
        start_left_rate_ = (first - 1)->log_implied_rate;
        double rate = start_left_rate_;
        double time = -window_;
        double area = 0;
        for (auto trade = first; trade != input.trades.end(); ++trade) {
            const double timestamp = static_cast<double>(trade->timestamp - input.as_of);
            area += rate * (timestamp - time);
            time = timestamp;
            rate = trade->log_implied_rate;
            changes_.push_back({timestamp, rate});
        }
        start_right_rate_ = rate;
        start_average_ = (area - rate * time) / window_;
        history_size_ = changes_.size();
    }

    double start_log_discount_seconds() const {
        return log_discount_seconds(start_average_, remaining_);
    }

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

double TwapRiskResult::liquidation_probability(double initial_ltv) const {
    if (!std::isfinite(initial_ltv) || initial_ltv < 0) {
        throw std::invalid_argument("Начальный LTV должен быть конечным и неотрицательным");
    }
    if (initial_ltv == 0) {
        return 0;
    }
    const auto hits = std::upper_bound(path_thresholds_.begin(), path_thresholds_.end(), initial_ltv)
                    - path_thresholds_.begin();
    return static_cast<double>(hits) / static_cast<double>(path_thresholds_.size());
}

TwapRiskResult estimate_twap_risk(const TwapRiskInput& input, const TwapJumpModel& model,
                                const TwapRiskConfig& config, std::uint64_t event_id) {
    if (input.twap_seconds <= 0 || input.as_of < input.twap_seconds || input.maturity < 0
        || !(input.lltv > 0 && input.lltv < 1) || config.paths == 0
        || config.horizon_seconds <= 0 || !(config.epsilon >= 0 && config.epsilon < 1)) {
        throw std::invalid_argument("Недопустимый снимок рынка или настройки прогноза");
    }
    validate_trades(input.trades);
    if (input.trades.empty() || input.trades.back().timestamp > input.as_of) {
        throw std::invalid_argument("История TWAP пуста или содержит будущую сделку");
    }

    TwapSimulator simulator(input, model, static_cast<double>(config.horizon_seconds));
    TwapRiskResult result;
    result.path_thresholds_.reserve(config.paths);
    std::vector<double> max_twap;
    max_twap.reserve(config.paths);

    // Для пуска с LTV = L максимум LTV на пути равен L * price(0) / min(price).
    // Сохраняем первое значение начального LTV, при котором каждый путь достигает LLTV.
    const auto market_stream = mix(mix(kModelVersion) ^ mix(config.seed) ^ event_id);
    const double initial_discount = simulator.start_log_discount_seconds();
    for (std::size_t path = 0; path < config.paths; ++path) {
        const auto maxima = simulator.run(mix(market_stream + path * kStreamIncrement));
        const double threshold = input.lltv * std::exp(
            (initial_discount - maxima.log_discount_seconds) / kSecondsPerYear);
        result.path_thresholds_.push_back(threshold);
        max_twap.push_back(maxima.twap);
    }

    std::sort(result.path_thresholds_.begin(), result.path_thresholds_.end());
    const double paths = static_cast<double>(config.paths);
    auto allowed_hits = std::min(config.paths - 1, static_cast<std::size_t>(config.epsilon * paths));
    if (allowed_hits + 1 < config.paths && static_cast<double>(allowed_hits + 1) / paths <= config.epsilon) {
        ++allowed_hits;
    }
    if (static_cast<double>(allowed_hits) / paths > config.epsilon) {
        --allowed_hits;
    }
    // Равенство порогу уже считается достижением; берём предыдущий представимый LTV.
    result.upper_ltv = std::nextafter(result.path_thresholds_[allowed_hits], 0.0);
    result.max_twap_q99 = empirical_quantile(max_twap, 99, 100);
    result.max_twap_q999 = empirical_quantile(max_twap, 999, 1000);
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
