/// @file
/// @brief Журнал, консоль и отчёт (FR-OUT-01…04, FR-MODE-06, НФТ-02).

#include "run_journal.hpp"
#include "checkpoint_journal.hpp"

#include "run_settings.hpp"
#include "risk_model.hpp"
#include "risk_corridor.hpp"

#include <algorithm>
#include <charconv>
#include <cmath>
#include <cstdint>
#include <limits>
#include <ostream>
#include <set>
#include <stdexcept>
#include <string_view>
#include <utility>

#if __has_include(<zlib.h>)
#include <zlib.h>
#else
// Штатный ABI потоковой записи zlib, когда установлен только libz.so.1.
/// @cond INTERNAL
struct gzFile_s;
using gzFile = gzFile_s*;
extern "C" gzFile gzopen(const char*, const char*);
extern "C" int gzwrite(gzFile, const void*, unsigned int);
extern "C" int gzclose(gzFile);
/// @endcond
#endif

namespace defi_risk {
namespace {

std::string json_string(std::string_view value) {
    constexpr std::string_view hex = "0123456789abcdef";
    std::string result{"\""};
    for (const unsigned char character : value) {
        switch (character) {
            case '"': result += "\\\""; break;
            case '\\': result += "\\\\"; break;
            case '\b': result += "\\b"; break;
            case '\f': result += "\\f"; break;
            case '\n': result += "\\n"; break;
            case '\r': result += "\\r"; break;
            case '\t': result += "\\t"; break;
            default:
                if (character < 32) {
                    result += "\\u00";
                    result += hex[character >> 4];
                    result += hex[character & 0xf];
                } else {
                    result += static_cast<char>(character);
                }
        }
    }
    result += '"';
    return result;
}

std::string decimal(double number) {
    if (std::isnan(number)) {
        return "null";
    }
    if (!std::isfinite(number)) {
        return number > 0 ? "\"+inf\"" : "\"-inf\"";
    }
    char buffer[64];
    const auto [end, error] = std::to_chars(buffer, buffer + sizeof(buffer), number,
                                            std::chars_format::general);
    if (error != std::errc{}) {
        throw std::runtime_error("Не удалось записать число в журнал");
    }
    return {buffer, end};
}

std::string usdc(std::string micro) {
    const bool negative = micro.starts_with('-');
    if (negative) micro.erase(0, 1);
    if (micro.size() < 7) micro.insert(0, 7 - micro.size(), '0');
    micro.insert(micro.size() - 6, 1, '.');
    return negative ? "-" + micro : micro;
}

std::string amount(const UInt256& value) {
    return json_string(value.str());
}

template<class Amount>
std::string optional_amount(const std::optional<Amount>& value) {
    return value ? json_string(value->str()) : "null";
}

std::string_view json_bool(bool value) {
    return value ? "true" : "false";
}

class JsonObject {
public:
    void add(std::string_view key, std::string_view value) {
        if (json_.size() > 1) {
            json_ += ',';
        }
        json_ += json_string(key);
        json_ += ':';
        json_ += value;
    }

