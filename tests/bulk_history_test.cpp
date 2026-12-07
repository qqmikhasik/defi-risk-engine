/// @file
/// @brief FR-DATA-01/06. Проверка массовых транзакций и возврата к архивному RPC.
#include "bulk_history.hpp"
#include <gtest/gtest.h>
#include <array>
#include <stdexcept>
namespace defi_risk {
namespace {
const std::string h0 = "0x" + std::string(64, '0');
const std::string h1 = "0x" + std::string(64, '1');
const std::string h2 = "0x" + std::string(64, '2');
const std::string tx1 = "0x" + std::string(64, 'a');
const std::string tx2 = "0x" + std::string(64, 'b');

std::string tx(const std::string& hash, bool portal, unsigned index, std::string price) {
    return "{\"hash\":" + json_string(hash) + ",\"transactionIndex\":" +
        (portal ? std::to_string(index) : json_string("0x" + std::to_string(index))) +
        ",\"gasPrice\":" + json_string(price) + "}";
}

std::string block(unsigned n, bool portal, bool full, std::string price = "0x0",
                  bool reverse = false, unsigned first_index = 0) {
    const auto& hash = n == 1 ? h1 : h2;
    const auto& parent = n == 1 ? h0 : h1;
    const auto quantity = [portal](unsigned x) {
        return portal ? std::to_string(x) : json_string("0x" + std::to_string(x));
    };
    const auto header = "\"number\":" + quantity(n) + ",\"hash\":" + json_string(hash) +
        ",\"parentHash\":" + json_string(parent) + ",\"timestamp\":" + quantity(n) +
        ",\"baseFeePerGas\":\"0x0\"";
    const auto& left = reverse ? tx2 : tx1;
    const auto& right = reverse ? tx1 : tx2;
    const auto transactions = full ? tx(left, portal, first_index, price) + "," + tx(right, portal, 1, "0x1")
                                   : json_string(left) + "," + json_string(right);
    return (portal ? "{\"header\":{" + header + "}" : "{" + header) +
           ",\"transactions\":[" + transactions + "]}";
}
std::string params(const std::string& hash) {
    return "[" + json_string(hash) + ",true]";
}

TEST(BulkHistory, ChecksAnchorAndOrderedEthereumHashesBeforeReturningGasProjection) {
    int fetches{}, witnesses{};
    EthereumRpc rpc([&](auto method, auto p) {
        EXPECT_EQ(method, "eth_getBlockByHash");
        EXPECT_EQ(p, params(h1));
        ++witnesses;
        return block(1, false, true);
    });
    BulkHistory bulk(rpc, 1, 2, [&](auto first, auto last) {
        EXPECT_EQ(first, 1u);
        EXPECT_EQ(last, 2u);
        ++fetches;
        return block(1, true, true) + "\n" + block(2, true, true) + "\n";
    });
    EXPECT_FALSE(bulk.read("eth_getBlockByHash", params(h1)));
    bulk.observe_header(1, block(1, false, false));
    EXPECT_FALSE(bulk.read("eth_getBlockByNumber", "[\"0x1\",false]"));
    EXPECT_FALSE(bulk.read("eth_getBlockByHash", "[" + json_string(h1) + ",false]"));
    EXPECT_EQ(fetches, 0);
    ASSERT_TRUE(bulk.read("eth_getBlockByHash", params(h1)));
    EXPECT_FALSE(bulk.read("eth_getBlockByHash", params(h2)));
    bulk.observe_header(2, block(2, false, false));
    const auto result = bulk.read("eth_getBlockByHash", params(h2));
    ASSERT_TRUE(result);
    JsonDocument got(*result);
    EXPECT_EQ(got.text("$._dre_projection"), "gas-transactions-v1");
    EXPECT_EQ(got.text("$.hash"), h2);
    EXPECT_EQ(got.text("$.transactions[1].hash"), tx2);
    EXPECT_EQ(got.text("$.transactions[1].transactionIndex"), "0x1");
    EXPECT_EQ(got.text("$.transactions[1].gasPrice"), "0x1");
    EXPECT_FALSE(got.contains("$.logsBloom"));
    EXPECT_EQ(fetches, 1);
    EXPECT_EQ(witnesses, 1);
}

TEST(BulkHistory, RejectsInvalidGasOrderHeaderGapsAndIncompleteTransactions) {
    const auto valid = block(1, true, true);
    std::string broken_parent = block(2, true, true);
    broken_parent.replace(broken_parent.find(h1), h1.size(), h0);
    const std::array invalid{block(1, true, true, "0x9"), block(1, true, true, "0x0", true),
        block(1, true, true, "0x0", false, 1), block(2, true, true), valid + "\n" + broken_parent,
        valid + "\n" + valid, std::string("{\"header\":null}"), valid.substr(0, valid.size() - 3)};
    for (const auto& reply : invalid) {
        int fetches{};
        EthereumRpc rpc([](auto, auto) { return block(1, false, true); });
        BulkHistory bulk(rpc, 1, 2, [&](auto, auto) { ++fetches; return reply; });
        bulk.observe_header(1, block(1, false, false));
        EXPECT_FALSE(bulk.read("eth_getBlockByHash", params(h1)));
        EXPECT_FALSE(bulk.read("eth_getBlockByHash", params(h1)));
        EXPECT_EQ(fetches, 1);
    }
}

TEST(BulkHistory, RequiresFullIndependentWitnessAndContinuesShortPortalBatches) {
    auto projected = block(1, false, true);
    projected.insert(1, "\"_dre_projection\":\"gas-transactions-v1\",");
    EthereumRpc fake_witness([&](auto, auto) { return projected; });
    BulkHistory rejected(fake_witness, 1, 1, [](auto, auto) { return block(1, true, true); });
    rejected.observe_header(1, block(1, false, false));
    EXPECT_FALSE(rejected.read("eth_getBlockByHash", params(h1)));

    int witnesses{};
    EthereumRpc rpc([&](auto, auto p) {
        ++witnesses;
        return block(p == params(h1) ? 1 : 2, false, true);
    });
    BulkHistory short_batches(rpc, 1, 2, [](auto first, auto) { return block(first, true, true); });
    short_batches.observe_header(1, block(1, false, false));
    ASSERT_TRUE(short_batches.read("eth_getBlockByHash", params(h1)));
    short_batches.observe_header(2, block(2, false, false));
    ASSERT_TRUE(short_batches.read("eth_getBlockByHash", params(h2)));
    EXPECT_EQ(witnesses, 2);
}

TEST(BulkHistory, FallsBackOnOutageOrDisagreementOutsideWitnessBlock) {
    EthereumRpc rpc([](auto, auto) { return block(1, false, true); });
    BulkHistory unavailable(rpc, 1, 2, [](auto, auto) -> std::string { throw RpcError("HTTP 529"); });
    unavailable.observe_header(1, block(1, false, false));
    EXPECT_FALSE(unavailable.read("eth_getBlockByHash", params(h1)));
    BulkHistory reordered(rpc, 1, 2, [](auto, auto) {
        return block(1, true, true) + "\n" + block(2, true, true, "0x0", true);
    });
    reordered.observe_header(1, block(1, false, false));
    ASSERT_TRUE(reordered.read("eth_getBlockByHash", params(h1)));
    reordered.observe_header(2, block(2, false, false));
    EXPECT_FALSE(reordered.read("eth_getBlockByHash", params(h2)));
}
}
}
