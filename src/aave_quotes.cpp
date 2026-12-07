/// @file
/// @brief FR-EXEC-03, FR-POS-05. Конверсия комиссии SY и оценка проскальзывания Aave.
#include "aave_quotes.hpp"
#include <array>
namespace defi_risk::aave {
Quotes::Quotes(EthereumRpc& read) : read_(read), router_(read) {}
QuoteResponse Quotes::get(const QuoteRequest& request, const std::string& pt) {
    const auto& route_info = route(pt);
    const auto& block_hash = request.block.hash;
    const auto oracle = address(call(read_, block_hash, kProvider, "fca513a8")[0]);
    const auto prices = call_batch(read_, block_hash,
                                   {{oracle, "b3596f07", {uint_hex(pt)}},
                                    {oracle, "b3596f07", {uint_hex(kUsdc)}},
                                    {oracle, "b3596f07", {uint_hex(kBase)}}});
    const U usdc_unit = 1000000;
    const auto& pt_price = prices[0][0];
    const auto& usdc_price = prices[1][0];
    const auto& base_price = prices[2][0];
    if (pt_price == 0 || usdc_price == 0 || base_price == 0)
        throw std::invalid_argument("Нулевая цена AaveOracle");
    const U oracle_pt = kScale * pt_price * usdc_unit / (usdc_price * kWad);
    constexpr std::array<const char*, 5> legs{"pt_to_base", "base_to_usdc", "usdc_to_base", "base_to_pt",
                                              "redeem_pt"};
    auto quote = [&](ExchangeLeg leg, const U& volume, bool costs = false) {
        auto fields =
            router_.quote_market(request.block, route_info.market, legs.at(static_cast<unsigned>(leg)),
                                 volume.str(), oracle_pt, costs);
        QuoteResponse response;
        if (fields.size() < 4 || fields.at(0) != "QUOTE")
            throw std::invalid_argument("Нет подтверждённой котировки пула Aave");
        if (fields[1] != "-")
            response.amount_out = U(fields[1]);
        response.pool_missing = fields[3] == "1";
        if (costs && response.amount_out) {
            if (fields.size() < 6)
                throw std::invalid_argument("Нет фактических расходов пула Aave");
            response.included_costs.protocol_fee = U(fields[4]);
            response.included_costs.slippage = U(fields[5]);
        }
        return response;
    };
    const auto leg = request.leg;
    const bool stable = leg == ExchangeLeg::base_to_usdc || leg == ExchangeLeg::usdc_to_base;
    auto result = quote(leg, request.amount_in, stable);
    switch (leg) {
    case ExchangeLeg::pt_to_base:
        result.oracle_amount_out = request.amount_in * pt_price / base_price;
        break;
    case ExchangeLeg::base_to_pt:
        result.oracle_amount_out = request.amount_in * base_price / pt_price;
        break;
    case ExchangeLeg::base_to_usdc:
        result.oracle_amount_out = request.amount_in * base_price * usdc_unit / (usdc_price * kWad);
        break;
    case ExchangeLeg::usdc_to_base:
        result.oracle_amount_out = request.amount_in * usdc_price * kWad / (base_price * usdc_unit);
        break;
    case ExchangeLeg::redeem_pt:
        return result;
    }
    if (stable || !result.amount_out)
        return result;
    const bool buy = leg == ExchangeLeg::base_to_pt;
    const auto reference_output = quote(leg, kWad).amount_out.value();
    const auto sale = quote(ExchangeLeg::base_to_usdc, kWad);
    const U price_numerator = sale.amount_out.value_or(base_price * usdc_unit),
            price_denominator = sale.amount_out ? kWad : usdc_price * kWad;
    if (!sale.amount_out && !sale.pool_missing)
        throw std::invalid_argument("Нет цены sUSDe для расходов Aave");
    const auto market_token = uint_hex(route_info.market), base_token = uint_hex(kBase);
    const auto args = buy ? Words{market_token, base_token, request.amount_in}
                          : Words{market_token, request.amount_in, base_token};
    const auto data = call(read_, block_hash, kRouter, buy ? "26e44ccf" : "31562d05", args, 5);
    if (data[0] != *result.amount_out || reference_output == 0)
        throw std::invalid_argument("Котировки Pendle расходятся");
    // Router возвращает комиссию в SY. previewRedeem переводит её в sUSDe перед оценкой в USDC.
    const auto fee_base = call(read_, block_hash, route_info.sy, "cbe52ae3", {base_token, data[2]})[0];
    result.included_costs.protocol_fee = fee_base * price_numerator / price_denominator;
    // Обе суммы имеют общий знаменатель; округление выполняется после пересчёта разницы в USDC.
    const U reference_value = request.amount_in * reference_output, quoted_value = *result.amount_out * kWad;
    if (reference_value > quoted_value)
        result.included_costs.slippage = (reference_value - quoted_value) * price_numerator /
                                         ((buy ? reference_output : kWad) * price_denominator);
    return result;
}
} // namespace defi_risk::aave
