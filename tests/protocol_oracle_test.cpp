/// @file Проверка цены по наблюдениям Pendle (FR-RISK-02/К2, FR-RISK-04/К1).
#include "protocol_oracle.hpp"
#include <gtest/gtest.h>

namespace defi_risk {
namespace {

TEST(ProtocolOracle, ReconstructsHistoricalPriceBeforeMaturity) {
    const PendleTwap t{UInt256("587913570629875265942424"), UInt256("587981188087551786922824"),
                       900, 1750117583, 1753920000, UInt256("1177956249102740857"),
                       UInt256("1177953159187526202"), false};
    EXPECT_EQ(pendle_pt_to_asset(t), UInt256("990982132260730499"));
}

TEST(ProtocolOracle, AtExpiryReturnsOneUnitForSolventSY) {
    const PendleTwap t{100, 200, 900, 1000, 1000, 110, 100, false};
    EXPECT_EQ(pendle_pt_to_asset(t), UInt256("1000000000000000000"));
}

TEST(ProtocolOracle, HonorsIndexLoss) {
    const PendleTwap t{0, 0, 900, 1000, 900, 80, 100, true};
    EXPECT_EQ(pendle_pt_to_asset(t), UInt256("800000000000000000"));
}

}  // namespace
}  // namespace defi_risk
