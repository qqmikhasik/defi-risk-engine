/// @file Проверка арифметики минимальных единиц протокола (FR-POS-01).
#include "protocol_uint.hpp"

#include <gtest/gtest.h>
#include <stdexcept>

namespace defi_risk {
namespace {

TEST(ProtocolUInt, UsesAll256BitsAndChecksBounds) {
    const UInt256 max("115792089237316195423570985008687907853269984665640564039457584007913129639935");
    const UInt256 half("57896044618658097711785492504343953926634992332820282019728792003956564819967");
    EXPECT_EQ(max / 2, half);
    EXPECT_EQ(max % 2, 1);
    EXPECT_EQ(half * 2 + 1, max);
    EXPECT_EQ(max / max, 1);
    EXPECT_THROW((void)(max + 1), std::invalid_argument);
    EXPECT_THROW((void)(max * 2), std::invalid_argument);
    EXPECT_THROW((void)(UInt256(0) - 1), std::invalid_argument);
    EXPECT_THROW((void)(max / 0), std::invalid_argument);
    EXPECT_THROW((void)(UInt256("1e20")), std::invalid_argument);
    EXPECT_THROW((void)(UInt256(max.str() + "0")), std::invalid_argument);
}

TEST(ProtocolUInt, CarriesAcrossWordsAndRetainsRemainder) {
    const UInt256 a("79228162514264337593543950335");
    const UInt256 b("18446744073709551617");
    EXPECT_EQ((a * b).str(), "1461501637330902918282912995212100613175766941695");
    EXPECT_EQ((a * b + 12345) / a, b);
    EXPECT_EQ((a * b + 12345) % a, 12345);
}

}  // namespace
}  // namespace defi_risk
