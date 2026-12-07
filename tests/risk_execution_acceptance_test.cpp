/// @file
/// @brief Приёмка FR-RISK-04/К2, FR-RISK-05/К1 и FR-EXEC-01/К1.

#include "market_history.hpp"
#include "run_journal.hpp"

#include <gtest/gtest.h>

#include <array>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory>
#include <sstream>
#include <stdexcept>
#include <utility>

extern "C" {
int sqlite3_open(const char*, sqlite3**);
int sqlite3_close(sqlite3*);
int sqlite3_exec(sqlite3*, const char*, int (*)(void*, int, char**, char**), void*, char**);
unsigned char* SHA256(const unsigned char*, std::size_t, unsigned char*);
}

namespace defi_risk {
namespace {

class FormulaFixture {
public:
    FormulaFixture()
        : folder_(std::filesystem::temp_directory_path() /
                  ("dre-oracle-" + std::to_string(
                      std::chrono::steady_clock::now().time_since_epoch().count()))) {
        if (!std::filesystem::create_directory(folder_)) {
            throw std::runtime_error("Не создан отдельный каталог проверки оракула");
        }
        const auto database = folder_ / "oracle.sqlite";
        std::filesystem::copy_file(std::filesystem::path(DRE_EXAMPLE_DIR) / "control-v1.sqlite",
                                   database);

        {
            sqlite3* raw = nullptr;
            const int opened = sqlite3_open(database.c_str(), &raw);
            const std::unique_ptr<sqlite3, decltype(&sqlite3_close)> db(raw, sqlite3_close);
            if (opened != 0 || sqlite3_exec(db.get(), R"sql(
                UPDATE metadata SET value='oracle-formula-mismatch-v1' WHERE key='version';
                UPDATE observations SET base_price='2000000000000000000000000000000000000'
                    WHERE hash IN (SELECT hash FROM blocks WHERE number=107);
            )sql", nullptr, nullptr, nullptr) != 0) {
                throw std::runtime_error("Не испорчен расчётный вход оракула в тестовой копии");
            }
        }

        std::ifstream input(database, std::ios::binary);
        const std::string bytes(std::istreambuf_iterator<char>{input},
                                std::istreambuf_iterator<char>{});
        std::array<unsigned char, 32> digest{};
        if (bytes.empty() ||
            !SHA256(reinterpret_cast<const unsigned char*>(bytes.data()), bytes.size(), digest.data())) {
            throw std::runtime_error("Не вычислен SHA-256 тестовой копии");
        }
        std::ofstream manifest_file(manifest());
        manifest_file << "schema=1\nversion=oracle-formula-mismatch-v1\nfile=oracle.sqlite\nsha256=";
        constexpr std::string_view hex = "0123456789abcdef";
        for (const auto byte : digest) {
            manifest_file << hex[byte >> 4] << hex[byte & 15];
        }
        if (!(manifest_file << '\n')) {
            throw std::runtime_error("Не записан манифест тестовой копии");
        }
    }

    ~FormulaFixture() {
        std::error_code ignored;
        std::filesystem::remove(manifest(), ignored);
        std::filesystem::remove(folder_ / "oracle.sqlite", ignored);
        std::filesystem::remove(folder_, ignored);
    }

    std::filesystem::path manifest() const { return folder_ / "oracle.manifest"; }

private:
    std::filesystem::path folder_;
};

RunSettings linear_settings() {
    RunSettings settings;
    settings.mode = "backtest";
    settings.market = "synthetic-morpho-linear";
    settings.capital = 1'000'000'000;
    settings.has_depeg = true;
    settings.depeg = 0.05;
    return settings;
}

TEST(RiskAcceptance, WarnsCancelsAndResumesOnVerifiedHistoricalOracle) {
    const FormulaFixture fixture;
    const auto settings = linear_settings();
    const Dataset data(fixture.manifest());
    MarketHistory source(data, settings);
    const auto stored = data.query("SELECT o.oracle,o.base_price FROM observations o "
                                   "JOIN blocks b ON b.hash=o.hash WHERE b.number=107");
    ASSERT_EQ(stored.size(), 1);
    EXPECT_EQ(stored[0][0], "1000000000000000000000000000000000000");
    EXPECT_EQ(stored[0][1], "2000000000000000000000000000000000000");

    const auto start = source.start();
    const auto observation = source.observation(start);
    ASSERT_TRUE(observation);
    const auto initial = open_position(source, start, *observation, settings);
    SimulatedExecution execution;
    EventEngine engine(source, execution, [&](const Position& position, const Event& event,
                                             const std::optional<ExitQuote>& exit) {
        return linear_risk(source, settings, position, event, exit);
    }, initial);

    std::ostringstream output;
    ConsoleOutput console(output, settings);
    std::vector<EventResult> journal;
    engine.run([&](const EventResult& result) {
        journal.push_back(result);
        console.append(result);
    });

    ASSERT_EQ(journal.size(), 10);
    for (std::size_t i = 0; i < journal.size(); ++i) {
        EXPECT_EQ(journal[i].event.block.number, 100 + i);
    }
    const auto& approved = journal[6];
    const auto& conflicting = journal[7];
    const auto& restored = journal[8];

    ASSERT_TRUE(approved.created_order);
    EXPECT_EQ(conflicting.status, EventStatus::paused);
    EXPECT_NE(conflicting.reason.find("оракула"), std::string::npos);
    EXPECT_FALSE(conflicting.decision);
    EXPECT_FALSE(conflicting.created_order);
    EXPECT_FALSE(conflicting.pending_order);
    ASSERT_EQ(conflicting.operations.size(), 1);
    EXPECT_EQ(conflicting.operations[0].kind, OperationKind::cancelled);
    ASSERT_TRUE(conflicting.operations[0].order);
    EXPECT_EQ(conflicting.operations[0].order->origin_sequence, approved.created_order->origin_sequence);
    EXPECT_EQ(conflicting.operations[0].costs, Costs{});
    EXPECT_EQ(conflicting.position, approved.position);
    EXPECT_NE(output.str().find("Предупреждение на блоке 107"), std::string::npos);

    EXPECT_EQ(restored.status, EventStatus::applied);
    ASSERT_TRUE(restored.decision);
    EXPECT_EQ(restored.decision->action, Action::hold);
    EXPECT_TRUE(restored.operations.empty());
    EXPECT_EQ(restored.position, approved.position);
    EXPECT_EQ(restored.cumulative_costs, Costs{});
}

class FixedQuotes final : public EventSource {
public:
    std::optional<Event> next() override { return std::nullopt; }

