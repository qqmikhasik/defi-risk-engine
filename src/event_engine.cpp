/// @file
/// @brief Событийный цикл и исполнение (FR-MODE-04, FR-MODE-06…07, FR-DATA-07,
/// FR-DEC-01, FR-DEC-04…05, FR-EXEC-01…03, FR-POS-06, FR-POS-11, FR-OUT-03).

#include "event_engine.hpp"

#include <algorithm>
#include <cmath>
#include <limits>
#include <stdexcept>
#include <utility>

namespace defi_risk {

Costs Costs::operator+(const Costs& other) const {
    return {protocol_fee + other.protocol_fee, gas + other.gas, slippage + other.slippage};
}

DecisionBasis::DecisionBasis(const Event& event, const Decision& decision)
    : block(event.block), log_index(event.log_index), action(decision.action), ltv(decision.risk.ltv),
      lower(decision.risk.lower), upper(decision.risk.upper),
      probability(decision.risk.probability_available ? std::optional{decision.risk.liquidation_probability}
                                                      : std::nullopt), costs(decision.costs) {}

NetUsdc::NetUsdc(const UInt256& assets, const UInt256& due)
    : deficit_(assets < due), magnitude_(deficit_ ? due - assets : assets - due) {}

std::strong_ordering NetUsdc::operator<=>(const NetUsdc& other) const {
    if (deficit_ != other.deficit_) return other.deficit_ <=> deficit_;
    return deficit_ ? other.magnitude_ <=> magnitude_ : magnitude_ <=> other.magnitude_;
}

std::string NetUsdc::str() const {
    return deficit_ ? "-" + magnitude_.str() : magnitude_.str();
}

namespace {

std::string issue_reason(DataIssue issue) {
    switch (issue) {
        case DataIssue::none:
            return {};
        case DataIssue::disconnected:
            return "Связь с узлом потеряна";
        case DataIssue::stale_data:
            return "Данные программы устарели";
        case DataIssue::lagging_node:
            return "Узел отстаёт от сети";
        case DataIssue::node_disagreement:
            return "Узлы расходятся в ответах";
        case DataIssue::reorganization:
            return "Произошла реорганизация цепочки";
        case DataIssue::stale_oracle_feed:
            return "Протокол использует устаревшее значение фида";
        case DataIssue::missing_data:
            return "Нет обязательных данных";
    }
    throw std::invalid_argument("Неизвестная причина недостоверности данных");
}

bool pauses_decisions(DataIssue issue) {
    return issue != DataIssue::none && issue != DataIssue::stale_oracle_feed;
}

void add_reason(EventResult& result, std::string reason) {
    if (!result.reason.empty()) {
        result.reason += ". ";
    }
    result.reason += reason;
}

std::string_view exchange_name(ExchangeLeg leg) {
    switch (leg) {
        case ExchangeLeg::pt_to_base: return "PT в базовый токен";
        case ExchangeLeg::base_to_usdc: return "базовый токен в USDC";
        case ExchangeLeg::usdc_to_base: return "USDC в базовый токен";
        case ExchangeLeg::base_to_pt: return "базовый токен в PT";
        case ExchangeLeg::redeem_pt: return "выкуп PT";
    }
    throw std::invalid_argument("Неизвестное направление обмена");
}

bool is_decision_boundary(EventKind kind) {
    return kind == EventKind::end_block || kind == EventKind::recovered;
}

UInt256 fixed_cost(const Costs& costs) {
    // Проскальзывание уже уменьшило выход, зафиксированный котировкой.
    return costs.protocol_fee + costs.gas;
}

UInt256 apply_discount(const UInt256& amount, const UInt256& pool, const UInt256& oracle) {
    if (pool >= oracle) {
        return amount;
    }
    // Обычно произведение помещается в 256 бит. Для больших сумм накапливаем
    // целую часть и остаток по битам множимого без промежуточного переполнения.
    try {
        return amount * pool / oracle;
    } catch (const std::invalid_argument&) {
        std::vector<bool> bits;
        for (UInt256 rest = amount; rest != 0; rest = rest / 2) {
            bits.push_back(rest % 2 != 0);
        }
        UInt256 quotient;
        UInt256 remainder;
        for (auto bit = bits.rbegin(); bit != bits.rend(); ++bit) {
            quotient = quotient + quotient;
            if (remainder >= oracle - remainder) {
                remainder = remainder - (oracle - remainder);
                quotient = quotient + 1;
            } else {
                remainder = remainder + remainder;
            }
            if (*bit) {
                if (remainder >= oracle - pool) {
                    remainder = remainder - (oracle - pool);
                    quotient = quotient + 1;
                } else {
                    remainder = remainder + pool;
                }
            }
        }
        return quotient;
    }
}

std::optional<UInt256> quote_leg(EventSource& source, const QuoteRequest& request,
                                 bool allows_fallback, ExitQuote& quote) {
    if (request.amount_in == 0) {
        return UInt256{};
    }
    const QuoteResponse response = source.quote(request);
    if (response.amount_out) {
        quote.included_costs = quote.included_costs + response.included_costs;
        return response.amount_out;
    }
    if (!allows_fallback || !response.pool_missing || !response.oracle_amount_out ||
        request.leg == ExchangeLeg::redeem_pt) {
        return std::nullopt;
    }
    const auto prior = source.previous_quote(request);
    if (!prior || prior->block.number >= request.block.number || prior->oracle_amount_out == 0) {
        return std::nullopt;
    }

    const UInt256 amount = apply_discount(*response.oracle_amount_out, prior->pool_amount_out,
                                          prior->oracle_amount_out);
    quote.fallbacks.push_back({request.leg, request.amount_in, *prior,
                               *response.oracle_amount_out, amount});
    return amount;
}

struct QuotePath {
    std::optional<ExitQuote> quote;
    std::optional<ExchangeLeg> unavailable;
};

QuotePath quote_path(EventSource& source, const BlockRef& block, const UInt256& amount,
                     ExchangeLeg first_leg, ExchangeLeg second_leg, bool allows_fallback) {
    ExitQuote result;
    const auto base = quote_leg(source, {block, first_leg, amount}, allows_fallback, result);
    if (!base) {
        return {std::nullopt, first_leg};
    }
    const auto output = quote_leg(source, {block, second_leg, *base}, allows_fallback, result);
    if (!output) {
        return {std::nullopt, second_leg};
    }
    result.base_amount = *base;
    if (second_leg == ExchangeLeg::base_to_pt) {
        result.usdc_amount = amount;
        result.pt_amount = *output;
    } else result.usdc_amount = *output;
    return {std::move(result), std::nullopt};
}

QuotePath quote_sale(EventSource& source, const BlockRef& block, const UInt256& amount,
                     bool allows_fallback) {
    return quote_path(source, block, amount, ExchangeLeg::pt_to_base, ExchangeLeg::base_to_usdc,
                      allows_fallback);
}

Operation unchanged(OperationKind kind, const std::optional<Order>& order,
                    const Position& position, std::string reason) {
    return {kind, order, position, position, {}, std::nullopt, std::move(reason)};
}

Operation cancelled(const Order& order, const Position& position, std::string reason) {
    return unchanged(OperationKind::cancelled, order, position, std::move(reason));
}

Operation close_with_quote(const Event& event, const Position& position,
                           const std::optional<Order>& order, QuotePath path) {
    const OperationKind kind = order ? OperationKind::executed : OperationKind::redemption;
    if (!path.quote) {
        const std::string reason = "Нет пригодной котировки: " +
                                   std::string(exchange_name(*path.unavailable));
        return unchanged(OperationKind::cancelled, order, position, reason);
    }
    const UInt256 available = position.cash + path.quote->usdc_amount;
    const UInt256 due = position.debt + fixed_cost(event.costs);
    if (available < due) {
        return unchanged(OperationKind::cancelled, order, position,
                         "Выручки и свободных USDC недостаточно для закрытия");
    }
    return {kind, order, position, {0, 0, available - due, false}, event.costs + path.quote->included_costs,
            std::move(path.quote), order ? "Позиция закрыта продажей PT" : "PT выкуплены по номиналу"};
}

Operation reduce_leverage(EventSource& source, const Event& event, const Position& position,
                          const Order& order) {
    if (order.debt_amount == 0 || order.debt_amount > position.debt ||
        order.collateral_amount > position.collateral) {
        return cancelled(order, position, "Исходный объём превышает доступный долг или залог");
    }
    auto path = quote_sale(source, event.block, order.collateral_amount, true);
    if (!path.quote) {
        return cancelled(order, position, "Нет пригодной котировки: " +
                                          std::string(exchange_name(*path.unavailable)));
    }
    const UInt256 available = position.cash + path.quote->usdc_amount;
    const UInt256 due = order.debt_amount + fixed_cost(event.costs);
    if (available < due) {
        return cancelled(order, position, "Выручки и свободных USDC недостаточно для погашения");
    }
    Position after{position.collateral - order.collateral_amount,
                   position.debt - order.debt_amount, available - due, true};
    after.open = after.collateral != 0 || after.debt != 0;
    return {OperationKind::executed, order, position, std::move(after), event.costs + path.quote->included_costs,
            std::move(path.quote), "Долг и залог уменьшены"};
}

Operation increase_leverage(EventSource& source, const Event& event, const Position& position,
                            const Order& order) {
    if (order.debt_amount == 0) {
        return cancelled(order, position, "Объём нового долга равен нулю");
    }
    const UInt256 fees = fixed_cost(event.costs);
    const UInt256 available = position.cash + order.debt_amount;
    if (available <= fees) {
        return cancelled(order, position, "Заёма и свободных USDC недостаточно для покупки PT");
    }
    const UInt256 trade_size = std::min(order.debt_amount, available - fees);
    auto path = quote_path(source, event.block, trade_size, ExchangeLeg::usdc_to_base,
                           ExchangeLeg::base_to_pt, true);
    if (!path.quote || !path.quote->pt_amount || *path.quote->pt_amount == 0) {
        const std::string reason = path.unavailable
            ? "Нет пригодной котировки: " + std::string(exchange_name(*path.unavailable))
            : "Котировка покупки PT даёт нулевой выход";
        return cancelled(order, position, reason);
    }
    Position after{position.collateral + *path.quote->pt_amount,
                   position.debt + order.debt_amount, available - fees - trade_size, true};
    return {OperationKind::executed, order, position, std::move(after), event.costs + path.quote->included_costs,
            std::move(path.quote), "Заём увеличен, купленные PT внесены в залог"};
}

void apply_morpho_trade(const Position& before, Position& after,
                        const std::optional<MorphoBorrowIndex>& index) {
    if (!before.borrow_shares) {
        return;
    }
    if (!after.open || after.debt == 0) {
        after.borrow_shares = UInt256{};
        return;
    }
    if (after.debt == before.debt) {
        after.borrow_shares = before.borrow_shares;
        return;
    }
    if (!index) {
        throw std::invalid_argument("Изменение долговых долей требует рыночного индекса");
    }
    if (after.debt > before.debt) {
        after.borrow_shares = *before.borrow_shares + morpho_borrow_shares_up(
            after.debt - before.debt, index->total_assets, index->total_shares);
    } else {
        after.borrow_shares = *before.borrow_shares - morpho_repay_shares_down(
            before.debt - after.debt, index->total_assets, index->total_shares);
    }
    after.debt = morpho_debt_assets(*index, *after.borrow_shares);
}

bool fraction(double value) {
    return std::isfinite(value) && value >= 0 && value <= 1;
}

Decision choose_action(const Position& position, const RiskAssessment& risk,
                       const Event& event, const std::optional<ExitQuote>& quote) {
    if (std::isnan(risk.ltv) || risk.ltv < 0 || !fraction(risk.lower) ||
        !fraction(risk.upper) || !fraction(risk.target) || !fraction(risk.liquidation_probability)) {
        throw std::invalid_argument("Расчёт риска вернул недопустимые доли");
    }

    Decision decision;
    decision.risk = risk;
    decision.effective_target = std::min(risk.target, risk.upper);
    decision.costs = event.costs;
    if (quote) {
        const UInt256 due = position.debt + fixed_cost(event.costs);
        decision.exit_usdc.emplace(position.cash + quote->usdc_amount, due);
    }

    if (risk.ltv > risk.upper || risk.reserve_ltv.value_or(0) > risk.upper) {
        decision.action = Action::reduce_leverage;
        decision.reason = risk.reserve_ltv.value_or(0) > risk.upper
            ? "LTV по резервной цене выше верхней границы до переключения оракула"
            : "Фактический LTV выше верхней границы";
        decision.debt_amount = risk.reduce_debt.value_or(UInt256{});
        decision.collateral_amount = risk.reduce_collateral.value_or(UInt256{});
    } else if (decision.exit_usdc && risk.hold_usdc && *decision.exit_usdc > *risk.hold_usdc) {
        decision.action = Action::close;
        decision.costs = event.costs + quote->included_costs;
        decision.reason = "Досрочный выход даёт больше USDC, чем удержание до погашения";
        decision.debt_amount = position.debt;
        decision.collateral_amount = position.collateral;
    } else if (risk.ltv < risk.lower && decision.effective_target > risk.ltv) {
        decision.action = Action::increase_leverage;
        decision.reason = "Фактический LTV ниже нижней границы и меньше действующей цели";
        decision.debt_amount = risk.increase_debt.value_or(UInt256{});
    } else {
        decision.costs = {};
        decision.reason = decision.exit_usdc && risk.hold_usdc
            ? "Нет условий для изменения плеча; досрочный выход не выгоднее удержания"
            : "Нет условий для изменения плеча; для сравнения выхода и удержания не хватает котировки";
    }
    return decision;
}

}  // namespace

bool SimulatedExecution::allows_quote_fallback() const {
    return true;
}

ExecutionDecision SimulatedExecution::on_decision(const Event& event,
                                                    const Decision& decision) const {
    if (!is_decision_boundary(event.kind) || decision.action == Action::hold) {
        return {};
    }
    return {Order{event.sequence, event.block, decision.action, decision.debt_amount,
                  decision.collateral_amount}, {}};
}

Operation SimulatedExecution::execute(EventSource& source, const Event& event,
                                      const Position& position, const Order& order) const {
    if (event.block.number <= order.decision_block.number ||
        event.block.number - order.decision_block.number != 1 ||
        event.block.parent_hash != order.decision_block.hash) {
        throw std::invalid_argument("Исполнение требует непосредственного потомка блока решения");
    }
    if (!position.open || event.matured) {
        return cancelled(order, position, "Позиция закрыта или наступил срок погашения PT");
    }
    switch (order.action) {
        case Action::hold:
            throw std::invalid_argument("Решение держать не образует приказ");
        case Action::reduce_leverage:
            return reduce_leverage(source, event, position, order);
        case Action::increase_leverage:
            return increase_leverage(source, event, position, order);
        case Action::close:
            if (order.collateral_amount != position.collateral) {
                return cancelled(order, position, "Размер залога изменился после решения");
            }
            return close_with_quote(event, position, order,
                                    quote_sale(source, event.block, order.collateral_amount, true));
    }
    throw std::invalid_argument("Неизвестное действие приказа");
}

std::optional<Operation> SimulatedExecution::redeem(EventSource& source, const Event& event,
                                                    const Position& position) const {
    return close_with_quote(event, position, std::nullopt,
                            quote_path(source, event.block, position.collateral,
                                       ExchangeLeg::redeem_pt, ExchangeLeg::base_to_usdc, true));
}

RecommendationExecution::RecommendationExecution(std::string venue, std::string token)
    : venue_(std::move(venue)), token_(std::move(token)) {
    if (venue_.empty() || token_.empty()) {
        throw std::invalid_argument("Для рекомендации нужны название площадки и токен");
    }
}

bool RecommendationExecution::allows_quote_fallback() const {
    return false;
}

ExecutionDecision RecommendationExecution::on_decision(const Event&, const Decision& decision) const {
    std::string action;
    switch (decision.action) {
        case Action::hold: return {std::nullopt, "Держать позицию"};
        case Action::reduce_leverage: action = "Сократить плечо"; break;
        case Action::increase_leverage: action = "Нарастить плечо"; break;
        case Action::close: {
            std::string recommendation = "Закрыть позицию на " + venue_;
            if (decision.collateral_amount != 0) {
                recommendation += ", продать " + decision.collateral_amount.str() +
                                  " минимальных единиц PT";
            }
            if (decision.debt_amount != 0) {
                recommendation += ", погасить " + decision.debt_amount.str() +
                                  " минимальных единиц " + token_;
            }
            return {std::nullopt, std::move(recommendation)};
        }
    }
    return {std::nullopt, action + " на " + venue_ + ", долг: " + decision.debt_amount.str() +
                          " минимальных единиц " + token_};
}

Operation RecommendationExecution::execute(EventSource&, const Event&, const Position&,
                                            const Order&) const {
    throw std::invalid_argument("Исполнитель рекомендаций не принимает приказы");
}

std::optional<Operation> RecommendationExecution::redeem(EventSource&, const Event&,
                                                          const Position&) const {
    return std::nullopt;
}

EventEngine::EventEngine(EventSource& source, Execution& execution, RiskEvaluator evaluate,
                         Position initial, std::optional<BlockRef> initial_block, bool finalized_history)
    : source_(source), execution_(execution), evaluate_(std::move(evaluate)),
      state_{std::move(initial), {}, std::nullopt, DataIssue::none, false}, finalized_history_(finalized_history) {
    if (!evaluate_) {
        throw std::invalid_argument("Циклу обработки требуется функция расчёта риска");
    }
    if (initial_block) {
        if (initial_block->hash.empty()) {
            throw std::invalid_argument("У блока исходного снимка отсутствует хеш");
        }
        checkpoints_.push_back({{std::move(*initial_block), {}, {}}, state_, std::nullopt});
    }
}

const Position& EventEngine::position() const {
    return state_.position;
}

void EventEngine::populate(const State& state, EventResult& result) const {
    result.position = state.position;
    result.cumulative_costs = state.costs;
    result.pending_order = state.pending;
    if (continuity_known_) result.last_decision_basis = state.last_basis;
}

void EventEngine::apply_market(const Event& event, State& state, EventResult& result) const {
    state.maturing = state.maturing || event.matured;
    if (event.observed_position) {
        state.position = *event.observed_position;
        return;
    }
    if (!state.position.open) {
        return;
    }
    state.position.collateral = state.position.collateral + event.accrued_collateral;
    if (state.position.borrow_shares && event.morpho_borrow_index) {
        if (event.accrued_debt != 0) {
            throw std::invalid_argument("Для долей Morpho проценты уже учтены в рыночном индексе");
        }
        state.position.debt = morpho_debt_assets(*event.morpho_borrow_index, *state.position.borrow_shares);
    } else {
        state.position.debt = state.position.debt + event.accrued_debt;
    }
    auto repaid=event.liquidated_debt;
    auto seized=event.seized_collateral;
    bool full=event.fully_liquidated;
    if (!full && repaid==0 && seized==0 && !state.maturing && event.morpho_lltv_wad && event.observed_oracle_price) {
        const UInt256 wad("1000000000000000000"), scale("1000000000000000000000000000000000000");
        const UInt256 value=state.position.collateral * *event.observed_oracle_price / scale;
        if (state.position.debt > value * *event.morpho_lltv_wad / wad) {
            repaid=state.position.debt;
            if (state.position.borrow_shares && event.morpho_borrow_index)
                seized=morpho_seized_collateral(*event.morpho_borrow_index,*state.position.borrow_shares,
                    state.position.collateral,*event.observed_oracle_price,*event.morpho_lltv_wad);
            else seized=morpho_seized_for_assets(repaid,state.position.collateral,*event.observed_oracle_price,
                                                 *event.morpho_lltv_wad);
            full=true;
        }
    }
    if (repaid == 0 && seized == 0 && !full) {
        return;
    }
    if (repaid > state.position.debt || seized > state.position.collateral) {
        throw std::invalid_argument("Размер ликвидации превышает долг или залог");
    }
    const Position before = state.position;
    state.position.collateral = before.collateral - seized;
    state.position.debt = before.debt - repaid;
    state.position.open = !full &&
                          (state.position.collateral != 0 || state.position.debt != 0);
    apply_morpho_trade(before, state.position, event.morpho_borrow_index);
    result.operations.push_back({OperationKind::liquidation, std::nullopt, before, state.position,
                                 {}, std::nullopt, "Учтена ликвидация"});
}

void EventEngine::settle(const Event& event, State& state, EventResult& result) const {
    if (state.maturing && state.position.open) {
        if (auto redemption = execution_.redeem(source_, event, state.position)) {
            if (redemption->kind == OperationKind::redemption) {
                apply_morpho_trade(state.position, redemption->after, event.morpho_borrow_index);
                state.position = redemption->after;
                state.costs = state.costs + redemption->costs;
            } else {
                add_reason(result, redemption->reason);
            }
            result.operations.push_back(std::move(*redemption));
        }
    }
    if (!state.pending || event.block.number <= state.pending->decision_block.number) {
        return;
    }
    Operation outcome = state.maturing || !state.position.open
        ? cancelled(*state.pending, state.position, state.maturing ? "Наступил срок погашения PT"
                                                                    : "Позиция закрыта")
        : execution_.execute(source_, event, state.position, *state.pending);
    if (outcome.kind == OperationKind::executed) {
        apply_morpho_trade(state.position, outcome.after, event.morpho_borrow_index);
        state.costs = state.costs + outcome.costs;
        state.position = outcome.after;
    }
    result.operations.push_back(std::move(outcome));
    state.pending.reset();
}

void EventEngine::decide(const Event& event, State& state, EventResult& result) const {
    if (pauses_decisions(state.issue) || !continuity_known_) {
        result.status = EventStatus::paused;
        add_reason(result, issue_reason(state.issue));
        return;
    }
    if (!state.position.open || state.maturing) {
        return;
    }

    if (is_decision_boundary(event.kind)) {
        auto path = quote_sale(source_, event.block, state.position.collateral,
                               execution_.allows_quote_fallback());
        result.exit_quote = std::move(path.quote);
        result.unavailable_leg = path.unavailable;
        if (path.unavailable) {
            add_reason(result, "Нет пригодной котировки: " +
                               std::string(exchange_name(*path.unavailable)));
        }
    }

    const auto risk = evaluate_(state.position, event, result.exit_quote);
    if (event.kind == EventKind::log && (!risk || risk->ltv <= risk->upper)) {
        result.status = EventStatus::deferred;
        add_reason(result, "Сравнение выхода отложено до конца блока");
        return;
    }
    if (!risk) {
        result.status = EventStatus::paused;
        add_reason(result, issue_reason(DataIssue::missing_data));
        return;
    }

    result.decision = choose_action(state.position, *risk, event, result.exit_quote);
    if ((result.decision->action == Action::reduce_leverage ||
         result.decision->action == Action::increase_leverage) && result.decision->debt_amount == 0) {
        if (result.decision->action == Action::reduce_leverage && risk->reduction_infeasible) {
            result.status=EventStatus::reduction_infeasible;
            result.decision->reason="Снижение плеча к цели недостижимо. По котировкам двух обменов ни один объём продажи залога не покрывает нужное погашение и расходы";
            add_reason(result,result.decision->reason);
            return;
        }
        const auto limit = result.decision->action == Action::increase_leverage ? risk->increase_limit_bps : std::nullopt;
        const auto reason = limit ? "Рост долга недоступен: действующая цель выше разрешённого LTV (" +
                                    std::to_string(*limit) + " базисных пунктов)" :
                                    "Ребалансировка отложена: объём, достижимый по котировкам, не определён";
        result.observed_risk = ObservedRisk{risk->ltv,risk->health_factor.value_or(0),risk->upper,
            risk->probability_available ? std::optional<double>{risk->liquidation_probability} : std::nullopt,
            reason};
        result.status=EventStatus::paused;
        add_reason(result, reason);
        result.decision.reset();
        return;
    }
    if (event.issue == DataIssue::none)
        state.last_basis.emplace(event, *result.decision);
    auto execution = execution_.on_decision(event, *result.decision);
    result.recommendation = std::move(execution.recommendation);
    if (execution.order) {
        result.created_order = execution.order;
        state.pending = std::move(execution.order);
    }
}

void EventEngine::roll_back(const Event& event, EventResult& result) {
    const auto ancestor = std::find_if(checkpoints_.rbegin(), checkpoints_.rend(),
                                      [&](const Checkpoint& saved) {
                                          return saved.progress.block.hash == event.common_ancestor;
                                      });
    result.status = EventStatus::rolled_back;
    add_reason(result, issue_reason(DataIssue::reorganization));

    const auto first_orphan = ancestor.base();
    for (auto orphan = first_orphan; orphan != checkpoints_.end(); ++orphan) {
        const auto& saved = *orphan;
        result.invalidated.insert(result.invalidated.end(), saved.progress.sequences.begin(),
                                  saved.progress.sequences.end());
        if (saved.created) {
            result.operations.push_back(unchanged(OperationKind::orphaned_order, saved.created,
                                                  saved.state.position,
                                                  "Приказ сформирован на отброшенной ветви"));
        }
    }
    if (active_) {
        result.invalidated.insert(result.invalidated.end(), active_->sequences.begin(),
                                  active_->sequences.end());
    }

    if (ancestor == checkpoints_.rend()) {
        continuity_known_ = false;
        add_reason(result, "Неизвестен достоверный исходный снимок принятой ветви");
    } else {
        state_ = ancestor->state;
        continuity_known_ = true;
    }
    state_.issue = DataIssue::reorganization;
    active_.reset();
    checkpoints_.erase(first_orphan, checkpoints_.end());
}

EventResult EventEngine::process(const Event& event) {
    if (finished_) {
        throw std::invalid_argument("Поток событий завершён");
    }
    EventResult result;
    result.event = event;
    if (event.issue == DataIssue::stale_oracle_feed) {
        add_reason(result, issue_reason(event.issue));
    }

    if (event.kind == EventKind::reorg) {
        if (finalized_history_)
            throw std::invalid_argument("Реорганизация в финализированной истории блоков");
        roll_back(event, result);
        populate(state_, result);
        return result;
    }
    const bool unverified_oracle = event.kind == EventKind::end_block && event.oracle_price_unverified;
    if (event.kind == EventKind::interrupted || (pauses_decisions(event.issue) && !unverified_oracle)) {
        state_.issue = event.issue == DataIssue::none ? DataIssue::disconnected : event.issue;
        result.status = EventStatus::paused;
        add_reason(result, issue_reason(state_.issue));
        populate(state_, result);
        return result;
    }
    if (!continuity_known_) {
        result.status = EventStatus::paused;
        add_reason(result, "Неизвестен достоверный исходный снимок принятой ветви");
        populate(state_, result);
        return result;
    }

    if (event.block.hash.empty() || (event.kind == EventKind::log) != event.log_index.has_value()) {
        throw std::invalid_argument("Событие не содержит корректного хеша блока или индекса лога");
    }
    const auto known = std::lower_bound(checkpoints_.begin(), checkpoints_.end(), event.block.number,
                                        [](const Checkpoint& saved, std::uint64_t number) {
                                            return saved.progress.block.number < number;
                                        });
    const auto same_height = known != checkpoints_.end() &&
                             known->progress.block.number == event.block.number;
    const bool current_checkpoint = same_height && std::next(known) == checkpoints_.end();
    const bool matching_header = same_height && known->progress.block == event.block;

    if (event.kind == EventKind::recovered) {
        if (!current_checkpoint || !matching_header || active_) {
            result.status = EventStatus::paused;
            add_reason(result, "Актуальность последнего полностью обработанного блока не подтверждена");
            populate(state_, result);
            return result;
        }
        if (state_.issue == DataIssue::none) {
            result.status = EventStatus::duplicate;
            populate(state_, result);
            return result;
        }
        State proposed = state_;
        proposed.issue = DataIssue::none;
        if (event.observed_position) {
            proposed.position = *event.observed_position;
        }
        decide(event, proposed, result);
        populate(proposed, result);
        known->progress.sequences.push_back(event.sequence);
        known->state = proposed;
        if (result.created_order) {
            known->created = result.created_order;
        }
        state_ = std::move(proposed);
        return result;
    }

    // Номер блока и хеш проверяются отдельно от порядка доставки логов.
    if (matching_header || (active_ && active_->block == event.block && event.log_index &&
                            active_->log_indices.contains(*event.log_index))) {
        result.status = EventStatus::duplicate;
        populate(state_, result);
        return result;
    }
    const bool changed_branch = same_height || (active_ && active_->block != event.block);
    const bool missing_block = !active_ && !checkpoints_.empty() &&
        (event.block.number <= checkpoints_.back().progress.block.number ||
         event.block.number - checkpoints_.back().progress.block.number != 1 ||
         event.block.parent_hash != checkpoints_.back().progress.block.hash);
    if (changed_branch || missing_block) {
        state_.issue = changed_branch ? DataIssue::reorganization : DataIssue::missing_data;
        result.status = EventStatus::paused;
        add_reason(result, issue_reason(state_.issue));
        populate(state_, result);
        return result;
    }

    State proposed = state_;
    if (unverified_oracle) {
        result.status = EventStatus::paused;
        add_reason(result, "Расчётная цена оракула на историческом блоке не подтверждена");
        if (proposed.pending && proposed.pending->decision_block.number < event.block.number) {
            result.operations.push_back(cancelled(*proposed.pending, proposed.position,
                "Цена оракула не подтверждена на блоке исполнения приказа"));
            proposed.pending.reset();
        }
    } else {
        apply_market(event, proposed, result);
        if (event.kind == EventKind::end_block) {
            settle(event, proposed, result);
        }
        decide(event, proposed, result);
    }
    populate(proposed, result);

    if (!active_) {
        active_.emplace(BlockProgress{event.block, {}, {}});
    }
    active_->sequences.push_back(event.sequence);
    if (event.log_index) {
        active_->log_indices.insert(*event.log_index);
    }
    if (event.kind == EventKind::end_block) {
        if (finalized_history_) checkpoints_.clear();
        checkpoints_.push_back({std::move(*active_), proposed, result.created_order});
        active_.reset();
    }
    state_ = std::move(proposed);
    return result;
}

void EventEngine::run(const ResultSink& sink, const StopRequested& stop_requested) {
    if (!sink) {
        throw std::invalid_argument("Циклу обработки требуется получатель результатов");
    }
    while (!stop_requested || !stop_requested()) {
        const auto event = source_.next();
        if (stop_requested && stop_requested()) {
            return;
        }
        if (event) {
            sink(process(*event));
        } else {
            if (const auto result = finish()) {
                sink(*result);
            }
            return;
        }
    }
}

std::optional<EventResult> EventEngine::finish() {
    if (finished_ || !state_.pending) {
        finished_ = true;
        return std::nullopt;
    }
    EventResult result;
    result.event.block = state_.pending->decision_block;
    result.event.sequence = state_.pending->origin_sequence;
    result.status = EventStatus::stream_ended;
    result.reason = "Набор закончился до блока исполнения";
    result.operations.push_back(unchanged(OperationKind::unfilled, state_.pending, state_.position,
                                          result.reason));
    populate(state_, result);
    finished_ = true;
    return result;
}

}  // namespace defi_risk
