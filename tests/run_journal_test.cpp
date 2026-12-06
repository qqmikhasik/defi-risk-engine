/// @file
/// @brief Синтетические проверки FR-OUT-01…04 и НФТ-02.

#include "run_journal.hpp"

#include "run_settings.hpp"

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <filesystem>
#include <sstream>
#include <string>

#if __has_include(<zlib.h>)
#include <zlib.h>
#else
struct gzFile_s;
using gzFile = gzFile_s*;
extern "C" gzFile gzopen(const char*, const char*);
extern "C" int gzread(gzFile, void*, unsigned);
extern "C" int gzclose(gzFile);
#endif

namespace defi_risk {
namespace {

class TemporaryJournal {
public:
    TemporaryJournal() {
        static std::atomic<unsigned> next{};
        const auto now = std::chrono::steady_clock::now().time_since_epoch().count();
        path = std::filesystem::temp_directory_path() /
               ("dre-journal-" + std::to_string(now) + "-" + std::to_string(++next) + ".gz");
    }

    ~TemporaryJournal() {
        std::error_code error;
        std::filesystem::remove(path, error);
    }

    std::filesystem::path path;
};

std::string contents(const std::filesystem::path& path) {
    gzFile file = gzopen(path.string().c_str(), "rb");
    if (!file) {
        ADD_FAILURE() << "Не удалось прочитать тестовый журнал";
        return {};
    }
    char buffer[1024];
    std::string data;
    int count;
    while ((count = gzread(file, buffer, sizeof(buffer))) > 0) {
        data.append(buffer, static_cast<std::size_t>(count));
    }
    EXPECT_EQ(count, 0);
    EXPECT_EQ(gzclose(file), 0);
    return data;
}

EventResult record(std::uint64_t sequence, std::int64_t timestamp) {
    EventResult result;
    result.event.sequence = sequence;
    result.event.block = {sequence, std::to_string(sequence), {}, timestamp};
    result.position = {100, 0, 0, true};
    return result;
}

RunSettings settings_for(const TemporaryJournal& output) {
    RunSettings settings;
    settings.mode = "backtest";
    settings.market = "PT-sUSDe/USDC";
    settings.capital = 100;
    settings.journal = output.path;
    return settings;
}

JournalContext context() {
    JournalContext run;
    run.program_version = "0.1.0";
    run.dataset_version = "synthetic-v1";
    run.dataset_sha256 = std::string(64, 'a');
    run.start_block = {0, "genesis", "", 0};
    run.initial_position = {100, 0, 0, true};
    run.initial_oracle_value_of_collateral = 100;
    return run;
}

TEST(RunJournal, RepetitionsHaveIdenticalUtf8AndOmitRpcSecrets) {
    TemporaryJournal output_a;
    TemporaryJournal output_b;
    auto first = settings_for(output_a);
    auto second = settings_for(output_b);
    first.rpc = "https://example.invalid/token=secret-value";
    second.rpc = first.rpc;
    auto result = record(1, 12);
    Decision decision;
    decision.reason = "Кавычки \" и перевод\nстроки";
    decision.risk.ltv = 0.2;
    result.decision = decision;

    RunJournal journal_a(first, context());
    RunJournal journal_b(second, context());
    journal_a.append(result, 120);
    journal_b.append(result, 120);
    journal_a.finish();
    journal_b.finish();

    const auto data = contents(output_a.path);
    EXPECT_EQ(data, contents(output_b.path));
    EXPECT_NE(data.find("\"dataset_version\":\"synthetic-v1\""), std::string::npos);
    EXPECT_NE(data.find("\"oracle_collateral_usdc\":\"120\""), std::string::npos);
    EXPECT_NE(data.find("\"action\":\"hold\""), std::string::npos);
    EXPECT_NE(data.find("Кавычки \\\" и перевод\\nстроки"), std::string::npos);
    EXPECT_EQ(data.find("secret-value"), std::string::npos);
    ASSERT_FALSE(data.empty());
    EXPECT_EQ(data.back(), '\n');
}

TEST(RunJournal, ReportExcludesOrphanedEquityAndOperations) {
    TemporaryJournal output;
    auto run_context = context();
    run_context.opening_costs = {1, 2, 3};
    RunJournal journal(settings_for(output), run_context);

    journal.append(record(1, 1), 80);
    auto orphaned = record(2, 12);
    orphaned.operations.push_back({OperationKind::liquidation, std::nullopt,
                                   orphaned.position, orphaned.position, {}, {}, {}});
    journal.append(orphaned, 20);
    auto rollback = record(3, 12);
    rollback.status = EventStatus::rolled_back;
    rollback.invalidated = {2};
    journal.append(rollback);

    auto accepted = record(4, 365 * 24 * 60 * 60);
    const Order order{1, {1, "1", "0", 1}, Action::reduce_leverage, 20, 40};
    const ExitQuote quote{50, 60, {}};
    accepted.operations.push_back({OperationKind::executed, order, accepted.position,
                                   accepted.position, {5, 6, 7}, quote, {}});
    journal.append(accepted, 120);
    const auto report = journal.finish();

    ASSERT_TRUE(report.annual_return);
    EXPECT_NEAR(*report.annual_return, 0.2, 1e-12);
    ASSERT_TRUE(report.max_drawdown);
    EXPECT_NEAR(*report.max_drawdown, 0.2, 1e-12);
    EXPECT_EQ(report.rebalances, 1);
    EXPECT_EQ(report.liquidations, 0);
    EXPECT_EQ(report.final_equity, "120");
    EXPECT_EQ(report.costs, (Costs{6, 8, 10}));

    std::ostringstream json;
    write_report(json, report);
    EXPECT_NE(json.str().find("\"rebalances\":1"), std::string::npos);
    EXPECT_NE(json.str().find("\"final_equity_usdc\":\"120\""), std::string::npos);
}

TEST(ConsoleOutput, ShowsWarningsAndPeriodicStatusWithoutHoldLines) {
    RunSettings settings;
    settings.mode = "paper-trading";
    std::ostringstream stream;
    ConsoleOutput console(stream, settings);
    console.legend();
    auto result = record(1, 0);
    result.decision = Decision{};
    console.append(result);
    const auto initial_length = stream.str().size();

    result = record(2, 599);
    result.decision = Decision{};
    console.append(result);
    EXPECT_EQ(stream.str().size(), initial_length);
    result = record(3, 600);
    result.decision = Decision{};
    console.append(result);
    EXPECT_GT(stream.str().size(), initial_length);

    result = record(4, 601);
    result.status = EventStatus::paused;
    result.reason = "Узел отстаёт от сети";
    console.append(result);

    const auto output = stream.str();
    EXPECT_EQ(output.find("Держать позицию"), std::string::npos);
    EXPECT_NE(output.find("Узел отстаёт от сети"), std::string::npos);
    EXPECT_NE(output.find("Предупреждение"), std::string::npos);
    EXPECT_NE(output.find("601"), std::string::npos);
}

}  // namespace
}  // namespace defi_risk