    QuoteResponse quote(const QuoteRequest& request) override {
        return {request.leg == ExchangeLeg::base_to_usdc ? request.amount_in * 2 : request.amount_in,
                std::nullopt, false};
    }

    std::optional<HistoricalQuote> previous_quote(const QuoteRequest&) override {
        return std::nullopt;
    }
};

class RecordingExecution final : public Execution {
public:
    mutable std::vector<std::pair<std::uint64_t, Decision>> received;

    bool allows_quote_fallback() const override { return false; }

    ExecutionDecision on_decision(const Event& event, const Decision& decision) const override {
        received.emplace_back(event.sequence, decision);
        return {};
    }

    Operation execute(EventSource&, const Event&, const Position&, const Order&) const override {
        throw std::logic_error("Исполнитель проверки принимает только решения");
    }

    std::optional<Operation> redeem(EventSource&, const Event&, const Position&) const override {
        throw std::logic_error("Исполнитель проверки не моделирует погашение");
    }
};

TEST(RiskAcceptance, PricesBothLiquidationMarginsAndPassesDecisionsToExecutionInterface) {
    FixedQuotes source;
    RecordingExecution execution;
    const auto settings = linear_settings();
    const Position initial{1000, 400, 0, true};
    MarketObservation snapshot;
    snapshot.oracle = UInt256{"2000000000000000000000000000000000000"};
    snapshot.lltv_wad = UInt256{"800000000000000000"};
    snapshot.redemption_num = 1;
    snapshot.redemption_den = 1;

    const Event first = [] {
        Event event;
        event.sequence = 1;
        event.block = {100, "100", "99", 1200};
        return event;
    }();
    EventEngine engine(source, execution, [&](const Position& position, const Event& event,
                                             const std::optional<ExitQuote>& exit) {
        return market_risk(source, snapshot, 12000, settings, position, event, exit);
    }, initial);
    const auto holding = engine.process(first);

    ASSERT_TRUE(holding.decision);
    EXPECT_EQ(holding.decision->action, Action::hold);
    const auto& risk = holding.decision->risk;
    EXPECT_DOUBLE_EQ(risk.ltv, 0.2);
    ASSERT_TRUE(risk.health_factor);
    EXPECT_DOUBLE_EQ(*risk.health_factor, 4.0);
    ASSERT_TRUE(risk.price_drop_to_liquidation);
    EXPECT_DOUBLE_EQ(*risk.price_drop_to_liquidation, 0.75);
    ASSERT_TRUE(risk.debt_growth_to_liquidation);
    EXPECT_DOUBLE_EQ(*risk.debt_growth_to_liquidation, 3.0);
    EXPECT_FALSE(holding.created_order);
    EXPECT_TRUE(holding.recommendation.empty());

    snapshot.oracle = UInt256{"500000000000000000000000000000000000"};
    Event second = first;
    second.sequence = 2;
    second.block = {101, "101", "100", 1212};
    const auto protective = engine.process(second);

    ASSERT_TRUE(protective.decision);
    EXPECT_EQ(protective.decision->action, Action::reduce_leverage);
    EXPECT_GT(protective.decision->debt_amount, 0);
    ASSERT_TRUE(protective.decision->risk.health_factor);
    EXPECT_DOUBLE_EQ(*protective.decision->risk.health_factor, 1.0);
    ASSERT_TRUE(protective.decision->risk.price_drop_to_liquidation);
    EXPECT_DOUBLE_EQ(*protective.decision->risk.price_drop_to_liquidation, 0.0);
    ASSERT_TRUE(protective.decision->risk.debt_growth_to_liquidation);
    EXPECT_DOUBLE_EQ(*protective.decision->risk.debt_growth_to_liquidation, 0.0);
    EXPECT_TRUE(protective.operations.empty());
    EXPECT_EQ(protective.position, initial);

    ASSERT_EQ(execution.received.size(), 2);
    EXPECT_EQ(execution.received[0].first, first.sequence);
    EXPECT_EQ(execution.received[0].second.action, Action::hold);
    EXPECT_EQ(execution.received[1].first, second.sequence);
    EXPECT_EQ(execution.received[1].second.action, Action::reduce_leverage);
    EXPECT_EQ(execution.received[1].second.debt_amount, protective.decision->debt_amount);
}

}  // namespace
}  // namespace defi_risk
