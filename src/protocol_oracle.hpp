/// @file
/// @brief TWAP Pendle PT_TO_ASSET (FR-RISK-01/02/04).
#pragma once
#include "protocol_uint.hpp"

#include <optional>

namespace defi_risk {

/// Наблюдения и индексы, прочитанные на одном каноническом блоке.
struct PendleTwap {
    UInt256 cumulative_before;        ///< Накопленный ln implied rate в начале окна.
    UInt256 cumulative_now;           ///< Накопленный ln implied rate в конце окна.
    std::uint32_t duration;           ///< Размер окна observe в секундах.
    std::uint64_t timestamp;          ///< Unix time блока.
    std::uint64_t expiry;             ///< Unix time погашения PT.
    UInt256 sy_index;                 ///< Текущее значение SY.exchangeRate().
    UInt256 py_index_stored;          ///< YT.pyIndexStored().
    bool py_cached_in_block;          ///< Включён кеш и YT обновлялся на том же блоке.
};

/// Цена одного PT в учётном активе по PendlePYOracleLib, в WAD.
UInt256 pendle_pt_to_asset(const PendleTwap& twap);

/// Сверяет резервную и действующую цены MetaOracle с TWAP Pendle и масштабами фидов (FR-RISK-02).
bool matches_meta_twap_price(const UInt256& twap, const UInt256& primary_scale,
                             const UInt256& backup_numerator, const UInt256& backup_denominator,
                             const UInt256& backup_price, bool primary_active, const UInt256& active_price);

/// Цена линейного PT на время блока с точным масштабом действующего фида (FR-RISK-02/04).
std::optional<UInt256> linear_discount_price(std::uint64_t timestamp, std::uint64_t expiry,
                                             const UInt256& discount_wad, const UInt256& numerator,
                                             const UInt256& denominator);

}  // namespace defi_risk
