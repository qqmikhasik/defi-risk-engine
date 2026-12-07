/// @file
/// @brief Целые единицы токенов и WAD в расчётах Morpho (FR-POS-01).
#pragma once

#include <array>
#include <compare>
#include <cstdint>
#include <string>
#include <string_view>
#include <utility>

namespace defi_risk {

/// Беззнаковое целое EVM. Переполнение и недопустимый ввод вызывают std::invalid_argument.
class UInt256 {
public:
    /// Конструирует число из младших 64 бит.
    UInt256(std::uint64_t value = 0);
    /// Читает целое число в десятичной записи без пробелов и знака.
    explicit UInt256(std::string_view decimal);
    /// Возвращает десятичную строку без ведущих нулей.
    std::string str() const;
    /// Сравнение по старшим разрядам.
    std::strong_ordering operator<=>(const UInt256& other) const;
    /// Проверка равенства всех разрядов.
    bool operator==(const UInt256&) const = default;
    /// Точная сумма.
    UInt256 operator+(const UInt256& other) const;
    /// Разность при неотрицательном результате.
    UInt256 operator-(const UInt256& other) const;
    /// Точное произведение в пределах uint256.
    UInt256 operator*(const UInt256& other) const;
    /// Целая часть частного.
    UInt256 operator/(const UInt256& other) const;
    /// Остаток деления.
    UInt256 operator%(const UInt256& other) const;

private:
    std::array<std::uint32_t, 8> words_{};
    std::pair<UInt256, UInt256> div_mod(const UInt256& divisor) const;
};

}  // namespace defi_risk
