/// @file
/// @brief FR-RISK-18, FR-DEC-01. Пакетное чтение котировок для поиска по целым единицам PT.
#include "minimum_sale.hpp"
#include <algorithm>
#include <map>
#include <set>
#include <stdexcept>

namespace defi_risk {
namespace {
struct Interval {
    UInt256 left;
    UInt256 right;
};
// В отличие от width*n/d, промежуточный результат укладывается в uint256.
UInt256 partition(const UInt256& width, unsigned n, unsigned d) {
    return (width / d) * n + (width % d) * n / d;
}
}

std::optional<UInt256> minimum_sale(EventSource& market, const BlockRef& block, const UInt256& collateral,
                                    const UInt256& cash, const UInt256& fixed_cost,
                                    const std::function<UInt256(const UInt256&)>& repayment,
                                    bool* infeasible) {
    if (infeasible)
        *infeasible = false;
    auto required = [&](const UInt256& sold) {
        const auto due = repayment(sold) + fixed_cost;
        return due > cash ? due - cash : UInt256{};
    };
    if (required(0) == 0)
        return UInt256{};
    if (collateral == 0) {
        if (infeasible)
            *infeasible = true;
        return {};
    }
    std::map<UInt256, UInt256> observed{{0, 0}};
    std::optional<UInt256> best;
    std::vector<UInt256> points{collateral};
    constexpr unsigned batch_size = 24;

    while (!points.empty()) {
        auto outputs = market.sale_proceeds_batch(block, points);
        if (outputs.size() != points.size())
            throw std::invalid_argument("Неполный пакет котировок продажи");
        for (std::size_t i = 0; i < points.size(); ++i) {
            if (!outputs[i])
                return {};
            const auto& x = points[i];
            auto [it, inserted] = observed.emplace(x, *outputs[i]);
            if (!inserted)
                throw std::logic_error("Повторная точка поиска объёма продажи");
            if ((it != observed.begin() && std::prev(it)->second > it->second) ||
                (std::next(it) != observed.end() && std::next(it)->second < it->second))
                throw std::invalid_argument("На одном блоке выручка уменьшается с ростом объёма");
            if (*outputs[i] >= required(x) && (!best || x < *best))
                best = x;
        }

        // Для любого a < x < b верно F(x)<=F(b) и D(x)>=D(a+1).
        // Только эти границы позволяют пропустить интервал: разность F-D немонотонна.
        std::vector<Interval> uncertain;
        for (auto a = observed.begin(), b = std::next(a); b != observed.end(); ++a, ++b) {
            if (best && a->first >= *best)
                break;
            if (b->first - a->first > 1 && b->second >= required(a->first + 1))
                uncertain.push_back({a->first, b->first});
            if (uncertain.size() == batch_size)
                break;
        }
        if (uncertain.empty()) {
            if (infeasible)
                *infeasible = !best;
            return best;
        }
        points.clear();
        const auto each = std::max(1u, batch_size / static_cast<unsigned>(uncertain.size()));
        for (const auto& interval : uncertain) {
            const auto width = interval.right - interval.left;
            const auto n = width > each ? each : static_cast<unsigned>(std::stoul((width - 1).str()));
            for (unsigned i = 1; i <= n; ++i) {
                points.push_back(interval.left + partition(width, i, n + 1));
            }
        }
    }
    return best;
}
}
