/// @file
/// @brief Целочисленная формула PendlePYOracleLib и LogExpMath (FR-RISK-02/04).
#include "protocol_oracle.hpp"

#include <algorithm>
#include <array>
#include <stdexcept>

namespace defi_risk {
namespace {

const UInt256 kWad(1000000000000000000ULL);
const UInt256 kScale20("100000000000000000000");

/// Экспонента для неотрицательного показателя в WAD. Порядок округлений LogExpMath.exp.
UInt256 pendle_exp(UInt256 x) {
    if (x > kWad * 130) throw std::invalid_argument("показатель экспоненты вне границ Pendle");
    UInt256 integer_factor(1);
    if (x >= kWad * 128) {
        integer_factor = UInt256("38877084059945950922200000000000000000000000000000000000");
        x = x - kWad * 128;
    } else if (x >= kWad * 64) {
        integer_factor = UInt256("6235149080811616882910000000");
        x = x - kWad * 64;
    }
    // Таблица exp(32), exp(16), ..., exp(1/4) в масштабе 10^20 из контракта.
    static const std::array<UInt256, 8> factors{
        UInt256("7896296018268069516100000000000000"), UInt256("888611052050787263676000000"),
        UInt256("298095798704172827474000"), UInt256("5459815003314423907810"),
        UInt256("738905609893065022723"), UInt256("271828182845904523536"),
        UInt256("164872127070012814685"), UInt256("128402541668774148407")};
    x = x * 100;
    UInt256 product = kScale20;
    UInt256 power = kScale20 * 32;
    for (const auto& factor : factors) {
        if (x >= power) {
            product = product * factor / kScale20;
            x = x - power;
        }
        power = power / 2;
    }
    UInt256 term = kScale20;
    UInt256 sum = kScale20;
    for (unsigned order = 1; order <= 12; ++order) {
        term = term * x / kScale20 / order;
        sum = sum + term;
    }
    return (product * sum / kScale20) * integer_factor / 100;
}

}  // namespace

UInt256 pendle_pt_to_asset(const PendleTwap& t) {
    if (t.duration == 0 || t.sy_index == 0) throw std::invalid_argument("некорректное окно или индекс SY");
    UInt256 price = kWad;
    if (t.timestamp < t.expiry) {
        const auto log_rate = (t.cumulative_now - t.cumulative_before) / t.duration;
        const auto exponent = log_rate * (t.expiry - t.timestamp) / 31536000;
        price = kWad * kWad / pendle_exp(exponent);
    }
    const auto py = t.py_cached_in_block ? t.py_index_stored : std::max(t.sy_index, t.py_index_stored);
    if (py == 0) throw std::invalid_argument("нулевой индекс PY");
    return t.sy_index < py ? price * t.sy_index / py : price;
}

bool matches_meta_twap_price(const UInt256& twap, const UInt256& primary_scale,
                             const UInt256& backup_numerator, const UInt256& backup_denominator,
                             const UInt256& backup_price, bool primary_active, const UInt256& active_price) {
    if (twap == 0 || primary_scale == 0 || backup_numerator == 0 || backup_denominator == 0 ||
        backup_price == 0 || active_price == 0) return false;
    const auto backup = twap * backup_numerator / backup_denominator;
    return backup == backup_price && (primary_active ? twap * primary_scale : backup) == active_price;
}

std::optional<UInt256> linear_discount_price(std::uint64_t timestamp, std::uint64_t expiry,
                                             const UInt256& discount_wad, const UInt256& numerator,
                                             const UInt256& denominator) {
    const auto remaining = expiry > timestamp ? expiry - timestamp : 0;
    const auto discount = discount_wad * remaining / (365ULL * 86400);
    if (discount >= kWad || denominator == 0 || numerator == 0) return std::nullopt;
    return (kWad - discount) * numerator / denominator;
}

}  // namespace defi_risk
