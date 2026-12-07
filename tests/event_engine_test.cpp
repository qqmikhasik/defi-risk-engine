/// @file
/// @brief Синтетические сценарии FR-MODE-04, FR-MODE-07, FR-DATA-07, FR-DEC-04,
/// FR-EXEC-02…03 и FR-POS-11.

#include "event_engine.hpp"

#include <gtest/gtest.h>

#include <utility>

namespace defi_risk {
namespace {

Event end_block(std::uint64_t sequence, std::uint64_t number, std::string hash,
                std::string parent = {}) {
    Event event;
    event.sequence = sequence;
    event.block = {number, std::move(hash), std::move(parent), 100};
    return event;
}

Event log_in(Event event, std::uint64_t index) {
    event.kind = EventKind::log;
    event.log_index = index;
    return event;
}

class TestSource : public EventSource {
public:
    std::vector<QuoteRequest> requests;
    std::function<QuoteResponse(const QuoteRequest&)> get_quote =
        [](const QuoteRequest& request) {
            return QuoteResponse{request.amount_in * 2, std::nullopt, false};
        };
    std::function<std::optional<HistoricalQuote>(const QuoteRequest&)> find_previous =
        [](const QuoteRequest&) { return std::nullopt; };

    std::optional<Event> next() override { return std::nullopt; }

    QuoteResponse quote(const QuoteRequest& request) override {
        requests.push_back(request);
        return get_quote(request);
    }

