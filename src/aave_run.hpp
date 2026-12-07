/// @file Ввод состояния Aave и событий ликвидации (FR-POS-06/12).
#pragma once

#include "event_engine.hpp"
#include "run_settings.hpp"
#include <functional>

namespace defi_risk {

/// Разбирает идентификатор Ethereum Core aave-v3:<PT ERC20>.
bool is_aave_market(const std::string& market);

/// Нормализованный снимок позиции в минимальных единицах, полученный для одного хеша.
struct AavePoint {
    BlockRef block;
    std::string implementation;
    std::uint64_t revision{};
    UInt256 collateral, debt, hf_wad, lt_bps, collateral_base, debt_base;
    bool known{};
    std::string action;
    UInt256 repaid, seized;
    std::optional<UInt256> rate_wad, upper_wad;
    std::uint64_t discount_updates{};
    EventKind kind{EventKind::end_block};  ///< Уведомление транспорта или завершённый блок.
};

/// Обрабатывает поток уже открытой позиции; этот же путь используют live и тест режима ожидания.
int run_aave_points(const RunSettings& settings, const std::string& version, const std::string& digest,
                    const std::function<std::optional<AavePoint>()>& next);

/// Запуск через --config с сетевым или закреплённым SQLite-источником.
int run_aave(const RunSettings& settings);

}  // namespace defi_risk
