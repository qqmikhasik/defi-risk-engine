/// @file
/// @brief FR-DATA-03/06, FR-POS-01, FR-EXEC-03. Офлайн-источник одного рынка.
#pragma once
#include "event_engine.hpp"
#include "sqlite_input.hpp"
#include "risk_model.hpp"
#include "run_settings.hpp"
#include <map>

namespace defi_risk {
/// Наблюдение в конце блока. Цены Morpho в единицах 10^36.
struct MarketObservation {
    UInt256 oracle, base_price, discount_wad, lltv_wad;
    double debt_rate{}, stress_rate{}, switch_seconds{}, pt_yield{}, borrow_apr{};
    UInt256 rebalance_cost;
    Costs costs;
    UInt256 redemption_num, redemption_den;
    std::optional<UInt256> reserve_price{};  ///< Цена резервного источника при запущенном таймере.
    std::optional<std::int64_t> switch_at{};  ///< Время переключения на резерв из наблюдения.
};

/// Вероятность и граница TWAP для текущих входов и LTV.
struct MarketForecast {
    double upper_ltv;
    double liquidation_probability;
};

/// Исторический режим упорядочивает логи по индексу, запись paper хранит доставку.
class MarketHistory final : public EventSource {
public:
    MarketHistory(const Dataset& data, const RunSettings& settings);
    std::optional<Event> next() override;
    QuoteResponse quote(const QuoteRequest&) override;
    std::optional<HistoricalQuote> previous_quote(const QuoteRequest&) override;
    /// Наблюдение с конкретным хешем и его проверка по формуле.
    std::optional<MarketObservation> observation(const BlockRef&) const;
    /// Первый блок входного набора.
    BlockRef start() const;
    /// Вид оракула, распознанный при импорте.
    bool uses_twap() const;
    /// Сделки принятой ветви до блока включительно и известное значение на старте окна.
    std::vector<RateTrade> rates_at(const BlockRef&, std::int64_t since) const;
    /// Индекс Morpho после начисления процентов на наблюдавшемся блоке.
    std::optional<MorphoBorrowIndex> borrow_index(const BlockRef&) const;
    /// Рыночный прогноз для текущего LTV по истории, доступной к этому блоку.
    std::optional<MarketForecast> forecast(const Position&, const Event&, const MarketObservation&);
    /// Время погашения выбранного рынка.
    std::int64_t maturity() const;
private:
    const Dataset& data_;
    std::vector<DbRow> records_;
    std::size_t cursor_{};
    std::int64_t maturity_{};
    bool simulated_quotes_{}, twap_{}, delivery_order_{}, indexed_morpho_{};
    bool has_quote_costs_{};
    double epsilon_{};
    std::int64_t window_seconds_{};
    std::optional<TwapRiskResult> last_forecast_;
    std::optional<std::int64_t> forecast_at_;
    std::string forecast_block_, frontier_hash_;
};
/// Стоимость залога в минимальных единицах USDC по price() Morpho.
UInt256 collateral_value(UInt256 collateral, UInt256 oracle);

/// Открытие виртуальной позиции на блоке начала с учётом условий обмена и газа.
Position open_position(EventSource&, const BlockRef&, const MarketObservation&, const RunSettings&,
                       Costs* opening_costs = nullptr);

/// Общая оценка риска в трёх режимах по известным на событии входам.
std::optional<RiskAssessment> market_risk(EventSource&, const MarketObservation&, std::int64_t maturity,
    const RunSettings&, const Position&, const Event&, const std::optional<ExitQuote>&,
    std::optional<MarketForecast> forecast = {}, std::optional<double> linear_upper = {});

/// Расчёт границ и объёмов операции при линейном оракуле.
std::optional<RiskAssessment> linear_risk(MarketHistory&, const RunSettings&,
                                         const Position&, const Event&, const std::optional<ExitQuote>&);
}