    std::string finish() && {
        json_ += '}';
        return std::move(json_);
    }

private:
    std::string json_{"{"};
};

template<class Range, class Format>
std::string json_array(const Range& values, Format format) {
    std::string json{"["};
    for (const auto& value : values) {
        if (json.size() > 1) {
            json += ',';
        }
        json += format(value);
    }
    json += ']';
    return json;
}

std::string_view event_kind(EventKind kind) {
    switch (kind) {
        case EventKind::log: return "log";
        case EventKind::end_block: return "end_block";
        case EventKind::interrupted: return "interrupted";
        case EventKind::recovered: return "recovered";
        case EventKind::reorg: return "reorg";
    }
    throw std::invalid_argument("Неизвестный вид события для журнала");
}

std::string_view status_name(EventStatus status) {
    switch (status) {
        case EventStatus::applied: return "applied";
        case EventStatus::duplicate: return "duplicate";
        case EventStatus::paused: return "paused";
        case EventStatus::reduction_infeasible: return "reduction_infeasible";
        case EventStatus::deferred: return "deferred";
        case EventStatus::rolled_back: return "rolled_back";
        case EventStatus::stream_ended: return "stream_ended";
    }
    throw std::invalid_argument("Неизвестный статус события для журнала");
}

std::string_view issue_name(DataIssue issue) {
    switch (issue) {
        case DataIssue::none: return "none";
        case DataIssue::disconnected: return "disconnected";
        case DataIssue::stale_data: return "stale_data";
        case DataIssue::lagging_node: return "lagging_node";
        case DataIssue::node_disagreement: return "node_disagreement";
        case DataIssue::reorganization: return "reorganization";
        case DataIssue::stale_oracle_feed: return "stale_oracle_feed";
        case DataIssue::missing_data: return "missing_data";
    }
    throw std::invalid_argument("Неизвестная причина предупреждения для журнала");
}

std::string_view english_action(Action action) {
    switch (action) {
        case Action::hold: return "hold";
        case Action::reduce_leverage: return "reduce_leverage";
        case Action::increase_leverage: return "increase_leverage";
        case Action::close: return "close";
    }
    throw std::invalid_argument("Неизвестное решение для журнала");
}

std::string_view russian_action(Action action) {
    switch (action) {
        case Action::hold: return "Держать позицию";
        case Action::reduce_leverage: return "Сократить плечо";
        case Action::increase_leverage: return "Нарастить плечо";
        case Action::close: return "Закрыть позицию";
    }
    throw std::invalid_argument("Неизвестное решение для вывода");
}

std::string_view operation_name(OperationKind kind) {
    switch (kind) {
        case OperationKind::executed: return "executed";
        case OperationKind::cancelled: return "cancelled";
        case OperationKind::unfilled: return "unfilled";
        case OperationKind::liquidation: return "liquidation";
        case OperationKind::redemption: return "redemption";
        case OperationKind::orphaned_order: return "orphaned_order";
    }
    throw std::invalid_argument("Неизвестный исход операции для журнала");
}

std::string_view leg_name(ExchangeLeg leg) {
    switch (leg) {
        case ExchangeLeg::pt_to_base: return "pt_to_base";
        case ExchangeLeg::base_to_usdc: return "base_to_usdc";
        case ExchangeLeg::usdc_to_base: return "usdc_to_base";
        case ExchangeLeg::base_to_pt: return "base_to_pt";
        case ExchangeLeg::redeem_pt: return "redeem_pt";
    }
    throw std::invalid_argument("Неизвестное направление обмена для журнала");
}

std::string_view russian_leg(ExchangeLeg leg) {
    switch (leg) {
        case ExchangeLeg::pt_to_base: return "PT в базовый токен";
        case ExchangeLeg::base_to_usdc: return "базовый токен в USDC";
        case ExchangeLeg::usdc_to_base: return "USDC в базовый токен";
        case ExchangeLeg::base_to_pt: return "базовый токен в PT";
        case ExchangeLeg::redeem_pt: return "выкуп PT";
    }
    throw std::invalid_argument("Неизвестное направление обмена для вывода");
}

std::string encode_block(const BlockRef& block) {
    JsonObject json;
    json.add("number", std::to_string(block.number));
    json.add("hash", json_string(block.hash));
    json.add("parent_hash", json_string(block.parent_hash));
    json.add("timestamp", std::to_string(block.timestamp));
    return std::move(json).finish();
}

std::string encode_position(const Position& position) {
    JsonObject json;
    json.add("collateral_pt", amount(position.collateral));
    json.add("debt_usdc", amount(position.debt));
    json.add("borrow_shares", optional_amount(position.borrow_shares));
    json.add("cash_usdc", amount(position.cash));
    json.add("open", json_bool(position.open));
    return std::move(json).finish();
}

std::string encode_costs(const Costs& costs) {
    JsonObject json;
    json.add("protocol_fee_usdc", amount(costs.protocol_fee));
    json.add("gas_usdc", amount(costs.gas));
    json.add("slippage_usdc", amount(costs.slippage));
    return std::move(json).finish();
}

UInt256 discount_numerator(const HistoricalQuote& prior) {
    return prior.oracle_amount_out - std::min(prior.oracle_amount_out, prior.pool_amount_out);
}

std::string encode_fallback(const QuoteFallback& fallback) {
    JsonObject json;
    json.add("leg", json_string(leg_name(fallback.leg)));
    json.add("amount_in", amount(fallback.amount_in));
    json.add("prior_block", encode_block(fallback.prior.block));
    json.add("prior_pool_amount_out", amount(fallback.prior.pool_amount_out));
    json.add("prior_oracle_amount_out", amount(fallback.prior.oracle_amount_out));
    json.add("discount_numerator", amount(discount_numerator(fallback.prior)));
    json.add("discount_denominator", amount(fallback.prior.oracle_amount_out));
    json.add("oracle_amount_out", amount(fallback.oracle_now));
    json.add("amount_out", amount(fallback.amount_out));
    return std::move(json).finish();
}

std::string encode_quote(const std::optional<ExitQuote>& quote) {
    if (!quote) {
        return "null";
    }
    JsonObject json;
    json.add("base_amount", amount(quote->base_amount));
    json.add("usdc_amount", amount(quote->usdc_amount));
    json.add("pt_amount", optional_amount(quote->pt_amount));
    json.add("direction", json_string(quote->pt_amount ? "buy_pt" : "sell_pt"));
    json.add("fallbacks", json_array(quote->fallbacks, encode_fallback));
    return std::move(json).finish();
}

std::string encode_order(const std::optional<Order>& order) {
    if (!order) {
        return "null";
    }
    JsonObject json;
    json.add("origin_sequence", std::to_string(order->origin_sequence));
    json.add("decision_block", encode_block(order->decision_block));
    json.add("action", json_string(english_action(order->action)));
    json.add("debt_amount_usdc", amount(order->debt_amount));
    json.add("collateral_amount_pt", amount(order->collateral_amount));
    return std::move(json).finish();
}

std::string encode_operation(const Operation& operation) {
    JsonObject json;
    json.add("kind", json_string(operation_name(operation.kind)));
    json.add("order", encode_order(operation.order));
    json.add("before", encode_position(operation.before));
    json.add("after", encode_position(operation.after));
    json.add("costs", encode_costs(operation.costs));
    json.add("quote", encode_quote(operation.quote));
    json.add("reason", json_string(operation.reason));
    return std::move(json).finish();
}

std::string encode_decision(const std::optional<Decision>& decision) {
    if (!decision) {
        return "null";
    }
    const auto& risk = decision->risk;
    JsonObject json;
    json.add("action", json_string(english_action(decision->action)));
    json.add("reason", json_string(decision->reason));
    json.add("ltv", decimal(risk.ltv));
    json.add("lower_ltv", decimal(risk.lower));
    json.add("upper_ltv", decimal(risk.upper));
    json.add("target_ltv", decimal(risk.target));
    json.add("effective_target_ltv", decimal(decision->effective_target));
    json.add("liquidation_probability", risk.probability_available ? decimal(risk.liquidation_probability) : "null");
    json.add("health_factor", risk.health_factor ? decimal(*risk.health_factor) : "null");
    json.add("price_drop_to_liquidation", risk.price_drop_to_liquidation ? decimal(*risk.price_drop_to_liquidation) : "null");
    json.add("debt_growth_to_liquidation", risk.debt_growth_to_liquidation ? decimal(*risk.debt_growth_to_liquidation) : "null");
    json.add("reserve_ltv", risk.reserve_ltv ? decimal(*risk.reserve_ltv) : "null");
    json.add("switch_seconds_left", risk.switch_seconds_left ? std::to_string(*risk.switch_seconds_left) : "null");
    json.add("early_exit_usdc", optional_amount(decision->exit_usdc));
    json.add("hold_to_maturity_usdc", optional_amount(risk.hold_usdc));
    json.add("debt_amount_usdc", amount(decision->debt_amount));
    json.add("collateral_amount_pt", amount(decision->collateral_amount));
    json.add("estimated_costs", encode_costs(decision->costs));
    return std::move(json).finish();
}

std::string encode_header(const RunSettings& settings, const JournalContext& context) {
    JsonObject effective;
    effective.add("mode", json_string(settings.mode));
    effective.add("market", json_string(settings.market));
    effective.add("account", settings.account.empty() ? "null" : json_string(settings.account));
    effective.add("capital_usdc", amount(settings.capital));
    effective.add("target_ltv", decimal(settings.target));
    effective.add("epsilon", decimal(settings.epsilon));
    effective.add("depeg", settings.has_depeg ? decimal(settings.depeg) : "null");
    effective.add("interval_minutes", std::to_string(settings.interval_minutes));

    if (context.calibration_days) {
        const auto model = settings.twap_config();
        effective.add("twap_horizon_seconds", std::to_string(model.horizon_seconds));
        effective.add("twap_paths", std::to_string(model.paths));
        effective.add("twap_seed", std::to_string(model.seed));
        effective.add("calibration_days", std::to_string(*context.calibration_days));
    }

    JsonObject header;
    header.add("type", "\"header\"");
    header.add("schema_version", "1");
    header.add("program_version", json_string(context.program_version));
    header.add("settings", std::move(effective).finish());
    header.add("network", json_string(context.network));
    header.add("provenance", context.provenance.empty() ? "null" : json_string(context.provenance));
    header.add("dataset_version", context.dataset_version.empty() ? "null" :
                                     json_string(context.dataset_version));
    header.add("dataset_sha256", context.dataset_sha256.empty() ? "null" :
                                    json_string(context.dataset_sha256));
    header.add("start_block", encode_block(context.start_block));
    header.add("initial_position", encode_position(context.initial_position));
    header.add("initial_oracle_collateral_usdc",
               optional_amount(context.initial_oracle_value_of_collateral));
    header.add("opening_costs", encode_costs(context.opening_costs));
    if (context.initial_morpho_liquidity) {
        header.add("available_borrow_usdc", amount(*context.initial_morpho_liquidity));
    }
    if (context.morpho_opening_gas_sample) {
        header.add("opening_gas_basis", json_string("Бюджет газа взят из квитанции открытия "
                   "PT-sUSDe-31JUL2025 (990824 gas, блок 22516665, tx "
                   "0x2c8dacd99129738f820f25fc41fcc5ca20cc5b927d73e1798723bbad6c5fe097). "
                   "На этом блоке используется цена газа сделки, на остальных блоках "
                   "верхняя медиана цен газа исполненных транзакций. Стоимость переводится в USDC "
                   "по курсам Chainlink ETH/USD и USDC/USD того же блока с округлением вверх "
                   "до минимальной единицы USDC."));
        header.add("rebalance_cost_basis", json_string("Прогноз K_reb для нижней границы LTV "
                   "равен стоимости этого бюджета газа на блоке решения. При удержании позиции "
                   "расходы не списываются. Комиссии и проскальзывание виртуального обмена "
                   "определяются по котировкам на объём операции и входят в сумму обмена."));
    }
    header.add("token_amounts", "\"minimal_units\"");
    return std::move(header).finish();
}

std::string encode_observed_risk(const std::optional<ObservedRisk>& risk) {
    if (!risk) {
        return "null";
    }
    JsonObject json;
    json.add("ltv", decimal(risk->ltv));
    json.add("health_factor", decimal(risk->health_factor));
    json.add("upper_ltv", risk->upper_ltv ? decimal(*risk->upper_ltv) : "null");
    json.add("liquidation_probability", risk->liquidation_probability ?
             decimal(*risk->liquidation_probability) : "null");
    json.add("warning", json_string(risk->warning));
    if (!risk->oracle_component.empty()) json.add("oracle_component", json_string(risk->oracle_component));
    return std::move(json).finish();
}

std::string encode_risk_basis(const EventResult& result) {
    auto basis = result.last_decision_basis;
    std::string source, limits;
    if (result.decision) {
        basis.emplace(result.event, *result.decision);
        source = "decision";
    } else if (basis) {
        source = "last_confirmed_decision";
        limits = "Оценка относится к указанному ранее решению. Исполнение по ней на текущем событии недоступно.";
    }

    JsonObject json;
    if (basis) {
        json.add("block", encode_block(basis->block));
        json.add("log_index", basis->log_index ? std::to_string(*basis->log_index) : "null");
        json.add("action", json_string(english_action(basis->action)));
        json.add("ltv", decimal(basis->ltv));
        json.add("lower_ltv", decimal(basis->lower));
        json.add("upper_ltv", decimal(basis->upper));
        json.add("liquidation_probability", basis->probability ? decimal(*basis->probability) : "null");
        json.add("estimated_costs", encode_costs(basis->costs));
        if (!basis->probability) {
            if (!limits.empty()) limits += " ";
            limits += "Вероятностный прогноз для этой оценки отсутствует.";
        }
    } else {
        const auto& observed = result.observed_risk;
        source = observed ? "protocol_observation" : "unavailable";
        json.add("block", observed ? encode_block(result.event.block) : "null");
        json.add("log_index", "null");
        json.add("action", "null");
        json.add("ltv", observed ? decimal(observed->ltv) : "null");
        json.add("lower_ltv", "null");
        json.add("upper_ltv", observed && observed->upper_ltv ? decimal(*observed->upper_ltv) : "null");
        json.add("liquidation_probability", observed && observed->liquidation_probability ?
                 decimal(*observed->liquidation_probability) : "null");
        json.add("estimated_costs", "null");
        limits = observed ? "Доступны показатели наблюдаемого протокола. Полного расчёта действия на принятой ветви ещё нет."
                          : "На принятой ветви ещё нет достоверной оценки риска и стоимости действия.";
    }
    json.add("source", json_string(source));
    json.add("limits", json_string(limits));
    return std::move(json).finish();
}

std::string encode_record(const EventResult& result, const std::optional<UInt256>& value) {
    const Event& event = result.event;
    JsonObject json;
    json.add("type", "\"event\"");
    json.add("sequence", std::to_string(event.sequence));
    json.add("kind", json_string(event_kind(event.kind)));
    json.add("status", json_string(status_name(result.status)));
    json.add("block", encode_block(event.block));
    json.add("observed_oracle_price", optional_amount(event.observed_oracle_price));
    json.add("observed_log_implied_rate_wad", optional_amount(event.observed_log_implied_rate_wad));
    json.add("log_index", event.log_index ? std::to_string(*event.log_index) : "null");
    if (event.log_index) {
        json.add("log_address", event.log_address.empty() ? "null" : json_string(event.log_address));
        json.add("log_topic", event.log_topic.empty() ? "null" : json_string(event.log_topic));
    }
    json.add("issue", json_string(issue_name(event.issue)));
    json.add("common_ancestor", event.common_ancestor.empty() ? "null" :
                                json_string(event.common_ancestor));
    json.add("position", encode_position(result.position));
    json.add("oracle_collateral_usdc", optional_amount(value));
    json.add("cumulative_costs", encode_costs(result.cumulative_costs));
    json.add("decision", encode_decision(result.decision));
    if (result.decision || !result.reason.empty() || (result.observed_risk && !result.observed_risk->warning.empty()))
        json.add("risk_basis", encode_risk_basis(result));
    json.add("observed_risk", encode_observed_risk(result.observed_risk));
    json.add("exit_quote", encode_quote(result.exit_quote));
    json.add("unavailable_leg", result.unavailable_leg ?
                                json_string(leg_name(*result.unavailable_leg)) : "null");
    json.add("created_order", encode_order(result.created_order));
    json.add("pending_order", encode_order(result.pending_order));
    json.add("operations", json_array(result.operations, encode_operation));
    json.add("invalidated", json_array(result.invalidated, [](std::uint64_t sequence) {
        return std::to_string(sequence);
    }));
    json.add("recommendation", json_string(result.recommendation));
    json.add("reason", json_string(result.reason));
    return std::move(json).finish();
}

std::string encode_report_fallback(const ReportFallback& fallback) {
    JsonObject json;
    json.add("block", encode_block(fallback.block));
    json.add("exchange", encode_fallback(fallback.exchange));
    json.add("usdc_amount", amount(fallback.usdc_amount));
    return std::move(json).finish();
}

bool is_capital_observation(const EventResult& result) {
    return result.event.kind != EventKind::interrupted && result.status != EventStatus::duplicate &&
           result.status != EventStatus::rolled_back && result.status != EventStatus::stream_ended;
}

std::optional<std::string> equity(const Position& position,
                                  const std::optional<UInt256>& oracle_collateral) {
    if (!oracle_collateral && position.collateral != 0) {
        return std::nullopt;
    }
    const UInt256 assets = position.cash + oracle_collateral.value_or(UInt256{});
    return NetUsdc(assets, position.debt).str();
}

Costs total_cost(const Costs& first, const Costs& second) {
    return {first.protocol_fee + second.protocol_fee, first.gas + second.gas,
            first.slippage + second.slippage};
}

struct ReportRow {
    std::uint64_t sequence;
    std::int64_t timestamp;
    std::optional<std::string> marked_equity;
    std::uint64_t rebalances{};
    std::uint64_t liquidations{};
    Costs costs;
    std::vector<ReportFallback> fallbacks;
    bool infeasible{};
};

ReportRow make_report_row(const EventResult& result, const std::optional<UInt256>& value) {
    const auto& block = result.event.block;
    ReportRow row{result.event.sequence, block.timestamp,
                  is_capital_observation(result) ? equity(result.position, value) : std::nullopt,
                  0, 0, {}, {}, result.status==EventStatus::reduction_infeasible};
    for (const auto& operation : result.operations) {
        if (operation.kind == OperationKind::liquidation) {
            ++row.liquidations;
        }
        if (operation.kind != OperationKind::executed && operation.kind != OperationKind::redemption) {
            continue;
        }
        if (operation.order && (operation.order->action == Action::increase_leverage ||
                                operation.order->action == Action::reduce_leverage)) {
            ++row.rebalances;
        }
        row.costs = total_cost(row.costs, operation.costs);
        if (operation.quote) {
            for (const auto& fallback : operation.quote->fallbacks) {
                row.fallbacks.push_back({block, fallback, operation.quote->usdc_amount});
            }
        }
    }
    return row;
}

struct GzipCloser {
    void operator()(gzFile file) const { gzclose(file); }
};

void write_line(gzFile file, std::string line) {
    line += '\n';
    if (line.size() > static_cast<std::size_t>(std::numeric_limits<int>::max()) ||
        gzwrite(file, line.data(), static_cast<unsigned>(line.size())) != static_cast<int>(line.size())) {
        throw std::runtime_error("Не удалось записать журнал gzip");
    }
}

bool warning(const EventResult& result) {
    return result.status == EventStatus::rolled_back || result.status == EventStatus::paused ||
           result.event.issue == DataIssue::stale_oracle_feed || result.unavailable_leg;
}

void print_position(std::ostream& output, const Position& position) {
    output << "залог PT " << position.collateral.str()
           << ", долг USDC " << position.debt.str() << ", свободные USDC " << position.cash.str();
}

void print_observed_risk(std::ostream& output, const ObservedRisk& risk) {
    output << ", LTV " << decimal(risk.ltv) << ", HF " << decimal(risk.health_factor);
    if (risk.upper_ltv) {
        output << ", верхняя граница " << decimal(*risk.upper_ltv);
    }
    if (risk.liquidation_probability) {
        output << ", вероятность ликвидации " << decimal(*risk.liquidation_probability);
    }
    if (!risk.warning.empty()) {
        output << ". " << risk.warning;
    }
    if (!risk.oracle_component.empty()) output << ". Оракул Ojo использует " << risk.oracle_component;
}

void print_costs(std::ostream& output, const Costs& costs) {
    output << "комиссия USDC " << costs.protocol_fee.str() << ", газ USDC " << costs.gas.str()
           << ", проскальзывание USDC " << costs.slippage.str();
}

void print_values(std::ostream& output, const Decision& decision) {
    const auto& risk = decision.risk;
    output << "LTV " << decimal(risk.ltv) << ", нижняя граница " << decimal(risk.lower)
           << ", верхняя граница " << decimal(risk.upper)
           << ", действующая цель " << decimal(decision.effective_target);
    if (risk.probability_available) output << ", вероятность ликвидации " << decimal(risk.liquidation_probability);
    if (risk.health_factor) output << ", HF " << decimal(*risk.health_factor);
    if (risk.reserve_ltv) output << ", резервный LTV " << decimal(*risk.reserve_ltv);
    if (risk.switch_seconds_left) output << ", до переключения (с) " << *risk.switch_seconds_left;
    if (decision.exit_usdc) {
        output << ", остаток при выходе USDC " << decision.exit_usdc->str();
    }
    if (risk.hold_usdc) {
        output << ", остаток в погашение USDC " << risk.hold_usdc->str();
    }
    output << ", ";
    print_costs(output, decision.costs);
}

}  // namespace

/// @cond INTERNAL
struct RunJournal::Impl {
    Impl(const RunSettings& settings, const JournalContext& context, bool resumable)
        : file(resumable ? nullptr : gzopen(settings.journal.string().c_str(), "wb")),
          expected_blocks(settings.historical_blocks), starting_amount(settings.capital.str()),
          capital(std::stold(starting_amount)), start(context.start_block.timestamp),
          opening_costs(context.opening_costs),
          initial_equity(equity(context.initial_position,
                                context.initial_oracle_value_of_collateral)) {
        const auto header = encode_header(settings, context);
        if (resumable) checkpoint = std::make_unique<CheckpointJournal>(settings.journal, header);
        else {
            if (!file) throw std::runtime_error("Не удалось открыть журнал gzip для записи");
            write_line(file.get(), header);
        }
    }

