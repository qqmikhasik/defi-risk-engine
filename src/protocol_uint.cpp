/// @file
/// @brief Реализация точной арифметики FR-POS-01 без расширений компилятора.
#include "protocol_uint.hpp"

#include <algorithm>
#include <stdexcept>

namespace defi_risk {

UInt256::UInt256(std::uint64_t value) {
    words_[0] = static_cast<std::uint32_t>(value);
    words_[1] = static_cast<std::uint32_t>(value >> 32);
}

UInt256::UInt256(std::string_view decimal) {
    if (decimal.empty()) throw std::invalid_argument("пустое целое число");
    for (char digit : decimal) {
        if (digit < '0' || digit > '9') throw std::invalid_argument("ожидается целое без знака");
        *this = *this * 10 + static_cast<unsigned>(digit - '0');
    }
}

std::string UInt256::str() const {
    auto words = words_;
    std::string digits;
    do {
        std::uint64_t remainder = 0;
        for (auto it = words.rbegin(); it != words.rend(); ++it) {
            const auto value = (remainder << 32) | *it;
            *it = static_cast<std::uint32_t>(value / 10);
            remainder = value % 10;
        }
        digits.push_back(static_cast<char>('0' + remainder));
    } while (std::any_of(words.begin(), words.end(), [](auto word) { return word != 0; }));
    std::reverse(digits.begin(), digits.end());
    return digits;
}

std::strong_ordering UInt256::operator<=>(const UInt256& other) const {
    return std::lexicographical_compare_three_way(words_.rbegin(), words_.rend(),
                                                  other.words_.rbegin(), other.words_.rend());
}

UInt256 UInt256::operator+(const UInt256& other) const {
    UInt256 result;
    std::uint64_t carry = 0;
    for (std::size_t i = 0; i < words_.size(); ++i) {
        const auto sum = carry + words_[i] + other.words_[i];
        result.words_[i] = static_cast<std::uint32_t>(sum);
        carry = sum >> 32;
    }
    if (carry) throw std::invalid_argument("сумма превысила uint256");
    return result;
}

UInt256 UInt256::operator-(const UInt256& other) const {
    UInt256 result;
    std::uint64_t borrow = 0;
    for (std::size_t i = 0; i < words_.size(); ++i) {
        const auto subtrahend = borrow + other.words_[i];
        result.words_[i] = static_cast<std::uint32_t>(words_[i] - subtrahend);
        borrow = words_[i] < subtrahend;
    }
    if (borrow) throw std::invalid_argument("разность меньше нуля");
    return result;
}

UInt256 UInt256::operator*(const UInt256& other) const {
    std::array<std::uint32_t, 16> product{};
    for (std::size_t i = 0; i < words_.size(); ++i) {
        std::uint64_t carry = 0;
        for (std::size_t j = 0; j < words_.size(); ++j) {
            const auto pair = static_cast<std::uint64_t>(words_[i]) * other.words_[j];
            const auto sum = pair + carry + product[i + j];
            product[i + j] = static_cast<std::uint32_t>(sum);
            carry = sum >> 32;
        }
        product[i + words_.size()] = static_cast<std::uint32_t>(carry);
    }
    const auto upper = product.begin() + words_.size();
    if (std::any_of(upper, product.end(), [](auto word) { return word != 0; }))
        throw std::invalid_argument("произведение превысило uint256");
    UInt256 result;
    std::copy(product.begin(), upper, result.words_.begin());
    return result;
}

std::pair<UInt256, UInt256> UInt256::div_mod(const UInt256& divisor) const {
    if (divisor == 0) throw std::invalid_argument("деление на ноль");
    UInt256 quotient, remainder;
    // Двоичное деление столбиком: остаток после каждого шага меньше делителя.
    for (int bit = 255; bit >= 0; --bit) {
        std::uint32_t carry = (words_[bit / 32] >> (bit % 32)) & 1U;
        for (auto& word : remainder.words_) {
            const auto next = word >> 31;
            word = (word << 1) | carry;
            carry = next;
        }
        if (remainder >= divisor) {
            remainder = remainder - divisor;
            quotient.words_[bit / 32] |= std::uint32_t{1} << (bit % 32);
        }
    }
    return {quotient, remainder};
}

UInt256 UInt256::operator/(const UInt256& other) const { return div_mod(other).first; }

UInt256 UInt256::operator%(const UInt256& other) const { return div_mod(other).second; }

}  // namespace defi_risk
