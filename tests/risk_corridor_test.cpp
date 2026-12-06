/// @file
/// @brief FR-RISK-06/К1, 08/К1 и 15/К1–К2. Синтетические значения.
#include "risk_corridor.hpp"
#include <gtest/gtest.h>
#include <limits>
#include <stdexcept>

namespace defi_risk {
TEST(RiskCorridor, LowerBoundaryMatchesOneHundredCases) {
    for (int i = 1; i <= 100; ++i) {
        // X=10000, горизонт 1/4, спред 0,04: на каждую единицу затрат граница ниже на 0,0004.
        EXPECT_NEAR(lower_ltv(.8, 10000, i, .08, .04, .25), .8 - .0004 * i, 1e-9);
    }
    EXPECT_EQ(lower_ltv(.8, 10000, 5, .04, .04, .25), 0);
    EXPECT_EQ(lower_ltv(.8, 10000, 5, .03, .04, .25), 0);
    EXPECT_EQ(lower_ltv(.8, 1, 100, .08, .04, .25), 0);
}

TEST(RiskCorridor, LinearOracleAndDebtStress) {
    EXPECT_DOUBLE_EQ(linear_pt_price(.10, 30.0 / 365), 1 - .10 * 30 / 365);
    EXPECT_EQ(linear_pt_price(.10, -1), 1);
    EXPECT_DOUBLE_EQ(linear_upper_ltv(.915, .05, 1), .86925);
    EXPECT_NEAR(borrow_growth(.000001, 1000), 1.0010005001666667, 1e-15);
    EXPECT_NEAR(linear_upper_ltv(.915, .05, borrow_growth(.000001, 1000)),
                .86925 / 1.0010005001666667, 1e-15);
    EXPECT_NEAR(discount_shock_ltv(.9, .05, .1, .5), .9 * .95 / .975, 1e-15);
}

TEST(RiskCorridor, RejectsInvalidInputs) {
    EXPECT_THROW(lower_ltv(.8, 0, 1, .08, .04, .25), std::invalid_argument);
    EXPECT_THROW(linear_upper_ltv(.915, -.01, 1), std::invalid_argument);
    EXPECT_THROW(linear_pt_price(2, 1), std::invalid_argument);
    EXPECT_THROW(borrow_growth(std::numeric_limits<double>::infinity(), 0), std::invalid_argument);
}
}
