/// @file
/// @brief Журнал, консоль и отчёт (FR-OUT-01…04, FR-MODE-06, НФТ-02).

#pragma once

#include "event_engine.hpp"

#include <iosfwd>
#include <memory>
#include <optional>

namespace defi_risk {

struct RunSettings;

/// @brief Происхождение данных и версия программы для заголовка журнала.
struct JournalContext {
    std::string program_version{"0.1.0"};  ///< Версия программы.
    std::string network{"ethereum"};       ///< Сеть наблюдаемого рынка.
    std::string dataset_version;           ///< Версия фиксированного набора.
    std::string dataset_sha256;            ///< SHA-256 фиксированного набора.
    std::string provenance;                ///< Источник рыночных данных и условия имитации.
    std::optional<std::int64_t> calibration_days;  ///< Длина окна для модели TWAP этого рынка.
    BlockRef start_block;                  ///< Блок исходного снимка.
    std::optional<UInt256> initial_morpho_liquidity;  ///< Доступный USDC при оценке по образцу Morpho.
    bool morpho_opening_gas_sample{};  ///< Расход газа основан на транзакции Morpho блока 22516665.
    Costs opening_costs;                  ///< Расходы на открытие виртуальной позиции.
    Position initial_position;            ///< Исходные балансы после открытия.
    std::optional<UInt256> initial_oracle_value_of_collateral;  ///< Оценка исходного залога.
};

/// @brief Допущение о цене в состоявшейся сделке.
struct ReportFallback {
    BlockRef block;           ///< Блок операции.
    QuoteFallback exchange;   ///< Сведения о скидке для обмена.
    UInt256 usdc_amount;      ///< Результат всей продажи в минимальных единицах USDC.
};

/// @brief Итоговые показатели по записям принятой ветви.
struct RunReport {
    std::optional<double> annual_return;  ///< Доходность за 365 суток, доля.
    std::optional<double> max_drawdown;   ///< Максимальная просадка от предыдущего пика, доля.
    std::uint64_t infeasible_reductions{};   ///< События принятой ветви с доказанной недостижимостью целевого LTV.
    std::uint64_t rebalances{};           ///< Число исполненных изменений плеча.
    std::uint64_t liquidations{};         ///< Число ликвидаций за прогон.
    Costs costs;                          ///< Расходы по каждой статье в минимальных единицах USDC.
    std::optional<std::string> final_equity;  ///< Последняя оценка капитала в минимальных единицах USDC.
    std::optional<std::string> starting_equity;  ///< Вложенный капитал архивного прогона до открытия, микро-USDC.
    std::optional<double> period_return;  ///< Изменение стоимости позиции за весь интервал, доля.
    std::uint64_t covered_blocks{};  ///< Последовательные end_block архивного прогона.
    std::uint64_t decisions{};  ///< Сколько фактически принято решений, включая hold.
    std::vector<ReportFallback> fallbacks;   ///< Допущения о скидке в состоявшихся сделках.
};

/// @brief Записывает детерминированный JSON Lines со сжатием gzip.
class RunJournal {
public:
    /// @brief Создаёт файл и записывает версию, настройки и происхождение данных.
    RunJournal(const RunSettings& settings, const JournalContext& context, bool resumable = false);
    /// Показывает, воспроизводится ли уже подтверждённый префикс после аварии.
    bool restoring() const;
    /// @brief Освобождает файл. Для проверки результата записи вызывается finish().
    ~RunJournal();
    /// @brief Пишет запись и, если доступна, оценку залога по оракулу в USDC.
    void append(const EventResult& result,
                const std::optional<UInt256>& oracle_value_of_collateral = std::nullopt);
    /// @brief Закрывает gzip и рассчитывает итог по зафиксированным записям.
    RunReport finish();

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

/// @brief Пишет итоговый отчёт в формате JSON с переводом строки LF.
void write_report(std::ostream& output, const RunReport& report);

/// @brief Русскоязычное представление записей и отчёта.
class ConsoleOutput {
public:
    /// @brief Выбирает период и формат вывода согласно настройкам.
    ConsoleOutput(std::ostream& output, const RunSettings& settings);

    /// @brief Объясняет отображаемые в консоли величины.
    void legend() const;

    /// @brief Называет главный фактор риска для TWAP или линейного дисконта Morpho (FR-RISK-06/К2).
    void morpho_risk_factor(bool uses_twap) const;

    /// Выводит верхний LTV при четырёх размерах depeg для линейного оракула (FR-RISK-15).
    void depeg_table(double liquidation_threshold, double stress_rate, double switch_seconds) const;

    /// @brief Выводит предупреждения, действия и периодические строки состояния.
    void append(const EventResult& result);

    /// @brief Выводит итоговые балансы и, для backtest, статистику.
    void finish(const RunReport& report, const Position& position) const;

private:
    std::ostream& output_;
    UInt256 starting_capital_;
    bool backtest_;
    bool aave_;
    std::int64_t interval_seconds_;
    std::optional<std::int64_t> previous_status_;
    std::uint64_t processed_blocks_{};
};

}  // namespace defi_risk
