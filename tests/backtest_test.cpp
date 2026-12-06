/// @file
/// @brief FR-MODE-01/К1, FR-POS-05/К1, FR-EXEC-02. Десять событий одного рынка.
#include "market_history.hpp"
#include <gtest/gtest.h>

namespace defi_risk {
TEST(Backtest, ReducesOnlyOnSeventhBlockAndSettlesOnEighth) {
    const auto s=read_settings(DRE_EXAMPLE_DIR "/control.conf");
    Dataset db(s.dataset);
    MarketHistory source(db,s);
    auto first=source.start();
    auto position=open_position(source,first,source.observation(first).value(),s);
    EXPECT_EQ(position.debt.str(),"4000000000");
    EXPECT_EQ(position.collateral.str(),"5000000000");
    SimulatedExecution execution;
    EventEngine engine(source, execution, [&](const Position& p,const Event& e,const std::optional<ExitQuote>& q){
        return linear_risk(source,s,p,e,q);
    },position);
    std::vector<EventResult> rows;
    engine.run([&](const EventResult& r){ rows.push_back(r); });
    ASSERT_EQ(rows.size(),10u);
    for (std::size_t i=0;i<rows.size();i++) {
        ASSERT_TRUE(rows[i].decision);
        EXPECT_EQ(rows[i].decision->action,i==6 ? Action::reduce_leverage : Action::hold);
    }
    ASSERT_EQ(rows[7].operations.size(),1u);
    EXPECT_EQ(rows[7].operations[0].kind,OperationKind::executed);
    EXPECT_LT(rows[7].position.debt,rows[6].position.debt);
}
}