    std::optional<HistoricalQuote> previous_quote(const QuoteRequest& request) override {
        return find_previous(request);
    }
};

std::optional<RiskAssessment> reduce(const Position&, const Event&,
                                     const std::optional<ExitQuote>&) {
    return RiskAssessment{0.8, 0.3, 0.7, 0.65, 0.02, NetUsdc{0, 0}, 100, 120, std::nullopt};
}

std::optional<RiskAssessment> hold(const Position&, const Event&,
                                   const std::optional<ExitQuote>&) {
    return RiskAssessment{0.6, 0.3, 0.7, 0.65, 0.02, NetUsdc{10'000, 0},
                          std::nullopt, std::nullopt, std::nullopt};
}

TEST(EventEngine, FinalizedHistoryKeepsTipAndProducesIdenticalPositions) {
    TestSource source;
    SimulatedExecution execution;
    EventEngine mutable_chain(source, execution, reduce, {500, 200, 0, true});
    EventEngine finalized(source, execution, reduce, {500, 200, 0, true}, std::nullopt, true);
    for (std::uint64_t height = 100; height != 300; ++height) {
        const auto event = end_block(height, height, std::to_string(height), std::to_string(height - 1));
        const auto original = mutable_chain.process(event);
        const auto result = finalized.process(event);
        EXPECT_EQ(original.position, result.position);
        EXPECT_EQ(original.status, result.status);
        EXPECT_EQ(original.cumulative_costs, result.cumulative_costs);
        EXPECT_EQ(original.operations.size(), result.operations.size());
        EXPECT_EQ(finalized.process(event).status, EventStatus::duplicate);
    }
    auto reorg = end_block(300, 299, "orphan", "298");
    reorg.kind = EventKind::reorg;
    reorg.common_ancestor = "298";
    EXPECT_THROW(finalized.process(reorg), std::invalid_argument);
}

TEST(EventEngine, ExecutesOriginalVolumeOnceOnNextBlock) {
    TestSource source;
    SimulatedExecution execution;
    EventEngine engine(source, execution, reduce, {500, 200, 0, true});

    const auto decision = engine.process(end_block(1, 100, "100"));
    ASSERT_TRUE(decision.created_order);
    ASSERT_TRUE(decision.decision);
    EXPECT_EQ(decision.decision->action, Action::reduce_leverage);
    EXPECT_EQ(decision.position.debt, 200);
    ASSERT_EQ(source.requests.size(), 2);
    EXPECT_EQ(source.requests[0].amount_in, 500);
    EXPECT_EQ(source.requests[1].amount_in, 1000);

    auto next = end_block(2, 101, "101", "100");
    next.costs = {3, 2, 1};
    const auto result = engine.process(next);
    ASSERT_EQ(result.operations.size(), 1);
    EXPECT_EQ(result.operations.front().kind, OperationKind::executed);
    EXPECT_EQ(result.operations.front().order->origin_sequence, 1);
    EXPECT_EQ(result.position.debt, 100);
    EXPECT_EQ(result.position.collateral, 380);
    EXPECT_EQ(result.cumulative_costs, (Costs{3, 2, 1}));
    ASSERT_EQ(source.requests.size(), 6);
    EXPECT_EQ(source.requests[2].block, next.block);
    EXPECT_EQ(source.requests[2].amount_in, 120);
    EXPECT_EQ(source.requests[3].amount_in, 240);

    next.sequence = 3;
    const auto duplicate = engine.process(next);
    EXPECT_EQ(duplicate.status, EventStatus::duplicate);
    EXPECT_TRUE(duplicate.operations.empty());
    EXPECT_EQ(duplicate.position.debt, 100);
}

TEST(EventEngine, ChecksOriginalOrderAfterPartialLiquidation) {
    for (const auto repaid : {140, 50}) {
        TestSource source;
        SimulatedExecution execution;
        EventEngine engine(source, execution, reduce, {500, 200, 0, true});
        const auto ordered = engine.process(end_block(1, 100, "100"));
        ASSERT_TRUE(ordered.created_order);

        auto next = end_block(2, 101, "101", "100");
        next.liquidated_debt = UInt256(repaid);
        next.seized_collateral = 150;
        next.costs = {3, 2, 1};
        const auto result = engine.process(next);
        ASSERT_EQ(result.operations.size(), 2);
        EXPECT_EQ(result.operations[0].kind, OperationKind::liquidation);
        if (repaid == 140) {
            EXPECT_EQ(result.operations[1].kind, OperationKind::cancelled);
            EXPECT_EQ(result.position.debt, 60);
            EXPECT_EQ(result.cumulative_costs, Costs{});
        } else {
            EXPECT_EQ(result.operations[1].kind, OperationKind::executed);
            EXPECT_EQ(result.position.debt, 50);
        }
    }
}

TEST(EventEngine, CancelsPendingOrderAfterFullLiquidation) {
    TestSource source;
    SimulatedExecution execution;
    EventEngine engine(source, execution, reduce, {500, 200, 0, true});
    ASSERT_TRUE(engine.process(end_block(1, 100, "100")).created_order);

    auto next = end_block(2, 101, "101", "100");
    next.fully_liquidated = true;
    next.liquidated_debt = 200;
    next.seized_collateral = 500;
    next.costs = {3, 2, 1};
    const auto result = engine.process(next);

    ASSERT_EQ(result.operations.size(), 2);
    EXPECT_EQ(result.operations[0].kind, OperationKind::liquidation);
    EXPECT_EQ(result.operations[1].kind, OperationKind::cancelled);
    EXPECT_EQ(result.operations[1].costs, Costs{});
    EXPECT_EQ(result.cumulative_costs, Costs{});
    EXPECT_FALSE(result.position.open);
    EXPECT_FALSE(result.decision);
}

TEST(EventEngine, RedeemsAtMaturityBeforeCancellingPendingOrder) {
    TestSource source;
    source.get_quote = [](const QuoteRequest& request) {
        switch (request.leg) {
            case ExchangeLeg::redeem_pt:
                return QuoteResponse{request.amount_in * 4 / 5, std::nullopt, false};
            case ExchangeLeg::base_to_usdc:
                return QuoteResponse{request.amount_in * 5 / 4, std::nullopt, false};
            default:
                return QuoteResponse{request.amount_in, std::nullopt, false};
        }
    };
    SimulatedExecution execution;
    EventEngine engine(source, execution, reduce, {100, 60, 0, true});
    ASSERT_TRUE(engine.process(end_block(1, 100, "100")).created_order);

    auto matured = end_block(2, 101, "101", "100");
    matured.matured = true;
    matured.costs = {0, 2, 0};
    const auto result = engine.process(matured);
    ASSERT_EQ(result.operations.size(), 2);
    EXPECT_EQ(result.operations[0].kind, OperationKind::redemption);
    EXPECT_EQ(result.operations[1].kind, OperationKind::cancelled);
    EXPECT_EQ(result.operations[1].costs, Costs{});
    EXPECT_EQ(result.position, (Position{0, 0, 38, false}));
    ASSERT_EQ(source.requests.size(), 4);
    EXPECT_EQ(source.requests[2].leg, ExchangeLeg::redeem_pt);
    EXPECT_EQ(source.requests[2].amount_in, 100);
    EXPECT_EQ(source.requests[3].amount_in, 80);
}

TEST(EventEngine, RestoresPendingOrderAndRemovesOrphanedCosts) {
    TestSource source;
    SimulatedExecution execution;
    EventEngine engine(source, execution, reduce, {500, 200, 0, true});
    ASSERT_TRUE(engine.process(end_block(1, 100, "100")).created_order);

    auto old_block = end_block(2, 101, "101a", "100");
    old_block.costs = {10, 10, 10};
    ASSERT_TRUE(engine.process(old_block).created_order);
    auto reorg = end_block(3, 101, "101b", "100");
    reorg.kind = EventKind::reorg;
    reorg.common_ancestor = "100";
    const auto restored = engine.process(reorg);
    EXPECT_EQ(restored.status, EventStatus::rolled_back);
    EXPECT_EQ(restored.invalidated, (std::vector<std::uint64_t>{2}));
    ASSERT_EQ(restored.operations.size(), 1);
    EXPECT_EQ(restored.operations[0].kind, OperationKind::orphaned_order);
    EXPECT_EQ(restored.position.debt, 200);
    EXPECT_EQ(restored.cumulative_costs, Costs{});
    ASSERT_TRUE(restored.last_decision_basis);
    EXPECT_EQ(restored.last_decision_basis->block.hash, "100");
    EXPECT_EQ(restored.last_decision_basis->costs, Costs{});
    ASSERT_TRUE(restored.pending_order);
    EXPECT_EQ(restored.pending_order->origin_sequence, 1);

    auto accepted = end_block(4, 101, "101b", "100");
    accepted.costs = {1, 2, 3};
    const auto replay = engine.process(accepted);
    EXPECT_FALSE(replay.decision);
    ASSERT_EQ(replay.operations.size(), 1);
    EXPECT_EQ(replay.operations[0].order->origin_sequence, 1);
    EXPECT_EQ(replay.position.debt, 100);

    const auto tip = end_block(5, 102, "102b", "101b");
    EXPECT_FALSE(engine.process(tip).decision);
    auto recovered = tip;
    recovered.kind = EventKind::recovered;
    recovered.sequence = 6;
    const auto resumed = engine.process(recovered);
    EXPECT_TRUE(resumed.decision);
    EXPECT_EQ(resumed.position.debt, 100);
    EXPECT_EQ(resumed.cumulative_costs, (Costs{1, 2, 3}));
}

TEST(EventEngine, PreservesArrivalOrderAndUpdatesDebtOnceAfterDisconnect) {
    TestSource source;
    SimulatedExecution execution;
    EventEngine engine(source, execution, hold, {500, 200, 0, true});
    EXPECT_TRUE(engine.process(end_block(1, 100, "100")).decision);

    auto broken = end_block(2, 100, "100");
    broken.kind = EventKind::interrupted;
    broken.issue = DataIssue::disconnected;
    EXPECT_EQ(engine.process(broken).status, EventStatus::paused);

    auto first_log = log_in(end_block(3, 101, "101", "100"), 8);
    first_log.accrued_debt = 30;
    const auto first_result = engine.process(first_log);
    EXPECT_EQ(first_result.event.log_index, 8);
    EXPECT_FALSE(first_result.decision);

    auto second_log = log_in(end_block(4, 101, "101", "100"), 7);
    const auto second_result = engine.process(second_log);
    EXPECT_EQ(second_result.event.log_index, 7);
    EXPECT_FALSE(second_result.decision);
    first_log.sequence = 5;
    EXPECT_EQ(engine.process(first_log).status, EventStatus::duplicate);
    const auto tip = end_block(6, 101, "101", "100");
    EXPECT_FALSE(engine.process(tip).decision);

    auto recovered = tip;
    recovered.kind = EventKind::recovered;
    recovered.sequence = 7;
    const auto resumed = engine.process(recovered);
    EXPECT_TRUE(resumed.decision);
    EXPECT_EQ(resumed.position, (Position{500, 230, 0, true}));
}

TEST(EventEngine, DefersExitComparisonAndRecordsLastUnfilledOrder) {
    TestSource source;
    SimulatedExecution execution;
    const RiskEvaluator close = [](const Position&, const Event&, const auto&) {
        return RiskAssessment{0.2, 0.3, 0.7, 0.65, 0.01, NetUsdc{100, 0}, {}, {}, 40};
    };
    EventEngine engine(source, execution, close, {500, 200, 0, true});
    const auto log = engine.process(log_in(end_block(1, 100, "100"), 8));
    EXPECT_EQ(log.status, EventStatus::deferred);
    EXPECT_TRUE(source.requests.empty());

    const auto result = engine.process(end_block(2, 100, "100"));
    ASSERT_TRUE(result.decision);
    EXPECT_EQ(result.decision->action, Action::close);
    ASSERT_TRUE(result.pending_order);
    const auto terminal = engine.finish();
    ASSERT_TRUE(terminal);
    ASSERT_EQ(terminal->operations.size(), 1);
    EXPECT_EQ(terminal->operations[0].kind, OperationKind::unfilled);
    EXPECT_EQ(terminal->position, (Position{500, 200, 0, true}));
    EXPECT_EQ(terminal->cumulative_costs, Costs{});
    EXPECT_FALSE(engine.finish());
}

TEST(EventEngine, FallbackUsesExactPairAmountAndStrictlyEarlierBlock) {
    TestSource source;
    source.get_quote = [](const QuoteRequest& request) {
        if (request.leg == ExchangeLeg::base_to_usdc) {
            return QuoteResponse{std::nullopt, 900, true};
        }
        return QuoteResponse{request.amount_in * 2, std::nullopt, false};
    };
    source.find_previous = [](const QuoteRequest& request) -> std::optional<HistoricalQuote> {
        EXPECT_EQ(request.block.number, 100);
        EXPECT_EQ(request.leg, ExchangeLeg::base_to_usdc);
        EXPECT_EQ(request.amount_in, 1000);
        return HistoricalQuote{{99, "99", "98", 88}, 970, 1000};
    };
    SimulatedExecution execution;
    EventEngine engine(source, execution, hold, {500, 200, 0, true});
    const auto result = engine.process(end_block(1, 100, "100", "99"));
    ASSERT_TRUE(result.exit_quote);
    EXPECT_EQ(result.exit_quote->usdc_amount, 873);
    ASSERT_EQ(result.exit_quote->fallbacks.size(), 1);
    EXPECT_EQ(result.exit_quote->fallbacks[0].prior.block.number, 99);
}

TEST(EventEngine, LiveWarnsWhenPoolIsMissingAndSuppressesUnconfirmedClose) {
    TestSource source;
    source.get_quote = [](const QuoteRequest&) { return QuoteResponse{{}, 900, true}; };
    source.find_previous = [](const QuoteRequest&) -> std::optional<HistoricalQuote> {
        ADD_FAILURE() << "Live attempted to use historical fallback";
        return std::nullopt;
    };
    RecommendationExecution execution("Morpho");
    EventEngine engine(source, execution, hold, {500, 200, 0, true});
    const auto result = engine.process(end_block(1, 100, "100"));
    ASSERT_TRUE(result.decision);
    EXPECT_EQ(result.decision->action, Action::hold);
    EXPECT_EQ(result.recommendation, "Держать позицию");
    EXPECT_EQ(result.unavailable_leg, ExchangeLeg::pt_to_base);
    EXPECT_FALSE(result.reason.empty());
}


TEST(EventEngine, RestoresMorphoBorrowSharesBeforeExecutingOnReplacementBranch) {
    TestSource source;
    SimulatedExecution execution;
    const RiskEvaluator increase = [](const Position&, const Event&, const auto&) {
        return RiskAssessment{0.2, 0.3, 0.7, 0.65, 0.02, NetUsdc{10'000, 0}, {}, {}, 120};
    };
    Position initial{500, 200, 0, true};
    initial.borrow_shares = UInt256{200'000'000};
    EventEngine engine(source, execution, increase, initial);

    auto common = end_block(1, 100, "100");
    common.morpho_borrow_index = MorphoBorrowIndex{999, 999'000'000};
    ASSERT_TRUE(engine.process(common).created_order);

    auto orphan = end_block(2, 101, "101a", "100");
    orphan.morpho_borrow_index = MorphoBorrowIndex{1999, 999'000'000};
    const auto old = engine.process(orphan);
    ASSERT_TRUE(old.position.borrow_shares);
    EXPECT_EQ(*old.position.borrow_shares, UInt256{260'000'000});
    EXPECT_EQ(old.position.debt, 520);

    auto fork = end_block(3, 101, "101b", "100");
    fork.kind = EventKind::reorg;
    fork.common_ancestor = "100";
    EXPECT_EQ(engine.process(fork).position, initial);

    auto accepted = end_block(4, 101, "101b", "100");
    accepted.morpho_borrow_index = MorphoBorrowIndex{2999, 999'000'000};
    const auto result = engine.process(accepted);
    ASSERT_TRUE(result.position.borrow_shares);
    EXPECT_EQ(*result.position.borrow_shares, UInt256{240'000'000});
    EXPECT_EQ(result.position.debt, 720);
    ASSERT_EQ(result.operations.size(), 1);
    ASSERT_TRUE(result.operations.front().order);
    EXPECT_EQ(result.operations.front().order->origin_sequence, 1);
    EXPECT_EQ(result.operations.front().after, result.position);
    EXPECT_FALSE(result.decision);
}

TEST(EventEngine, RepaysOriginalAmountAndMarksRemainingMorphoShares) {
    TestSource source;
    SimulatedExecution execution;
    Position initial{500, 200, 0, true};
    initial.borrow_shares = UInt256{200'000'000};
    EventEngine engine(source, execution, reduce, initial);

    auto first = end_block(1, 100, "100");
    first.morpho_borrow_index = MorphoBorrowIndex{999, 999'000'000};
    ASSERT_TRUE(engine.process(first).created_order);

    auto next = end_block(2, 101, "101", "100");
    next.morpho_borrow_index = MorphoBorrowIndex{2999, 999'000'000};
    const auto result = engine.process(next);
    ASSERT_EQ(result.operations.size(), 1);
    ASSERT_TRUE(result.operations.front().order);
    EXPECT_EQ(result.operations.front().order->debt_amount, 100);
    EXPECT_EQ(result.operations.front().before.debt, 600);
    EXPECT_EQ(result.position.debt, 501);
    ASSERT_TRUE(result.position.borrow_shares);
    EXPECT_EQ(*result.position.borrow_shares, UInt256{166'666'667});
}

TEST(EventEngine, IncludesBoundariesAndPrioritizesProtectionThenExit) {
    TestSource source;
    source.get_quote=[](const QuoteRequest& q) { return QuoteResponse{q.amount_in,{},false}; };
    SimulatedExecution executor;
    auto decision=[&](double ltv, UInt256 at_maturity) {
        EventEngine engine(source,executor,[&](const Position&,const Event&,const std::optional<ExitQuote>&) {
            return RiskAssessment{ltv,.75,.85,.80,0,NetUsdc{at_maturity,0},10,10,10};
        },{1000,400,0,true});
        return engine.process(end_block(1,100,"a")).decision.value();
    };
    EXPECT_EQ(decision(.80,600).action,Action::hold);
    EXPECT_EQ(decision(.85,600).action,Action::hold);
    EXPECT_EQ(decision(.86,600).action,Action::reduce_leverage);
    EXPECT_EQ(decision(.75,600).action,Action::hold);
    EXPECT_EQ(decision(.74,600).action,Action::increase_leverage);
    EXPECT_EQ(decision(.86,590).action,Action::reduce_leverage);
    EXPECT_EQ(decision(.74,590).action,Action::close);
    EXPECT_EQ(decision(.74,600).effective_target,.80);
}
TEST(EventEngine, DistinguishesZeroDeficitAndMissingQuoteBeforeComparingExit) {
    TestSource source;
    SimulatedExecution execution;
    const Position position{100, 110, 10, true};
    auto evaluate = [&](std::optional<UInt256> sale, std::optional<NetUsdc> hold_value) {
        source.get_quote = [sale](const QuoteRequest& q) {
            if (q.leg == ExchangeLeg::base_to_usdc) return QuoteResponse{sale, {}, false};
            return QuoteResponse{q.amount_in, {}, false};
        };
        EventEngine engine(source, execution, [&](const Position&, const Event&, const auto&) {
            return RiskAssessment{.8, .75, .85, .8, 0, hold_value, {}, {}, {}};
        }, position);
        return engine.process(end_block(1,100,"a")).decision.value();
    };
    auto zero = evaluate(100, NetUsdc{0, 0});
    ASSERT_TRUE(zero.exit_usdc);
    EXPECT_EQ(zero.exit_usdc->str(), "0");
    EXPECT_EQ(zero.action, Action::hold);
    EXPECT_EQ(evaluate(100, NetUsdc{0, 1}).action, Action::close);
    auto deficit = evaluate(99, NetUsdc{0, 2});
    ASSERT_TRUE(deficit.exit_usdc);
    EXPECT_EQ(deficit.exit_usdc->str(), "-1");
    EXPECT_EQ(deficit.action, Action::close);
    EXPECT_EQ(evaluate(98, NetUsdc{0, 1}).action, Action::hold);
    EXPECT_EQ(evaluate(99, NetUsdc{0, 1}).action, Action::hold);
    auto missing = evaluate(std::nullopt, NetUsdc{0, 10});
    EXPECT_FALSE(missing.exit_usdc);
    EXPECT_EQ(missing.action, Action::hold);
    EXPECT_EQ(evaluate(101, std::nullopt).action, Action::hold);
}

TEST(EventEngine, PurchaseUsesPtOutputAndUsdcInputInJournalRecord) {
    TestSource source;
    SimulatedExecution execution;
    Position initial{10,10,0,true};
    auto e=end_block(2,101,"b","a");
    Order order{1,end_block(1,100,"a").block,Action::increase_leverage,20,0};
    auto operation=execution.execute(source,e,initial,order);
    ASSERT_TRUE(operation.quote && operation.quote->pt_amount);
    EXPECT_EQ(operation.quote->usdc_amount,20);
    EXPECT_EQ(*operation.quote->pt_amount,80);
    EXPECT_EQ(operation.after.collateral,90);
}

TEST(EventEngine, LiquidatesAfterMarkingMorphoSharesAndCancelsPendingOrder) {
    TestSource source;
    SimulatedExecution execution;
    Position initial{500, 400, 0, true};
    initial.borrow_shares = UInt256{400'000'000};
    EventEngine engine(source, execution, reduce, initial);

    auto healthy = end_block(1, 100, "100");
    healthy.observed_oracle_price = UInt256{"1000000000000000000000000000000000000"};
    healthy.morpho_lltv_wad = UInt256{"800000000000000000"};
    healthy.morpho_borrow_index = MorphoBorrowIndex{999, 999'000'000};
    const auto ready = engine.process(healthy);
    ASSERT_TRUE(ready.created_order);
    EXPECT_EQ(ready.position, initial);
    EXPECT_TRUE(ready.operations.empty());

    auto insolvent = healthy;
    insolvent.sequence = 2;
    insolvent.block = {101, "101", "100", 112};
    insolvent.morpho_borrow_index = MorphoBorrowIndex{1000, 999'000'000};
    insolvent.costs = {3, 2, 1};
    const auto result = engine.process(insolvent);

    ASSERT_EQ(result.operations.size(), 2);
    const auto& liquidation = result.operations[0];
    EXPECT_EQ(liquidation.kind, OperationKind::liquidation);
    EXPECT_EQ(liquidation.before.debt, 401);
    // Долг округляется вверх, а вознаграждение ликвидатора считается от 400 USDC.
    EXPECT_EQ(liquidation.before.collateral - liquidation.after.collateral, 425);
    const auto& cancellation = result.operations[1];
    EXPECT_EQ(cancellation.kind, OperationKind::cancelled);
    ASSERT_TRUE(cancellation.order);
    EXPECT_EQ(cancellation.order->origin_sequence, 1);
    EXPECT_EQ(cancellation.costs, Costs{});
    EXPECT_EQ(result.position.collateral, 75);
    EXPECT_EQ(result.position.debt, 0);
    ASSERT_TRUE(result.position.borrow_shares);
    EXPECT_EQ(*result.position.borrow_shares, 0);
    EXPECT_FALSE(result.position.open);
    EXPECT_FALSE(result.pending_order);
    EXPECT_FALSE(result.decision);
    EXPECT_EQ(result.cumulative_costs, Costs{});
}

TEST(EventEngine, PausesUnsupportedVolumesInSimulationAndRecommendations) {
    TestSource source;
    SimulatedExecution simulated;
    RecommendationExecution recommendations("Morpho");
    for (Execution* execution : {static_cast<Execution*>(&simulated),
                                 static_cast<Execution*>(&recommendations)}) {
        for (bool protective : {false, true}) {
            SCOPED_TRACE(testing::Message() << "simulate=" << (execution == &simulated)
                                          << ", protective=" << protective);
            const RiskEvaluator no_executable_amount = [protective](const Position&, const Event&,
                                                                    const auto&) {
                auto risk = RiskAssessment{protective ? 0.8 : 0.2, 0.3, 0.7, 0.65, 0.02,
                                           NetUsdc{10'000, 0}, std::nullopt, std::nullopt, UInt256{0}};
                risk.health_factor = 1.25;
                return risk;
            };
            EventEngine engine(source, *execution, no_executable_amount, {500, 200, 0, true});
            const auto result = engine.process(end_block(1, 100, "100"));

            EXPECT_EQ(result.status, EventStatus::paused);
            EXPECT_FALSE(result.decision);
            EXPECT_FALSE(result.created_order);
            EXPECT_FALSE(result.pending_order);
            EXPECT_TRUE(result.recommendation.empty());
            EXPECT_TRUE(result.operations.empty());
            EXPECT_EQ(result.position, (Position{500, 200, 0, true}));
            EXPECT_NE(result.reason.find("объём"), std::string::npos);
            ASSERT_TRUE(result.observed_risk);
            EXPECT_DOUBLE_EQ(result.observed_risk->ltv, protective ? 0.8 : 0.2);
            EXPECT_DOUBLE_EQ(result.observed_risk->health_factor, 1.25);
            ASSERT_TRUE(result.observed_risk->upper_ltv);
            EXPECT_DOUBLE_EQ(*result.observed_risk->upper_ltv, 0.7);
        }
    }
}

}  // namespace
}  // namespace defi_risk