    void observe_coverage(const EventResult& result) {
        if (!expected_blocks || result.status == EventStatus::stream_ended) return;
        if (result.decision && result.status!=EventStatus::reduction_infeasible) ++decisions;
        if (result.event.kind != EventKind::end_block) return;
        const auto& block = result.event.block;
        if (block.number < expected_blocks->first || block.number > expected_blocks->second ||
            block.number - expected_blocks->first != covered ||
            (covered && previous_hash != block.parent_hash))
            throw std::invalid_argument("Неполная последовательность решений на блоке " + std::to_string(block.number));
        const bool observed_stale_feed = result.status == EventStatus::paused &&
                                         result.event.issue == DataIssue::stale_oracle_feed;
        if (result.status != EventStatus::applied && result.status != EventStatus::reduction_infeasible &&
            !observed_stale_feed)
            throw std::invalid_argument("Нельзя подтвердить решение на блоке " + std::to_string(block.number) +
                                        ": " + result.reason);
        previous_hash = block.hash;
        ++covered;
    }

    RunReport report() const {
        RunReport result;
        if (expected_blocks) {
            if (covered != expected_blocks->second - expected_blocks->first + 1)
                throw std::invalid_argument("Прогон закончился до последнего блока выбранного периода");
            result.covered_blocks = covered;
            result.decisions = decisions;
            result.starting_equity = starting_amount;
        }
        result.costs = opening_costs;
        auto peak = capital;
        long double max_drawdown = 0;
        auto final_timestamp = start;
        const auto mark = [&](const std::optional<std::string>& value, std::int64_t timestamp) {
            if (!value) {
                return;
            }
            const long double current = std::stold(*value);
            peak = std::max(peak, current);
            if (peak > 0) {
                max_drawdown = std::max(max_drawdown, (peak - current) / peak);
            }
            result.final_equity = value;
            final_timestamp = timestamp;
        };
        mark(initial_equity, start);
        for (const auto& row : rows) {
            if (invalidated.contains(row.sequence)) {
                continue;
            }
            mark(row.marked_equity, row.timestamp);
            result.costs = total_cost(result.costs, row.costs);
            result.infeasible_reductions += row.infeasible;
            result.rebalances += row.rebalances;
            result.liquidations += row.liquidations;
            result.fallbacks.insert(result.fallbacks.end(), row.fallbacks.begin(), row.fallbacks.end());
        }

        if (peak > 0) {
            result.max_drawdown = static_cast<double>(max_drawdown);
        }
        if (expected_blocks && result.final_equity && capital > 0)
            result.period_return = static_cast<double>(std::stold(*result.final_equity) / capital - 1);
        if (result.final_equity && capital > 0 && final_timestamp > start) {
            const long double final_value = std::stold(*result.final_equity);
            if (final_value >= 0) {
                constexpr long double seconds_per_year = 365 * 24 * 60 * 60;
                const long double elapsed = static_cast<long double>(final_timestamp) - start;
                const auto annual = static_cast<double>(
                    std::pow(final_value / capital, seconds_per_year / elapsed) - 1);
                if (std::isfinite(annual)) {
                    result.annual_return = annual;
                }
            }
        }
        return result;
    }

