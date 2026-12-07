/// @file
/// @brief FR-RISK-04/07. Скользящее окно должно совпасть с новым сбором на той же ветви.
#include "morpho_abi.hpp"
#include "morpho_reader.hpp"
#include <gtest/gtest.h>
#include <iomanip>
#include <sstream>

namespace defi_risk {
namespace {
std::string block_hash(std::uint64_t number, unsigned fork = 0) {
    std::ostringstream result;
    result << "0x" << std::hex << std::setw(64) << std::setfill('0') << (number + fork * 1000);
    return result.str();
}

class RateChain {
public:
    bool changed{};
    std::vector<std::pair<std::uint64_t, std::uint64_t>> log_ranges;

    BlockRef at(std::uint64_t n) const {
        return {n, block_hash(n, changed && n >= 9), block_hash(n - 1, changed && n > 9),
                static_cast<std::int64_t>(n * 12)};
    }

    std::string read(std::string_view method, std::string_view args) {
        JsonDocument request{std::string(args)};
        if (method == "eth_getBlockByNumber") {
            const auto b = at(morpho::quantity(request.text("$[0]")));
            return "{\"number\":" + json_string(morpho::tag(b.number)) +
                   ",\"parentHash\":" + json_string(b.parent_hash) + ",\"hash\":" + json_string(b.hash) +
                   ",\"timestamp\":" + json_string(morpho::tag(b.timestamp)) + "}";
        }
        if (method == "eth_call")
            return json_string("0x" + std::string(9 * 64 - 1, '0') + "1");
        if (method != "eth_getLogs")
            throw std::invalid_argument("Неожиданный метод");
        const auto first = morpho::quantity(request.text("$[0].fromBlock"));
        const auto last = morpho::quantity(request.text("$[0].toBlock"));
        log_ranges.emplace_back(first, last);
        std::string rows{"["};
        for (auto number = first; number <= last; ++number) {
            const auto b = at(number);
            if (number != first)
                rows += ',';
            rows += "{\"blockNumber\":" + json_string(morpho::tag(number)) +
                    ",\"blockHash\":" + json_string(b.hash) +
                    ",\"logIndex\":\"0x0\",\"address\":" + json_string(morpho::july_market) +
                    ",\"topics\":[" + json_string(morpho::rate_event) + "," +
                    json_string(block_hash(b.timestamp)) +
                    "],\"data\":" + json_string(block_hash(number + 1, changed && number >= 9)) + "}";
        }
        return rows + "]";
    }
};

TEST(MorphoRateWindow, ReusesOnlyCanonicalOverlapAndRebuildsAfterFork) {
    RateChain chain;
    EthereumRpc rpc([&](auto m, auto p) { return chain.read(m, p); });
    MorphoReader rolling(rpc);
    const auto history = [&](MorphoReader& r, unsigned n) {
        return r.history(chain.at(n), morpho::july_market, 60);
    };
    history(rolling, 10);
    chain.log_ranges.clear();
    const auto advanced = history(rolling, 12);
    EXPECT_EQ(chain.log_ranges, (decltype(chain.log_ranges){{11, 12}}));
    MorphoReader cold(rpc);
    EXPECT_EQ(advanced, history(cold, 12));
    chain.changed = true;
    chain.log_ranges.clear();
    const auto replaced = history(rolling, 13);
    EXPECT_EQ(chain.log_ranges, (decltype(chain.log_ranges){{9, 13}}));
    MorphoReader after_fork(rpc);
    EXPECT_EQ(replaced, history(after_fork, 13));
}
}
}
