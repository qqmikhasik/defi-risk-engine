/// @file
/// @brief FR-DATA-06, FR-POS-12. Совместимость выпущенных SQLite-снимков Aave.
#include "aave_contracts.hpp"
#include <algorithm>

namespace defi_risk::aave {
AavePoint snapshot(const JsonDocument& j, bool live, bool synthetic) {
    auto amount = [&](std::string_view key) { return U(j.value(key)); };
    AavePoint p;
    p.block.number = u64(amount("$.number"));
    p.block.hash = hex(j.text("$.hash"), 32);
    const auto kind = j.contains("$.event") ? j.text("$.event") : "end_block";
    if (kind != "end_block") {
        if (kind == "reorg")
            p.kind = EventKind::reorg;
        else if (kind == "interrupted")
            p.kind = EventKind::interrupted;
        else if (kind == "recovered")
            p.kind = EventKind::recovered;
        else
            throw std::invalid_argument("Неизвестное событие Aave");
        return p;
    }
    p.block.parent_hash = hex(j.text("$.parent"), 32);
    p.block.timestamp = std::stoll(j.value("$.timestamp"));
    p.implementation = hex(j.text("$.implementation"), 20);
    p.revision = u64(amount("$.revision"));
    if (live) {
        p.collateral = amount("$.collateral");
        p.debt = amount("$.debt");
        p.hf_wad = amount("$.account_hf");
        p.lt_bps = amount("$.account_lt");
        p.collateral_base = amount("$.account_collateral");
        p.debt_base = amount("$.account_debt");
    } else
        p.lt_bps = amount("$.lt_bps");
    p.pt_price = amount("$.pt_price");
    p.usdc_price = amount("$.usdc_price");
    p.pt_unit = amount("$.pt_unit");
    p.debt_unit = amount("$.debt_unit");
    p.bonus_bps = amount("$.bonus_bps");
    if (j.contains("$.discount_rate_wad"))
        p.rate_wad = amount("$.discount_rate_wad");
    if (j.contains("$.maturity"))
        p.maturity = std::stoll(j.value("$.maturity"));
    if (j.contains("$.discount_updates"))
        p.discount_updates = u64(amount("$.discount_updates"));
    p.stale_oracle_feed = j.contains("$.stale_oracle_feed") && j.value("$.stale_oracle_feed") == "true";
    if (j.contains("$.logs"))
        for (const auto& l : items(j, "$.logs")) {
            auto topic = l.text("$.topic");
            p.logs.push_back({u64(U(l.value("$.index"))), hex(l.text("$.address"), 20),
                              topic == "-" ? "" : hex(topic, 32)});
        }
    if (j.contains("$.execution")) {
        const JsonDocument e(j.value("$.execution"));
        auto num = [&](std::string_view key) { return U(e.value(key)); };
        auto& t = p.trading.emplace();
        t.borrow_index = num("$.borrow_index");
        t.supply_index = num("$.supply_index");
        auto& m = t.market;
        m.borrow_apr = finite_number(e.value("$.borrow_apr"), "ставка Aave");
        if (m.borrow_apr < 0)
            throw std::invalid_argument("Отрицательная ставка Aave");
        t.has_pt_yield = e.value("$.pt_yield") != "null";
        if (t.has_pt_yield)
            m.pt_yield = finite_number(e.value("$.pt_yield"), "доходность PT");
        m.rebalance_cost = num("$.rebalance_cost");
        m.costs.gas = num("$.gas");
        m.costs.protocol_fee = num("$.protocol_fee");
        m.costs.slippage = num("$.slippage");
        m.redemption_num = num("$.redemption_num");
        m.redemption_den = num("$.redemption_den");
        if (e.contains("$.opening_ltv_bps")) {
            const auto n = u64(num("$.opening_ltv_bps"));
            if (n > 10000)
                throw std::invalid_argument("Недопустимый LTV открытия Aave");
            t.opening_ltv_bps = static_cast<unsigned>(n);
        }
        const std::array<std::string, 5> legs{"pt_to_base", "base_to_usdc", "usdc_to_base", "base_to_pt",
                                              "redeem_pt"};
        if (e.size("$.quotes") > 1024)
            throw std::invalid_argument("Слишком много котировок в блоке Aave");
        for (const auto& q : items(e, "$.quotes")) {
            const auto leg = std::find(legs.begin(), legs.end(), q.text("$.leg"));
            const auto tag = q.text("$.kind");
            if (leg == legs.end() ||
                (tag != "exact" && tag != "pool_missing" && !(tag == "synthetic_rate" && synthetic)))
                throw std::invalid_argument("Недопустимое направление или происхождение котировки Aave");
            AaveQuote quote;
            quote.leg = static_cast<ExchangeLeg>(leg - legs.begin());
            quote.amount_in = U(q.value("$.amount_in"));
            quote.pool_missing = tag == "pool_missing";
            quote.synthetic_rate = tag == "synthetic_rate";
            const bool has_out = q.contains("$.amount_out") && q.value("$.amount_out") != "null";
            if (quote.amount_in == 0 || has_out == quote.pool_missing)
                throw std::invalid_argument("Непригодная котировка Aave");
            if (has_out)
                quote.amount_out = U(q.value("$.amount_out"));
            if (q.contains("$.oracle_amount_out")) {
                quote.oracle_amount_out = U(q.value("$.oracle_amount_out"));
                if (*quote.oracle_amount_out == 0 || quote.synthetic_rate)
                    throw std::invalid_argument("Непригодная оценка оракула");
            }
            t.quotes.push_back(std::move(quote));
        }
    }
    finish_point(p);
    return p;
}
} // namespace defi_risk::aave