    std::unique_ptr<gzFile_s, GzipCloser> file;
    std::unique_ptr<CheckpointJournal> checkpoint;
    std::optional<std::pair<std::uint64_t, std::uint64_t>> expected_blocks;
    std::string starting_amount;
    std::string previous_hash;
    std::uint64_t covered{};
    std::uint64_t decisions{};
    long double capital;
    std::int64_t start;
    Costs opening_costs;
    std::optional<std::string> initial_equity;
    std::vector<ReportRow> rows;
    std::set<std::uint64_t> invalidated;
    std::optional<RunReport> completed_report;
};
/// @endcond
RunJournal::RunJournal(const RunSettings& settings, const JournalContext& context, bool resumable)
    : impl_(std::make_unique<Impl>(settings, context, resumable)) {}

bool RunJournal::restoring() const {
    return impl_->checkpoint && impl_->checkpoint->restoring();
}

RunJournal::~RunJournal() = default;

void RunJournal::append(const EventResult& result, const std::optional<UInt256>& value) {
    if (impl_->completed_report || (!impl_->file && !impl_->checkpoint)) {
        throw std::invalid_argument("Журнал уже закрыт");
    }
    impl_->observe_coverage(result);
    auto row = make_report_row(result, value);
    const auto line = encode_record(result, value);
    if (impl_->checkpoint) impl_->checkpoint->append(line);
    else write_line(impl_->file.get(), line);
    impl_->invalidated.insert(result.invalidated.begin(), result.invalidated.end());
    impl_->rows.push_back(std::move(row));
}

RunReport RunJournal::finish() {
    if (!impl_->completed_report) {
        const auto report = impl_->report();
        if (impl_->checkpoint) impl_->checkpoint->finish();
        else if (!impl_->file || gzclose(impl_->file.release()) != 0) {
            throw std::runtime_error("Не удалось завершить запись журнала gzip");
        }
        impl_->completed_report = report;
    }
    return *impl_->completed_report;
}

void write_report(std::ostream& output, const RunReport& report) {
    JsonObject json;
    json.add("type", "\"report\"");
    if (report.starting_equity) {
        json.add("starting_equity_usdc", json_string(*report.starting_equity));
        json.add("period_return", report.period_return ? decimal(*report.period_return) : "null");
        json.add("covered_blocks", std::to_string(report.covered_blocks));
        json.add("decisions", std::to_string(report.decisions));
    }
    json.add("annual_return", report.annual_return ? decimal(*report.annual_return) : "null");
    json.add("max_drawdown", report.max_drawdown ? decimal(*report.max_drawdown) : "null");
    if (report.infeasible_reductions) json.add("infeasible_reductions",std::to_string(report.infeasible_reductions));
    json.add("rebalances", std::to_string(report.rebalances));
    json.add("liquidations", std::to_string(report.liquidations));
    json.add("costs", encode_costs(report.costs));
    json.add("final_equity_usdc", report.final_equity ? json_string(*report.final_equity) : "null");
    json.add("fallbacks", json_array(report.fallbacks, encode_report_fallback));
    output << std::move(json).finish() << '\n';
}

ConsoleOutput::ConsoleOutput(std::ostream& output, const RunSettings& settings)
    : output_(output), starting_capital_(settings.capital), backtest_(settings.mode == "backtest"), aave_(settings.market.starts_with("aave-v3:")),
      interval_seconds_(static_cast<std::int64_t>(settings.interval_minutes) * 60) {}

void ConsoleOutput::legend() const {
    output_ << "Время события в квадратных скобках измеряется в секундах Unix.\n"
            << "Блок обозначает высоту Ethereum. Событие нумеруется в порядке доставки.\n"
            << "Залог PT показывает количество PT в обеспечении, в минимальных единицах токена.\n"
            << "Долг USDC включает начисленные проценты. Суммы USDC указаны в миллионных долях.\n"
            << "Свободные USDC доступны вне залога для оплаты расходов или погашения долга.\n"
            << "LTV равен долгу, делённому на оценку залога по оракулу.\n"
            << "HF показывает отношение предельного долга к текущему. При HF ниже 1 возможна ликвидация.\n"
            << "Нижняя граница LTV определяет уровень, ниже которого проверяется наращивание плеча.\n"
            << "Верхняя граница LTV (L_U) задаёт уровень, выше которого требуется сокращение плеча.\n"
            << "Действующая цель равна меньшему из целевого LTV в настройках и верхней границы.\n"
            << "Вероятность ликвидации показывает долю смоделированных путей, достигших порога.\n"
            << "Резервный LTV использует цену запасного оракула. До переключения (с) показывает остаток таймера.\n"
            << "depeg задаёт относительное снижение цены базового актива в стресс-сценарии.\n"
            << "Остаток при выходе USDC учитывает продажу сейчас, долг и расходы на закрытие.\n"
            << "Остаток в погашение USDC учитывает выкуп в срок, прогнозный долг и расходы.\n"
            << "Комиссия USDC (protocol_fee_usdc) показывает сбор протокола.\n"
            << "Газ USDC (gas_usdc) показывает стоимость вычислений Ethereum, пересчитанную в USDC.\n"
            << "Проскальзывание USDC (slippage_usdc) показывает потери в цене обмена для данного объёма.\n"
            << "Капитал USDC (final_equity_usdc) равен стоимости залога и свободным средствам за вычетом долга.\n"
            << "Начальный капитал (starting_equity_usdc) задаётся до первого обмена.\n"
            << "Доходность периода (period_return) учитывает изменение капитала от открытия до последнего блока.\n"
            << "Число канонических блоков (covered_blocks) и число принятых решений (decisions) описывают покрытие.\n"
            << "Годовая доходность (annual_return) пересчитывает изменение капитала к горизонту 365 суток.\n"
            << "Максимальная просадка (max_drawdown) измеряет наибольшее снижение капитала от пика в долях пика.\n"
            << "Ребалансировки (rebalances) считают исполненные изменения плеча в принятой цепочке.\n"
            << "Ликвидации (liquidations) считают полные и частичные ликвидации в принятой цепочке.\n"
            << "Блок сравнения (prior_block) указывает, откуда взято отношение старой котировки к оценке оракула.\n"
            << "amount_in показывает объём продажи. amount_out показывает полученное количество выходного токена.\n"
            << "prior_pool_amount_out и prior_oracle_amount_out сравнивают прежний выход пула с оценкой оракула.\n"
            << "discount_numerator и discount_denominator задают числитель и знаменатель скидки.\n"
            << "Выход по оракулу (oracle_amount_out) оценивает выходной токен по цене протокола на блоке обмена.\n"
            << "Скидка показывает долю снижения оценки оракула по исторической котировке.\n"
            << "Выручка USDC (usdc_amount) учитывает обе операции обмена залога.\n";
    if (aave_) {
        output_ << "HF_wad выражает health factor Aave в масштабе 10¹⁸.\n"
                << "LT_bps задаёт порог ликвидации в базисных пунктах, 10 000 означает 100%.\n"
                << "collateral_base обозначает стоимость залога по оракулу Aave в единицах 10⁻⁸ USD.\n"
                << "debt_base обозначает стоимость долга по оракулу Aave в тех же единицах.\n"
                << "L_U_wad выражает верхнюю границу LTV после изменения ставки дисконта в масштабе 10¹⁸.\n"
                << "Ревизия пула обозначает версию действующей реализации Aave.\n";
    }
}

void ConsoleOutput::morpho_risk_factor(bool uses_twap) const {
    output_ << (uses_twap ? "Фактор риска: implied rate Pendle.\n" : "Фактор риска: рост долга и depeg.\n");
}

void ConsoleOutput::depeg_table(double liquidation_threshold, double stress_rate, double switch_seconds) const {
    const double growth = borrow_growth(stress_rate, switch_seconds);
    output_ << "Верхняя граница LTV по сценарию:\n";
    for (double depeg : {.01, .02, .05, .10}) {
        output_ << "depeg=" << depeg << " L_U=" << linear_upper_ltv(liquidation_threshold, depeg, growth) << '\n';
    }
}

void ConsoleOutput::append(const EventResult& result) {
    const auto& block = result.event.block;
    if (warning(result)) {
        output_ << '[' << block.timestamp << "] Предупреждение на блоке " << block.number
                << ". " << result.reason << ". ";
        print_position(output_, result.position);
        if (result.decision) {
            output_ << ", ";
            print_values(output_, *result.decision);
        } else if (result.observed_risk) {
            print_observed_risk(output_, *result.observed_risk);
        }
        output_ << '\n';
    }
    if (result.status==EventStatus::reduction_infeasible) {
        output_ << '[' << block.timestamp << "] Блок " << block.number << ". " << result.reason << ". ";
        print_values(output_,*result.decision);output_ << '\n';
    } else if (result.decision && result.decision->action != Action::hold) {
        output_ << '[' << block.timestamp << "] "
                << (result.recommendation.empty() ? russian_action(result.decision->action)
                                                   : std::string_view(result.recommendation))
                << ". " << result.decision->reason << ". ";
        print_values(output_, *result.decision);
        output_ << '\n';
    }
    for (const auto& operation : result.operations) {
        if (operation.kind == OperationKind::cancelled ||
            operation.kind == OperationKind::liquidation) {
            output_ << '[' << block.timestamp << "] Предупреждение на блоке " << block.number
                    << ". " << operation.reason << ". ";
            print_position(output_, operation.after);
            output_ << '\n';
        }
    }

    if (result.event.kind != EventKind::end_block || !is_capital_observation(result)) {
        return;
    }
    ++processed_blocks_;
    const bool due = backtest_ ? processed_blocks_ == 1 || processed_blocks_ % 1000 == 0
        : !previous_status_ || (block.timestamp >= *previous_status_ &&
            static_cast<std::uint64_t>(block.timestamp) -
            static_cast<std::uint64_t>(*previous_status_) >=
            static_cast<std::uint64_t>(interval_seconds_));
    if (due) {
        output_ << '[' << block.timestamp << "] " << (backtest_ ? "Обработан блок " : "Состояние на блоке ")
                << block.number << ". ";
        print_position(output_, result.position);
        if (result.observed_risk) {
            print_observed_risk(output_, *result.observed_risk);
        }
        output_ << '\n';
        previous_status_ = block.timestamp;
    }
}

void ConsoleOutput::finish(const RunReport& report, const Position& position) const {
    output_ << "Итоговое состояние. ";
    print_position(output_, position);
    output_ << '\n';
    if (report.final_equity && starting_capital_ != 0) {
        output_ << "Начальный капитал " << usdc(starting_capital_.str()) << " USDC. "
                << "Конечный капитал по оракулу " << usdc(*report.final_equity) << " USDC.\n";
        if (report.final_equity->starts_with('-')) {
            output_ << "Убыток равен начальному капиталу плюс дефицит "
                    << usdc(report.final_equity->substr(1)) << " USDC.\n";
        } else {
            const auto pnl = NetUsdc(UInt256(*report.final_equity), starting_capital_).str();
            output_ << "Финансовый результат за период " << usdc(pnl) << " USDC.\n";
        }
        if (report.period_return)
            output_ << "Доходность за выбранный период " << decimal(*report.period_return * 100) << "%, "
                    << "обработано блоков " << report.covered_blocks << ", решений " << report.decisions << ".\n";
    }
    if (!backtest_) return;
    if (report.annual_return) {
        output_ << "Годовая доходность при пересчёте на 365 суток, доля " << decimal(*report.annual_return) << '\n';
    }
    if (report.max_drawdown) {
        output_ << "Максимальная просадка, доля " << decimal(*report.max_drawdown) << '\n';
    }
    output_ << "Ребалансировки " << report.rebalances << ", ликвидации " << report.liquidations << ". ";
    output_ << "Комиссия " << usdc(report.costs.protocol_fee.str()) << " USDC, газ "
            << usdc(report.costs.gas.str()) << " USDC, проскальзывание "
            << usdc(report.costs.slippage.str()) << " USDC.";
    output_ << '\n';
    for (const auto& fallback : report.fallbacks) {
        const auto& exchange = fallback.exchange;
        output_ << "Блок " << fallback.block.number << ", обмен " << russian_leg(exchange.leg)
                << ", блок сравнения " << exchange.prior.block.number
                << ", выход по оракулу " << exchange.oracle_now.str() << ", скидка "
                << discount_numerator(exchange.prior).str() << '/'
                << exchange.prior.oracle_amount_out.str() << ", выручка USDC "
                << fallback.usdc_amount.str() << '\n';
    }
}

}  // namespace defi_risk
