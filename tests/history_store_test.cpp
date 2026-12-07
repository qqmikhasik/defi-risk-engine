/// @file
/// @brief FR-MODE-01/05, FR-DATA-06. Границы дат, сохранение и автономный доступ к RPC.
#include "history_store.hpp"
#include "history_prefetch.hpp"
#include "history_period.hpp"
#include <gtest/gtest.h>
#include <filesystem>
#include <fstream>
#include <map>
#include <sstream>
#include <unistd.h>

namespace defi_risk {
namespace {
struct TempHistory {
    std::filesystem::path dir;
    TempHistory() {
        auto pattern = (std::filesystem::temp_directory_path() / "dre-history-test-XXXXXX").string();
        if (!::mkdtemp(pattern.data()))
            throw std::runtime_error("Не удалось создать каталог теста");
        dir = pattern;
    }
    ~TempHistory() {
        std::error_code ec;
        std::filesystem::remove(dir / "sample.sqlite", ec);
        std::filesystem::remove(dir, ec);
    }
};
}
TEST(HistoryPeriod, UsesCalendarDatesUtcAndExclusiveEnd) {
    auto range = HistoryPeriod::from_dates("2025-05-20", "2025-07-20");
    EXPECT_EQ(range.begin, 1747699200);
    EXPECT_EQ(HistoryPeriod::from_dates("2025-05-20T00:00:11Z", "2025-05-20T00:00:24Z").end,
              range.begin + 24);
    EXPECT_THROW(HistoryPeriod::from_dates("2025-05-20T24:00:00Z", "2025-05-21"), std::invalid_argument);
    EXPECT_THROW(HistoryPeriod::from_dates("2025-05-20T12:60:00Z", "2025-05-21"), std::invalid_argument);
    EXPECT_EQ(range.end - range.begin, 61 * 86400);
    EXPECT_EQ(HistoryPeriod::from_dates("2024-02-29", "2024-03-01").end -
                  HistoryPeriod::from_dates("2024-02-29", "2024-03-01").begin,
              86400);
    EXPECT_THROW(HistoryPeriod::from_dates("2025-02-29", "2025-03-01"), std::invalid_argument);
    EXPECT_THROW(HistoryPeriod::from_dates("2025-05-20", "2025-05-20"), std::invalid_argument);
}
TEST(HistoryArchive, ReopensCapturedCallsWithoutNetworkAndRejectsOtherMarket) {
    TempHistory temp;
    const auto path = temp.dir / "sample.sqlite";
    const auto payload = json_string(std::string(4096, 'x'));
    int calls = 0;
    EthereumRpc origin([&](auto, auto) {
        ++calls;
        return payload;
    });
    {
        HistoryStore db(path, true);
        db.identify("market", "PT");
        auto rpc = db.reader(&origin);
        EXPECT_EQ(rpc.request("eth_call", "[]"), payload);
        EXPECT_EQ(rpc.request("eth_call", "[]"), payload);
        EXPECT_EQ(calls, 1);
        db.flush();
    }
    const auto first_digest = history_file_digest(path);
    {
        HistoryStore db(path, false);
        EXPECT_EQ(db.meta("market"), "PT");
        db.identify("market", "PT");
        EXPECT_THROW(db.identify("market", "other"), std::invalid_argument);
        auto rpc = db.reader(nullptr);
        EXPECT_EQ(rpc.request("eth_call", "[]"), payload);
        EXPECT_THROW(rpc.request("eth_getBlockByNumber", "[]"), RpcError);
        EXPECT_THROW(db.check_offline_reads(), RpcError);
    }
    EXPECT_EQ(history_file_digest(path), first_digest);
}
TEST(HistoryPeriod, RejectsBrokenParentsAndMissingInteriorHeaders) {
    auto hash = [](unsigned n) { return "0x" + std::string(63, '0') + std::to_string(n); };
    std::map<unsigned, BlockRef> chain;
    for (unsigned n = 1; n <= 6; ++n)
        chain.emplace(n, BlockRef{n, hash(n), hash(n - 1), n * 12});
    EthereumRpc archive([&](std::string_view, std::string_view params) {
        const auto tag = JsonDocument(std::string(params)).text("$[0]");
        const auto& block = chain.at(static_cast<unsigned>(std::stoul(tag, nullptr, 16)));
        std::ostringstream json;
        json << "{\"number\":\"0x" << std::hex << block.number << "\",\"timestamp\":\"0x" << block.timestamp
             << "\",\"hash\":" << json_string(block.hash)
             << ",\"parentHash\":" << json_string(block.parent_hash) << "}";
        return json.str();
    });
    const HistoryRange bounds{chain.at(2), chain.at(5), chain.at(6)};
    EXPECT_NO_THROW(verify_history_chain(archive, bounds, {23, 62}));
    EXPECT_THROW(verify_history_chain(archive, bounds, {12, 62}), std::invalid_argument);
    chain.at(4).parent_hash = hash(1);
    EXPECT_THROW(verify_history_chain(archive, bounds, {23, 62}), std::invalid_argument);
    chain.erase(4);
    EXPECT_THROW(verify_history_chain(archive, bounds, {23, 62}), std::out_of_range);
}

TEST(HistoryArchive, ReplaysContractRevertWithoutContactingNode) {
    TempHistory temp;
    const auto path = temp.dir / "sample.sqlite";
    EthereumRpc node([](auto, auto) -> std::string { throw ContractRevert("EVM revert"); });
    {
        HistoryStore db(path, true);
        auto rpc = db.reader(&node);
        EXPECT_THROW(rpc.batch({{"eth_call", "[]"}}), ContractRevert);
        db.flush();
    }
    HistoryStore db(path, false);
    auto rpc = db.reader(nullptr);
    EXPECT_THROW(rpc.request("eth_call", "[]"), ContractRevert);
    EXPECT_NO_THROW(db.check_offline_reads());
}

TEST(HistoryArchive, RejectsWrongHeightBeforeWritingAndCanResume) {
    TempHistory temp;
    const auto path = temp.dir / "sample.sqlite";
    const std::string args = R"(["0x8",false])";
    EthereumRpc wrong([](auto, auto) { return R"({"number":"0x9"})"; });
    {
        HistoryStore db(path, true);
        auto rpc = db.reader(&wrong);
        EXPECT_THROW(rpc.request("eth_getBlockByNumber", args), RpcError);
        EXPECT_EQ(db.downloads(), 0u);
        db.flush();
    }
    EthereumRpc correct([](auto, auto) { return R"({"number":"0x8"})"; });
    HistoryStore restored(path, true);
    auto rpc = restored.reader(&correct);
    EXPECT_EQ(rpc.request("eth_getBlockByNumber", args), R"({"number":"0x8"})");
    restored.flush();
}

TEST(HistoryArchive, FallbackToSingleCallsCountsOnlyDistinctRows) {
    TempHistory temp;
    unsigned singles{};
    EthereumRpc node(
        [&](auto, auto) {
            ++singles;
            return std::string("\"0x1\"");
        },
        [](const auto&) -> std::vector<std::string> { throw RpcError("batch unavailable"); });
    HistoryStore db(temp.dir / "sample.sqlite", true);
    auto source = db.reader(&node);
    const auto values = source.batch({{"eth_call", "[1]"}, {"eth_call", "[2]"}});
    EXPECT_EQ(values.size(), 2u);
    EXPECT_EQ(db.downloads(), 2u);
    EXPECT_EQ(singles, 2u);
    db.flush();
}

TEST(HistoryPrefetch, ReusesOnlyValuesExecutedOnTheRequestedHash) {
    const auto hash = [](unsigned n) { return "0x" + std::string(62, '0') + std::to_string(10 + n); };
    const auto make_header = [&](unsigned n) {
        std::ostringstream json;
        json << "{\"number\":\"0x" << std::hex << n << "\",\"hash\":" << json_string(hash(n))
             << ",\"parentHash\":" << json_string(hash(n - 1)) << "}";
        return json.str();
    };
    unsigned singles{}, packets{};
    const auto reply = [&](std::string_view m, std::string_view params) {
        JsonDocument in(params);
        if (m == "eth_getBlockByNumber")
            return make_header(std::stoul(in.text("$[0]"), nullptr, 16));
        return json_string(in.text("$[1].blockHash"));
    };
    EthereumRpc node(
        [&](auto m, auto p) {
            ++singles;
            return reply(m, p);
        },
        [&](const auto& calls) {
            ++packets;
            std::vector<std::string> rows;
            for (const auto& [m, p] : calls)
                rows.push_back(reply(m, p));
            return rows;
        });
    HistoryPrefetch source(node, 1, 7);
    for (unsigned n = 1; n <= 7; ++n) {
        source.observe(n, make_header(n));
        for (unsigned selector = 1; selector <= 3; ++selector) {
            const auto params = "[{\"data\":\"0x" + std::to_string(selector) +
                                "\"},{\"blockHash\":" + json_string(hash(n)) + ",\"requireCanonical\":true}]";
            EXPECT_EQ(source.request("eth_call", params), json_string(hash(n)));
        }
    }
    EXPECT_EQ(singles, 6u);
    EXPECT_EQ(packets, 2u);
    EXPECT_EQ(source.hits(), 15u);
}

TEST(EthereumJson, PreservesJsonTypesAndChecksArrayFields) {
    JsonDocument document(R"({"rows":[{"n":"3"},{"n":"7"}],"nil":null})");
    EXPECT_EQ(document.texts("$.rows", "$.n"), (std::vector<std::string>{"3", "7"}));
    EXPECT_EQ(document.size("$.rows"), 2u);
    EXPECT_TRUE(document.contains("$.nil"));
    EXPECT_EQ(document.value("$.nil"), "null");
    EXPECT_FALSE(document.contains("$.missing"));
    EXPECT_THROW(document.text("$.nil"), std::invalid_argument);
}
}
