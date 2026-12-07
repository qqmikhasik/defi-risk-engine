/// @file Доли, проценты и граница ликвидации (FR-POS-01/06).
#include "protocol_morpho.hpp"

#include <gtest/gtest.h>
#include <stdexcept>

namespace defi_risk {
namespace {

const UInt256 kPrice("1000000000000000000000000");
const UInt256 kLltv("915000000000000000");

TEST(ProtocolMorpho, AccruesThreeTaylorTermsThenRoundsDebtUp) {
    const MorphoMarket market{1000000000000, 1000000000000000, 1000000000000, 1000, 2000};
    EXPECT_EQ(accrued_borrow_assets(market), 1001000500166);
    const auto balance = morpho_balances(market, 1000000001, UInt256("2000000000000000000"),
                                         kPrice, kLltv);
    EXPECT_EQ(balance.debt, 1001001);
    EXPECT_EQ(balance.collateral_value, 2000000);
    EXPECT_EQ(balance.max_borrow, 1830000);
    EXPECT_FALSE(balance.liquidatable);
}

TEST(ProtocolMorpho, EqualityIsHealthyAndOneUnitChangesResult) {
    const MorphoMarket market{1000000, 1000000000000, 0, 17, 17};
    const UInt256 collateral("1000000000000000000");
    EXPECT_FALSE(morpho_balances(market, 915000000000, collateral, kPrice, kLltv).liquidatable);
    EXPECT_TRUE(morpho_balances(market, 915000000001, collateral, kPrice, kLltv).liquidatable);
    EXPECT_FALSE(morpho_balances(market, 0, 0, 0, kLltv).liquidatable);
}

TEST(ProtocolMorpho, VirtualSharesAndLiquidationRounding) {
    EXPECT_EQ(morpho_borrow_shares_up(1, 2, 0), 333334);
    EXPECT_EQ(morpho_repay_shares_down(1, 2, 0), 333333);
    const MorphoMarket market{1000000, 1000000000000, 0, 1, 1};
    const UInt256 collateral("1000000000000000000");
    EXPECT_EQ(morpho_seized_collateral(market, 1000000000000, collateral, kPrice, kLltv), collateral);
    EXPECT_EQ(morpho_seized_collateral(market, 915001000000, collateral, kPrice, kLltv),
              UInt256("938944000000000000"));
}

TEST(ProtocolMorpho, RejectsInvalidState) {
    EXPECT_THROW(accrued_borrow_assets((MorphoMarket{1, 100, 1, 2, 1})), std::invalid_argument);
    EXPECT_THROW(morpho_balances((MorphoMarket{1, 100, 1, 1, 2}), 101, 1, 1, kLltv),
                 std::invalid_argument);
}

}  // namespace
}  // namespace defi_risk
