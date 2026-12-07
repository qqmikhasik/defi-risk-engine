/// @file
/// @brief FR-MODE-01/К1, FR-POS-05/К1, FR-EXEC-02. Десять событий одного рынка.
#include "market_history.hpp"
#include <gtest/gtest.h>

namespace defi_risk {
TEST(Backtest, PartialSaleCanRecoverWhenSellingEverythingCannot) {
    class ShallowPool final : public EventSource {
    public:
        std::optional<Event> next() override { return {}; }
        std::optional<HistoricalQuote> previous_quote(const QuoteRequest&) override { return {}; }
        QuoteResponse quote(const QuoteRequest& q) override {
            return {q.leg==ExchangeLeg::pt_to_base ? std::min(q.amount_in,UInt256{40}) : q.amount_in,{},false};
        }
    } pool;
    const auto s=read_settings(DRE_EXAMPLE_DIR "/control.conf");
    auto settings=s;
    settings.target=.75;
    Dataset db(s.dataset);
    MarketHistory source(db,s);
    Event event;
    event.block=source.start();
    auto o=source.observation(event.block).value();
    auto risk=market_risk(pool,o,source.maturity(),settings,{100,80,0,true},event,{},MarketForecast{.76,.1});
    ASSERT_TRUE(risk && risk->reduce_collateral && risk->reduce_debt);
    EXPECT_EQ(*risk->reduce_collateral,20u);
    EXPECT_EQ(*risk->reduce_debt,20u);
}

TEST(Backtest, ProtectsBothOracleValuationsWithSmallestSale) {
    const auto s=read_settings(DRE_EXAMPLE_DIR "/control.conf");
    Dataset db(s.dataset);
    MarketHistory source(db,s);
    Event event;
    event.block=source.start();
    auto o=source.observation(event.block).value();
    o.reserve_price=o.oracle*9/10;
    o.switch_at=event.block.timestamp+1234;
    const Position p{1000,800,0,true};
    auto risk=market_risk(source,o,source.maturity(),s,p,event,{});
    ASSERT_TRUE(risk && risk->reserve_ltv && risk->reduce_debt && risk->reduce_collateral);
    EXPECT_NEAR(*risk->reserve_ltv,8.0/9.0,1e-12);
    EXPECT_EQ(risk->switch_seconds_left,1234);
    EXPECT_NEAR(*risk->health_factor,.915/.8,1e-12);
    EXPECT_NEAR(*risk->price_drop_to_liquidation,1-.8/.915,1e-12);
    EXPECT_NEAR(*risk->debt_growth_to_liquidation,.915/.8-1,1e-12);
    EXPECT_FALSE(risk->probability_available);
    unsigned sale=0;
    while (5*(800-sale) > 4*((1000-sale)*9/10)) ++sale;
    EXPECT_EQ(*risk->reduce_collateral,sale);
    EXPECT_EQ(*risk->reduce_debt,sale);
}

TEST(Backtest, UsesProtocolUpperBoundAndAccruesCollateralOnce) {
    const auto settings = read_settings(DRE_EXAMPLE_DIR "/control.conf");
    Dataset db(settings.dataset);
    MarketHistory source(db, settings);
    const auto first = source.start();
    const auto snapshot = source.observation(first).value();
    SimulatedExecution execution;
    EventEngine engine(source, execution, [&](const Position& p, const Event& e, const auto& q) {
        return market_risk(source, snapshot, source.maturity(), settings, p, e, q, {}, .75);
    }, {1000, 800, 0, true});
    Event event;
    event.sequence = 1;
    event.block = first;
    event.accrued_collateral = 10;
    const auto result = engine.process(event);
    ASSERT_TRUE(result.decision);
    EXPECT_EQ(result.position.collateral, 1010);
    EXPECT_EQ(result.decision->action, Action::reduce_leverage);
    EXPECT_DOUBLE_EQ(result.decision->effective_target, .75);
    EXPECT_FALSE(result.decision->risk.probability_available);
    event.sequence = 2;
    const auto duplicate = engine.process(event);
    EXPECT_EQ(duplicate.status, EventStatus::duplicate);
    EXPECT_EQ(duplicate.position.collateral, 1010);
}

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
