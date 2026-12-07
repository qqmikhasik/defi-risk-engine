/// @file
/// @brief Ввод состояния Aave и событий ликвидации (FR-POS-06/12).
#pragma once

#include "event_engine.hpp"
#include "run_settings.hpp"
#include <functional>

namespace defi_risk {

/// Разбирает идентификатор Ethereum Core `aave-v3:<PT ERC20>`.
bool is_aave_market(const std::string& market);

/// Нормализованный снимок позиции в минимальных единицах, полученный для одного хеша.
struct AavePoint {
    BlockRef block;  ///< Канонический блок наблюдения.
    std::string implementation;  ///< Адрес реализации прокси Pool.
    std::uint64_t revision{};  ///< Ревизия реализации Pool.
    UInt256 collateral;  ///< Баланс залогового PT в минимальных единицах.
    UInt256 debt;  ///< Переменный долг в минимальных единицах USDC.
    UInt256 hf_wad;  ///< Health factor Aave в масштабе 10^18.
    UInt256 lt_bps;  ///< Порог ликвидации счёта в базисных пунктах.
    UInt256 collateral_base;  ///< Стоимость залога в единицах базовой валюты оракула.
    UInt256 debt_base;  ///< Стоимость долга в той же валюте.
    bool known{};  ///< Программа поддерживает правила этой ревизии.
    std::string action;  ///< Вид события позиции в этом блоке.
    UInt256 repaid;  ///< Долг, погашенный ликвидатором.
    UInt256 seized;  ///< Залог, полученный ликвидатором.
    std::optional<UInt256> rate_wad;  ///< Ставка линейного дисконта PT в масштабе 10^18.
    std::optional<UInt256> upper_wad;  ///< Верхняя граница LTV после изменения параметров в масштабе 10^18.
    std::uint64_t discount_updates{};  ///< Число изменений дисконта PT в блоке.
    EventKind kind{EventKind::end_block};  ///< Уведомление транспорта или завершённый блок.
};

/// Обрабатывает поток уже открытой позиции; этот же путь используют live и тест режима ожидания.
int run_aave_points(const RunSettings& settings, const std::string& version, const std::string& digest,
                    const std::function<std::optional<AavePoint>()>& next);

/// Запуск через --config с сетевым или закреплённым SQLite-источником.
int run_aave(const RunSettings& settings);

}  // namespace defi_risk
