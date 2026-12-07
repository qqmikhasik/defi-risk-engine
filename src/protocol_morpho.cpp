/// @file
/// @brief Правила Morpho Blue: MathLib, SharesMathLib, _isHealthy и liquidate (FR-POS-01/06).
#include "protocol_morpho.hpp"

#include <algorithm>
#include <stdexcept>

namespace defi_risk {
namespace {

const UInt256 kWad(1000000000000000000ULL);
const UInt256 kOracleScale("1000000000000000000000000000000000000");
const UInt256 kMax128("340282366920938463463374607431768211455");
const UInt256 kVirtualShares(1000000);

void check128(const UInt256& value) {
    if (value > kMax128) throw std::invalid_argument("поле Morpho превысило uint128");
}

UInt256 div_up(const UInt256& product, const UInt256& divisor) {
    // В Morpho MathLib сначала складывают числитель с (divisor - 1).
    return (product + (divisor - 1)) / divisor;
}

void check_position(const MorphoMarket& market, UInt256 shares, UInt256 collateral, UInt256 lltv) {
    check128(collateral);
    check128(market.total_borrow_shares);
    if (shares > market.total_borrow_shares) throw std::invalid_argument("доли позиции превышают доли рынка");
    if (lltv >= kWad) throw std::invalid_argument("LLTV Morpho должен быть меньше 1");
}

}  // namespace

UInt256 accrued_borrow_assets(const MorphoMarket& market) {
    if (market.timestamp < market.last_update) throw std::invalid_argument("блок раньше последнего начисления");
    check128(market.total_borrow_assets);
    if (market.total_borrow_assets == 0) return 0;
    const auto first = market.borrow_rate_wad * (market.timestamp - market.last_update);
    const auto second = first * first / (2 * std::uint64_t{1000000000000000000});
    const auto third = second * first / (3 * std::uint64_t{1000000000000000000});
    const auto interest = market.total_borrow_assets * (first + second + third) / kWad;
    const auto accrued = market.total_borrow_assets + interest;
    check128(accrued);
    return accrued;
}

MorphoBorrowIndex morpho_borrow_index(const MorphoMarket& market) {
    return {accrued_borrow_assets(market), market.total_borrow_shares};
}

UInt256 morpho_debt_assets(const MorphoBorrowIndex& index, const UInt256& shares) {
    return div_up(shares * (index.total_assets + 1), index.total_shares + kVirtualShares);
}

MorphoBalances morpho_balances(const MorphoMarket& market, UInt256 borrow_shares,
                               UInt256 collateral, UInt256 oracle_price, UInt256 lltv_wad) {
    check_position(market, borrow_shares, collateral, lltv_wad);
    const auto debt = morpho_debt_assets(morpho_borrow_index(market), borrow_shares);
    const auto value = collateral * oracle_price / kOracleScale;
    const auto limit = value * lltv_wad / kWad;
    return {debt, value, limit, debt > limit};
}

UInt256 morpho_borrow_shares_up(UInt256 assets, UInt256 total_assets, UInt256 total_shares) {
    return div_up(assets * (total_shares + kVirtualShares), total_assets + 1);
}

UInt256 morpho_repay_shares_down(UInt256 assets, UInt256 total_assets, UInt256 total_shares) {
    return assets * (total_shares + kVirtualShares) / (total_assets + 1);
}

UInt256 morpho_seized_collateral(const MorphoMarket& market, UInt256 borrow_shares,
                                 UInt256 collateral, UInt256 oracle_price, UInt256 lltv_wad) {
    check_position(market, borrow_shares, collateral, lltv_wad);
    return morpho_seized_collateral(morpho_borrow_index(market), borrow_shares, collateral,
                                     oracle_price, lltv_wad);
}

UInt256 morpho_seized_collateral(const MorphoBorrowIndex& index, UInt256 borrow_shares,
                                 UInt256 collateral, UInt256 oracle_price, UInt256 lltv_wad) {
    const auto repaid = borrow_shares * (index.total_assets + 1) / (index.total_shares + kVirtualShares);
    return morpho_seized_for_assets(repaid,collateral,oracle_price,lltv_wad);
}

UInt256 morpho_seized_for_assets(UInt256 repaid,UInt256 collateral,UInt256 oracle_price,UInt256 lltv_wad) {
    if (lltv_wad >= kWad) throw std::invalid_argument("LLTV Morpho должен быть меньше 1");
    if (repaid == 0) return 0;
    if (oracle_price == 0) return collateral;  // Ликвидация с указанием изымаемого залога.
    const auto denominator = kWad - UInt256(300000000000000000ULL) * (kWad - lltv_wad) / kWad;
    const auto incentive = std::min(UInt256(1150000000000000000ULL), kWad * kWad / denominator);
    return std::min(collateral, (repaid * incentive / kWad) * kOracleScale / oracle_price);
}

}  // namespace defi_risk
