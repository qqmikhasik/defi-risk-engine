/// @file
/// @brief Ввод состояния Aave и событий ликвидации (FR-POS-06/12).
#pragma once

#include "event_engine.hpp"
#include "market_history.hpp"
#include "run_settings.hpp"
#include <functional>

namespace defi_risk {

/// Разбирает идентификатор Ethereum Core `aave-v3:<PT ERC20>`.
bool is_aave_market(const std::string& market);

/// Котировка для точного объёма. Отдельная метка разрешает линейный обмен в контрольном наборе.
struct AaveQuote {
    ExchangeLeg leg;       ///< Направление обмена.
    UInt256 amount_in;     ///< Входной объём в минимальных единицах.
    UInt256 amount_out;    ///< Выходной объём в минимальных единицах.
    bool synthetic_rate{}; ///< Для контрольного набора разрешено масштабирование котировки.
    std::optional<UInt256> oracle_amount_out{}; ///< Оценка оракула для точного входного объёма.
    bool pool_missing{};                        ///< Подтверждённое отсутствие ликвидного пула.
};

/// Исполняемые условия на блоке. Стоимость оракула и котировки пула имеют разные источники.
struct AaveTrading {
    bool has_pt_yield{true};  ///< На этом блоке можно рассчитать доходность PT по данным рынка.
    MarketObservation market; ///< Цены и условия имитации.
    UInt256 borrow_index;     ///< Индекс переменного долга.
    std::optional<unsigned> opening_ltv_bps; ///< Допустимый LTV открытия с учётом eMode и флагов резервов.
    UInt256 supply_index;                    ///< Индекс залогового aToken.
    std::vector<AaveQuote> quotes;           ///< Котировки, закреплённые за блоком.
};

/// Положение лога Aave или Pendle в Ethereum-блоке.
struct AaveLog {
    std::uint64_t index{}; ///< Индекс в Ethereum-блоке.
    std::string address;   ///< Контракт резерва, рынка или оракула.
    std::string topic;     ///< Сигнатура события (topic0).
};

/// Нормализованный снимок позиции в минимальных единицах, полученный для одного хеша.
struct AavePoint {
    BlockRef block;                     ///< Канонический блок наблюдения.
    std::string implementation;         ///< Адрес реализации прокси Pool.
    std::uint64_t revision{};           ///< Ревизия реализации Pool.
    UInt256 collateral;                 ///< Баланс залогового PT в минимальных единицах.
    UInt256 debt;                       ///< Переменный долг в минимальных единицах USDC.
    UInt256 hf_wad;                     ///< Health factor Aave в масштабе 10^18.
    UInt256 lt_bps;                     ///< Порог ликвидации счёта в базисных пунктах.
    UInt256 collateral_base;            ///< Стоимость залога в единицах базовой валюты оракула.
    UInt256 debt_base;                  ///< Стоимость долга в той же валюте.
    UInt256 pt_price;                   ///< Цена одного PT в базовой валюте Aave.
    UInt256 usdc_price;                 ///< Цена одного USDC в базовой валюте Aave.
    UInt256 pt_unit;                    ///< Число минимальных единиц в одном PT.
    UInt256 debt_unit;                  ///< Число минимальных единиц в одном токене долга.
    UInt256 bonus_bps;                  ///< Множитель получения залога при ликвидации, в базисных пунктах.
    std::int64_t maturity{};            ///< Время погашения PT.
    std::optional<AaveTrading> trading; ///< Котировки, индексы и расходы моделируемой операции.
    bool known{};                       ///< Подтверждена модель размера ликвидации данной реализации.
    std::string action;                 ///< Вид события позиции в этом блоке.
    UInt256 repaid;                     ///< Долг, погашенный ликвидатором.
    UInt256 seized;                     ///< Залог, полученный ликвидатором.
    std::optional<UInt256> rate_wad;    ///< Ставка линейного дисконта PT в масштабе 10^18.
    std::optional<UInt256> upper_wad;   ///< Верхняя граница LTV после изменения параметров в масштабе 10^18.
    bool stale_oracle_feed{};           ///< Возраст раунда превышает период обновления фида Chainlink.
    std::uint64_t discount_updates{};   ///< Число изменений дисконта PT в блоке.
    EventKind kind{EventKind::end_block}; ///< Уведомление транспорта или завершённый блок.
    std::vector<AaveLog> logs{};          ///< Полученные логи рынка до обработки снимка конца блока.
};

/// Обрабатывает поток уже открытой позиции; этот же путь используют live и тест режима ожидания.
int run_aave_points(const RunSettings& settings, const std::string& version, const std::string& digest,
                    const std::function<std::optional<AavePoint>()>& next,
                    const std::string& provenance = "fixed_aave_snapshot",
                    const std::function<QuoteResponse(const QuoteRequest&)>& rpc_quote = {},
                    bool finalized_history = false);

/// Запуск через --config с сетевым или закреплённым SQLite-источником.
int run_aave(const RunSettings& settings);

class EthereumRpc;
/// Исторический прогон строго последовательных блоков через сетевой или архивный RPC.
int run_aave_history(const RunSettings& settings, EthereumRpc& rpc, std::uint64_t first, std::uint64_t last,
                     const std::string& version, const std::string& digest);

} // namespace defi_risk
