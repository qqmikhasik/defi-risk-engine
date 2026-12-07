/// @file
/// @brief FR-POS-12, FR-POS-06, FR-MODE-08. Считывает Aave и восстанавливает подтверждённые события.
#include "aave_run.hpp"
#include "checkpoint_journal.hpp"
#include "run_backtest.hpp"
#include "run_journal.hpp"

#include <algorithm>
#include <cmath>
#include <iostream>
#include <limits>
#include <map>
#include <memory>
#include <stdexcept>

namespace defi_risk {
namespace {

const UInt256 kWad("1000000000000000000");

UInt256 ceil_div(const UInt256& a, const UInt256& b) {
    return a / b + UInt256(a % b != 0);
}

UInt256 value_usdc(const AavePoint& o, const UInt256& collateral) {
    return collateral * o.pt_price * o.debt_unit / (o.pt_unit * o.usdc_price);
}

class AaveQuotes final : public EventSource {
public:
    AaveQuotes(const std::map<std::uint64_t, AavePoint>& canonical, bool finalized)
        : canonical_(canonical), finalized_(finalized) {}
    const AavePoint* current{};
    std::function<QuoteResponse(const QuoteRequest&)> rpc_quote;
    std::optional<Event> next() override {
        return {};
    }
    QuoteResponse quote(const QuoteRequest& request) override {
        if (!current || current->block != request.block || !current->trading)
            return {};
        auto response = rpc_quote ? rpc_quote(request) : fixed_quote(*current, request);
        if (rpc_quote && response.amount_out && response.oracle_amount_out &&
            *response.oracle_amount_out != 0) {
            auto& target = finalized_ ? current_block_quotes_ : confirmed_[request.block.hash];
            target.insert_or_assign(
                {request.leg, request.amount_in},
                HistoricalQuote{request.block, *response.amount_out, *response.oracle_amount_out});
        }
        return response;
    }
    std::optional<HistoricalQuote> previous_quote(const QuoteRequest& request) override {
        if (finalized_) {
            auto found = last_finalized_.find({request.leg, request.amount_in});
            if (found != last_finalized_.end() && found->second.block.number < request.block.number)
                return found->second;
            return {};
        }
        auto hash = request.block.parent_hash;
        auto prior = canonical_.lower_bound(request.block.number);
        while (prior != canonical_.begin()) {
            const auto& row = (--prior)->second;
            if (row.block.hash != hash)
                break;
            if (rpc_quote) {
                const auto block = confirmed_.find(hash);
                if (block != confirmed_.end()) {
                    const auto quote = block->second.find({request.leg, request.amount_in});
                    if (quote != block->second.end())
                        return quote->second;
                }
            } else {
                auto quote = fixed_quote(row, request);
                if (quote.amount_out && quote.oracle_amount_out)
                    return HistoricalQuote{row.block, *quote.amount_out, *quote.oracle_amount_out};
            }
            hash = row.block.parent_hash;
        }
        return {};
    }
    // Для каждой ноги и точного объёма достаточно последней проверенной котировки.
    // Данные текущего блока разрешены для скидки только при обработке следующего.
    void accept_finalized_block() {
        for (auto& [volume, quote] : current_block_quotes_)
            last_finalized_.insert_or_assign(volume, std::move(quote));
        current_block_quotes_.clear();
    }

private:
    const std::map<std::uint64_t, AavePoint>& canonical_;
    using Volumes = std::map<std::pair<ExchangeLeg, UInt256>, HistoricalQuote>;
    bool finalized_;
    Volumes current_block_quotes_, last_finalized_;
    std::map<std::string, Volumes> confirmed_;
    static QuoteResponse fixed_quote(const AavePoint& row, const QuoteRequest& request) {
        if (!row.trading)
            return {};
        const AaveQuote* rate{};
        for (const auto& q : row.trading->quotes) {
            if (q.leg != request.leg)
                continue;
            if (q.synthetic_rate)
                rate = &q;
            else if (q.amount_in == request.amount_in)
                return {q.pool_missing ? std::nullopt : std::optional{q.amount_out}, q.oracle_amount_out,
                        q.pool_missing};
        }
        if (rate)
            return {request.amount_in * rate->amount_out / rate->amount_in, {}, false};
        return {};
    }
};

bool revision_seven(const AavePoint& o) {
    return o.revision == 7 && o.implementation == "0x9aeb8aaa1ca38634aa8c0c8933e7fb4d61091327";
}
// Величины до ликвидации в базовых единицах Aave (USD, 8 знаков).
void virtual_health(AavePoint& o, const Position& p) {
    o.collateral = p.collateral;
    o.debt = p.debt;
    o.collateral_base = p.collateral * o.pt_price / o.pt_unit;
    const auto debt_value = p.debt * o.usdc_price;
    const bool older_rounding = revision_seven(o);
    o.debt_base = older_rounding ? debt_value / o.debt_unit : ceil_div(debt_value, o.debt_unit);
    if (o.debt_base == 0) {
        o.hf_wad = UInt256("115792089237316195423570985008687907853269984665640564039457584007913129639935");
        return;
    }
    const auto weighted = o.collateral_base * o.lt_bps;
    if (older_rounding) {
        // GenericLogic rev.7: percentMul сначала округляет пороговую стоимость, затем wadDiv делит на долг.
        const auto threshold_value = (weighted + 5000) / 10000;
        o.hf_wad = (threshold_value * kWad + o.debt_base / 2) / o.debt_base;
    } else {
        o.hf_wad = (weighted * kWad + o.debt_base / 2) / o.debt_base / 10000;
    }
}

void apply_liquidation(Event& event, const AavePoint& o) {
    if (o.debt == 0 || o.hf_wad >= kWad)
        return;
    if (!o.known) {
        event.liquidated_debt = o.debt;
        event.seized_collateral = o.collateral;
        event.fully_liquidated = true;
        return;
    }
    auto amounts = [&](const UInt256& payment) {
        auto seized = o.usdc_price * payment * o.pt_unit / (o.pt_price * o.debt_unit) * o.bonus_bps / 10000;
        if (seized <= o.collateral)
            return std::pair{payment, seized};
        auto value = o.pt_price * o.collateral * o.debt_unit / (o.usdc_price * o.pt_unit);
        return std::pair{ceil_div(value * 10000, o.bonus_bps), o.collateral};
    };
    UInt256 limit = o.debt;
    if (o.hf_wad > UInt256("950000000000000000") &&
        std::min(o.collateral_base, o.debt_base) >= UInt256(200000000000ULL)) {
        auto half = (o.debt_base * 5000 + 5000) / 10000;
        limit = std::min(limit, half * o.debt_unit / o.usdc_price);
    }
    auto legal = [&](const UInt256& pay) {
        const auto [repaid, seized] = amounts(pay);
        return repaid == o.debt || seized == o.collateral ||
               (ceil_div((o.debt - repaid) * o.usdc_price, o.debt_unit) >= UInt256(100000000000ULL) &&
                (o.collateral - seized) * o.pt_price / o.pt_unit >= UInt256(100000000000ULL));
    };
    if (!legal(limit)) {
        UInt256 lo, hi = limit;
        while (lo < hi) {
            auto mid = lo + (hi - lo + 1) / 2;
            if (legal(mid))
                lo = mid;
            else
                hi = mid - 1;
        }
        limit = lo;
    }
    const auto [repaid, seized] = amounts(limit);
    event.liquidated_debt = repaid;
    event.seized_collateral = seized;
    event.fully_liquidated = repaid == o.debt || seized == o.collateral;
}

} // namespace

bool is_aave_market(const std::string& market) {
    return market.starts_with("aave-v3:");
}

int run_aave_points(const RunSettings& s, const std::string& version, const std::string& digest,
                    const std::function<std::optional<AavePoint>()>& next, const std::string& provenance,
                    const std::function<QuoteResponse(const QuoteRequest&)>& rpc_quote,
                    bool finalized_history) {
    auto observation = next();
    if (!observation) {
        if (stop_requested())
            return 0;
        throw std::invalid_argument("Нет начального состояния позиции Aave");
    }
    std::map<std::uint64_t, AavePoint> canonical;
    AaveQuotes quotes(canonical, finalized_history);
    quotes.rpc_quote = rpc_quote;
    Costs opening_costs;
    std::unique_ptr<Execution> execution;
    if (s.mode == "live")
        execution = std::make_unique<RecommendationExecution>("Aave v3");
    else
        execution = std::make_unique<SimulatedExecution>();
    const bool live = s.mode == "live";
    quotes.current = &*observation;
    Position initial{observation->collateral, observation->debt, 0,
                     observation->collateral != 0 || observation->debt != 0};
    if (!live) {
        if (observation->maturity <= observation->block.timestamp)
            throw std::invalid_argument("Открытие Aave: отсутствует будущий срок погашения PT");
        if (!observation->trading || !observation->upper_wad)
            throw std::invalid_argument(
                "Открытие Aave: нужны индексы, граница риска, котировки и расходы на этом блоке");
        const auto limit = observation->trading->opening_ltv_bps;
        if (limit && (*limit == 0 || s.target > *limit / 10000.0))
            throw std::invalid_argument("Целевой LTV превышает доступный предел открытия резерва Aave");
        initial = open_position(quotes, observation->block, observation->trading->market, s, &opening_costs);
        if (limit && initial.debt * 10000 > value_usdc(*observation, initial.collateral) * *limit)
            throw std::invalid_argument("Котировка открытия превышает доступный LTV Aave");
    }
    EventEngine engine(
        quotes, *execution,
        [&](const Position& p, const Event& e, const std::optional<ExitQuote>& q) {
            if (e.kind == EventKind::log)
                return std::optional<RiskAssessment>{};
            const auto& o = *quotes.current;
            if (!o.trading || !o.trading->has_pt_yield || !o.upper_wad || o.maturity == 0)
                return std::optional<RiskAssessment>{};
            const double upper = finite_number(o.upper_wad->str(), "граница Aave") / 1e18;
            auto risk = market_risk(quotes, o.trading->market, o.maturity, s, p, e, q, {}, upper);
            const auto limit = o.trading->opening_ltv_bps;
            if (risk && risk->increase_debt && limit && std::min(s.target, upper) > *limit / 10000.0) {
                risk->increase_debt.reset();
                risk->increase_limit_bps = limit;
            }
            return risk;
        },
        initial, std::nullopt, finalized_history);
    JournalContext context;
    context.start_block = observation->block;
    context.dataset_version = version;
    context.dataset_sha256 = digest == "-" ? "" : digest;
    context.provenance = digest == "-" ? "ethereum_rpc" : provenance;
    if (provenance == "synthetic_aave")
        context.network = "synthetic";
    if (!live)
        context.opening_costs = opening_costs;
    context.initial_oracle_value_of_collateral = value_usdc(*observation, initial.collateral);
    context.initial_position = initial;
    RunJournal journal(s, context, true);
    ConsoleOutput console(std::cout, s);
    console.legend();
    if (observation->rate_wad)
        std::cout << "Фактор риска: изменение ставки дисконта Aave.\n";
    std::uint64_t sequence = 0;
    std::optional<AavePoint> previous;
    // Между сделками обе суммы считаются от одного исходного индекса без накопления округлений.
    struct AccrualBase {
        Position balances;
        UInt256 debt_index, supply_index;
    };
    AccrualBase base{initial, 1, 1};
    if (!live)
        base = {initial, observation->trading->borrow_index, observation->trading->supply_index};
    std::map<std::uint64_t, AccrualBase> accrual_history;
    // Принятый снимок входит в запись и должен дать тот же результат при автономном повторе.
    // Останавливаем получение следующего снимка на границе между событиями.
    while (observation) {
        auto& o = *observation;
        Event event;
        event.kind = o.kind;
        event.block = o.block;
        if (o.kind != EventKind::end_block) {
            event.sequence = ++sequence;
            auto saved = canonical.find(o.block.number);
            if (saved == canonical.end() || saved->second.block.hash != o.block.hash)
                throw std::invalid_argument("Неизвестный опорный блок сообщения транспорта Aave");
            event.block = saved->second.block;
            quotes.current = &saved->second;
            if (o.kind == EventKind::reorg) {
                event.common_ancestor = event.block.hash;
                previous = saved->second;
                canonical.erase(std::next(saved), canonical.end());
                if (!live) {
                    auto anchor = accrual_history.find(o.block.number);
                    base = anchor->second;
                    accrual_history.erase(std::next(anchor), accrual_history.end());
                }
            } else if (o.kind == EventKind::interrupted) {
                event.issue = DataIssue::disconnected;
            }
            auto control = engine.process(event);
            const bool restored = journal.restoring();
            journal.append(control, value_usdc(saved->second, control.position.collateral));
            if (!restored)
                console.append(control);
            if (stop_requested())
                break;
            observation = next();
            continue;
        }
        if (o.stale_oracle_feed)
            event.issue = DataIssue::stale_oracle_feed;
        quotes.current = &o;
        // Виртуальная позиция открыта по состоянию конца стартового блока.
        // Его логи предшествуют открытию. Первый расчёт использует сам end_block.
        if (!live && o.block.hash == context.start_block.hash)
            o.logs.clear();
        for (const auto& log : o.logs) {
            Event entry;
            entry.kind = EventKind::log;
            entry.sequence = ++sequence;
            entry.block = o.block;
            entry.log_index = log.index;
            entry.log_address = log.address;
            entry.log_topic = log.topic;
            const auto result = engine.process(entry);
            const bool restored = journal.restoring();
            journal.append(result);
            if (!restored)
                console.append(result);
        }
        event.sequence = ++sequence;
        if (o.trading)
            event.costs = o.trading->market.costs;
        if (live)
            event.observed_position = Position{o.collateral, o.debt, 0, o.collateral != 0 || o.debt != 0};
        else if (engine.position().open) {
            if (!o.trading)
                throw std::invalid_argument("Отсутствуют индексы или данные операций Aave");
            if (previous && previous->trading &&
                (o.trading->borrow_index < previous->trading->borrow_index ||
                 o.trading->supply_index < previous->trading->supply_index))
                throw std::invalid_argument("Индекс Aave убывает в канонической ветви");
            Position accrued = engine.position();
            accrued.debt = ceil_div(base.balances.debt * o.trading->borrow_index, base.debt_index);
            accrued.collateral = base.balances.collateral * o.trading->supply_index / base.supply_index;
            event.accrued_debt = accrued.debt - engine.position().debt;
            event.accrued_collateral = accrued.collateral - engine.position().collateral;
            virtual_health(o, accrued);
            event.matured = o.maturity > 0 && o.block.timestamp >= o.maturity;
            apply_liquidation(event, o);
        }
        auto result = engine.process(event);
        std::vector<std::string> protocol_warnings;
        const auto warn = [&](std::string message) { protocol_warnings.push_back(std::move(message)); };
        if (live && result.position.open && !o.trading && (!previous || previous->trading)) {
            const auto reason = o.maturity > 0 && o.maturity <= o.block.timestamp
                                    ? "срок обращения PT уже завершился"
                                    : "отсутствуют проверенные данные исполнения рынка";
            warn("Рекомендация для " + s.market + " недоступна: " + reason);
        }
        if (previous && (previous->implementation != o.implementation || previous->revision != o.revision))
            warn("Блок " + std::to_string(o.block.number) + ": реализация Aave " + previous->implementation +
                 " (ревизия " + std::to_string(previous->revision) + ") → " + o.implementation +
                 " (ревизия " + std::to_string(o.revision) + ")");
        if (!o.known && (!previous || previous->known || previous->implementation != o.implementation ||
                         previous->revision != o.revision)) {
            const auto identity = o.implementation + " (ревизия " + std::to_string(o.revision) + ")";
            const auto rule = live ? "При HF < 1 выводится предупреждение"
                                   : "При HF < 1 модель предполагает полную ликвидацию";
            if (revision_seven(o))
                warn("Aave " + identity + ". Размер ликвидации этой версии не смоделирован. " + rule);
            else
                warn("Неизвестная реализация Aave " + identity + ". " + rule);
        }
        if (o.action == "warn")
            warn("Предупреждение Aave: HF < 1, риск ликвидации");
        if (!o.known && event.fully_liquidated && !live) {
            for (auto& operation : result.operations)
                if (operation.kind == OperationKind::liquidation)
                    operation.reason += " (модельное допущение)";
            warn("Полная ликвидация Aave (модельное допущение)");
        }
        if (o.discount_updates ||
            (previous && o.rate_wad && previous->rate_wad && previous->rate_wad != o.rate_wad))
            warn("Блок " + std::to_string(o.block.number) +
                 ": изменена ставка дисконта Aave, граница пересчитана");
        if (!live)
            virtual_health(o, result.position);
        ObservedRisk risk;
        const double infinity = std::numeric_limits<double>::infinity();
        risk.ltv = o.debt_base == 0         ? 0.0
                   : o.collateral_base == 0 ? infinity
                                            : finite_number(o.debt_base.str(), "долг Aave") /
                                                  finite_number(o.collateral_base.str(), "залог Aave");
        risk.health_factor = o.debt_base == 0 ? infinity : finite_number(o.hf_wad.str(), "HF Aave") / 1e18;
        if (o.upper_wad)
            risk.upper_ltv = finite_number(o.upper_wad->str(), "граница Aave") / 1e18;
        result.observed_risk = std::move(risk);
        auto metrics = "Aave HF_wad=" + o.hf_wad.str() + " LT_bps=" + o.lt_bps.str() +
                       " collateral_base=" + o.collateral_base.str() + " debt_base=" + o.debt_base.str();
        if (o.debt_base == 0)
            metrics += " LTV=0";
        else if (o.collateral_base == 0)
            metrics += " LTV=inf";
        else
            metrics += " LTV=" + o.debt_base.str() + "/" + o.collateral_base.str();
        if (o.upper_wad)
            metrics += " L_U_wad=" + o.upper_wad->str();
        const bool restored = journal.restoring();
        if (!restored)
            console.append(result);
        for (const auto& message : protocol_warnings) {
            if (!restored) {
                std::cout << '[' << event.block.timestamp << "] Предупреждение на блоке "
                          << event.block.number << ". " << message << ". " << metrics << '\n';
            }
            if (!result.reason.empty())
                result.reason += ". ";
            result.reason += message;
        }
        if (!result.reason.empty())
            result.reason += ". ";
        result.reason += metrics;
        journal.append(result, value_usdc(o, result.position.collateral));
        if (!live) {
            if (std::any_of(result.operations.begin(), result.operations.end(), [](const auto& op) {
                    return op.kind == OperationKind::executed || op.kind == OperationKind::liquidation ||
                           op.kind == OperationKind::redemption;
                }))
                base = {result.position, o.trading->borrow_index, o.trading->supply_index};
            if (!finalized_history)
                accrual_history.insert_or_assign(o.block.number, base);
        }
        if (finalized_history)
            quotes.accept_finalized_block();
        else
            canonical.insert_or_assign(o.block.number, o);
        previous = o;
        if (stop_requested() || (!live && !engine.position().open))
            break;
        observation = next();
    }
    if (auto tail = engine.finish()) {
        const bool restored = journal.restoring();
        journal.append(*tail);
        if (!restored)
            console.append(*tail);
    }
    const auto report = journal.finish();
    console.finish(report, engine.position());
    write_report(std::cout, report);
    return 0;
}

} // namespace defi_risk
