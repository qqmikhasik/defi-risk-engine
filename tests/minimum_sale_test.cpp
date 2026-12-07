/// @file
/// @brief FR-DEC-01, FR-RISK-18. Минимальный исполнимый объём с целочисленными котировками.
#include "minimum_sale.hpp"
#include <gtest/gtest.h>
#include <functional>
#include <random>

namespace defi_risk {
namespace {
class SaleMarket final : public EventSource {
public:
    std::function<std::optional<UInt256>(const UInt256&)> proceeds;
    std::size_t batches{};
    std::optional<Event> next() override {
        return {};
    }
    QuoteResponse quote(const QuoteRequest&) override {
        return {};
    }
    std::optional<HistoricalQuote> previous_quote(const QuoteRequest&) override {
        return {};
    }
    std::vector<std::optional<UInt256>> sale_proceeds_batch(const BlockRef&,
                                                            const std::vector<UInt256>& amounts) override {
        ++batches;
        std::vector<std::optional<UInt256>> results;
        for (const auto& amount : amounts)
            results.emplace_back(proceeds(amount));
        return results;
    }
};
}

TEST(MinimumSale, MatchesExhaustiveSearchWithPlateausAndMultipleCrossings) {
    std::mt19937 random(17);
    for (int trial = 0; trial < 120; ++trial) {
        std::vector<unsigned> price(90), debt(90, 3);
        for (std::size_t i = 1; i < price.size(); ++i) {
            price[i] = price[i - 1] + random() % 6;
            debt[i] = debt[i - 1] + random() % 6;
        }
        SaleMarket market;
        market.proceeds = [&](const UInt256& x) { return UInt256(price.at(std::stoul(x.str()))); };
        const auto repay = [&](const UInt256& x) { return UInt256(debt.at(std::stoul(x.str()))); };
        std::optional<UInt256> expected;
        for (std::size_t i = 0; i < price.size(); ++i) {
            if (price[i] >= debt[i]) {
                expected = UInt256(i);
                break;
            }
        }
        EXPECT_EQ(minimum_sale(market, {}, price.size() - 1, 0, 0, repay), expected);
    }
}

TEST(MinimumSale, DistinguishesUnfundedRepaymentFromUnavailableQuote) {
    SaleMarket market;
    const auto repay = [](const UInt256& sold) { return sold + 2; };
    bool infeasible = false;
    market.proceeds = [](const UInt256& sold) { return sold; };
    EXPECT_FALSE(minimum_sale(market, {}, 1000, 0, 1, repay, &infeasible));
    EXPECT_TRUE(infeasible);
    market.proceeds = [](const UInt256&) { return std::optional<UInt256>{}; };
    EXPECT_FALSE(minimum_sale(market, {}, 1000, 0, 1, repay, &infeasible));
    EXPECT_FALSE(infeasible);
}
TEST(MinimumSale, ScalesToTokenDecimalsAndFindsInteriorSolution) {
    SaleMarket market;
    const UInt256 unit("1000000000000000000");
    market.proceeds = [unit](const UInt256& x) { return std::min(x * 2, unit * 3); };
    const auto repay = [unit](const UInt256& x) { return unit + x; };
    EXPECT_EQ(minimum_sale(market, {}, unit * 6, 0, 1, repay), unit + 1);
    EXPECT_LT(market.batches, 80u);
}
}
