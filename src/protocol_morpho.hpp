/// @file
/// @brief Позиция и рыночные доли Morpho Blue (FR-POS-01/06, FR-RISK-01).
#pragma once
#include "protocol_uint.hpp"

namespace defi_risk {

/// Возвращённые Morpho.market и IRM.borrowRateView значения для одного блока.
struct MorphoMarket {
    UInt256 total_borrow_assets;  ///< Долг рынка на last_update в минимальных единицах займа.
    UInt256 total_borrow_shares;  ///< Число выпущенных долговых долей.
    UInt256 borrow_rate_wad;      ///< Ставка IRM за секунду с масштабом 10^18.
    std::uint64_t last_update;    ///< Последнее начисление процентов (Unix time).
    std::uint64_t timestamp;      ///< Время блока, на котором вызван IRM.
};

/// Цена долговой доли, рассчитанная по состоянию всего рынка на конкретном блоке.
struct MorphoBorrowIndex {
    UInt256 total_assets;  ///< Долг всех заёмщиков после начисления процентов.
    UInt256 total_shares;  ///< Долговые доли всех заёмщиков на этом блоке.
};

/// Возвращает рыночный индекс после начисления процентов (FR-MODE-02/К2).
MorphoBorrowIndex morpho_borrow_index(const MorphoMarket& market);

/// Оценка долга по рыночным долям с округлением вверх (FR-POS-01, FR-MODE-02).
UInt256 morpho_debt_assets(const MorphoBorrowIndex& index, const UInt256& shares);

/// Точные величины для отчёта и сравнения с порогом ликвидации.
struct MorphoBalances {
    UInt256 debt;               ///< Долг позиции после начисления, округлён вверх.
    UInt256 collateral_value;   ///< Стоимость PT в минимальных единицах займа.
    UInt256 max_borrow;         ///< Предел долга по оракулу и LLTV, округлён вниз.
    bool liquidatable;          ///< Долг строго больше предела.
};

/// Долг всего рынка после начисления процентов по формуле Morpho.wTaylorCompounded.
UInt256 accrued_borrow_assets(const MorphoMarket& market);

/// Пересчитывает долг, стоимость залога и порог по price() на том же блоке.
MorphoBalances morpho_balances(const MorphoMarket& market, UInt256 borrow_shares,
                               UInt256 collateral, UInt256 oracle_price, UInt256 lltv_wad);

/// Доли, выпускаемые Morpho при заимствовании заданного числа минимальных единиц.
UInt256 morpho_borrow_shares_up(UInt256 assets, UInt256 total_assets, UInt256 total_shares);

/// Доли, погашенные при выплате заданного числа минимальных единиц.
UInt256 morpho_repay_shares_down(UInt256 assets, UInt256 total_assets, UInt256 total_shares);

/// Объём залога за погашение заданной суммы активов с учётом дисконта ликвидации.
UInt256 morpho_seized_for_assets(UInt256 repaid, UInt256 collateral, UInt256 price, UInt256 lltv_wad);

/// PT, изымаемые при полном погашении долговых долей ликвидатором (FR-POS-06).
/// Результат ограничен фактическим залогом и выражен в минимальных единицах PT.
UInt256 morpho_seized_collateral(const MorphoMarket& market, UInt256 borrow_shares,
                                 UInt256 collateral, UInt256 oracle_price, UInt256 lltv_wad);

/// Залог, изымаемый у виртуальной позиции по индексу реального рынка (FR-POS-06).
UInt256 morpho_seized_collateral(const MorphoBorrowIndex& index, UInt256 borrow_shares,
                                 UInt256 collateral, UInt256 oracle_price, UInt256 lltv_wad);

}  // namespace defi_risk
