/// @file
/// @brief FR-DATA-03/06, FR-POS-01/05, FR-RISK-08/11/15. Привязка наблюдений к ветви.
#include "market_history.hpp"
#include "minimum_sale.hpp"
#include "risk_corridor.hpp"
#include "protocol_oracle.hpp"
#include <algorithm>
#include <array>
#include <cmath>
#include <iomanip>
#include <limits>
#include <locale>
#include <sstream>
#include <stdexcept>

namespace defi_risk {
namespace {
const UInt256 kScale("1000000000000000000000000000000000000");
const UInt256 kWad("1000000000000000000");
constexpr std::int64_t kYear = 365 * 86400;

const std::string& field(const DbRow& row, std::size_t i) {
    if (!row.at(i)) throw std::invalid_argument("В наборе отсутствует обязательное поле");
    return *row[i];
}
BlockRef block(const DbRow& row) {
    return {std::stoull(field(row,0)),field(row,1),field(row,2),std::stoll(field(row,3))};
}
double real(const UInt256& x) { return std::stod(x.str()); }
UInt256 quantize(double value, bool round_up = false) {
    if (!std::isfinite(value) || value < 0) throw std::invalid_argument("Некорректный объём операции");
    std::ostringstream buffer;
    buffer.imbue(std::locale::classic());
    buffer << std::fixed << std::setprecision(0) << (round_up ? std::ceil(value) : std::floor(value));
    return UInt256(buffer.str());
}
std::string leg_name(ExchangeLeg leg) {
    constexpr std::array names{"pt_to_base","base_to_usdc","usdc_to_base","base_to_pt","redeem_pt"};
    return names.at(static_cast<std::size_t>(leg));
}
EventKind kind(const std::string& text) {
    static const std::map<std::string,EventKind> kinds{{"log",EventKind::log},
        {"end_block",EventKind::end_block},{"interrupted",EventKind::interrupted},
        {"recovered",EventKind::recovered},{"reorg",EventKind::reorg}};
    if (!kinds.contains(text)) throw std::invalid_argument("Неизвестный вид события " + text);
    return kinds.at(text);
}
DataIssue issue(const std::string& text) {
    static const std::map<std::string,DataIssue> issues{{"none",DataIssue::none},
        {"disconnected",DataIssue::disconnected},{"stale_data",DataIssue::stale_data},
        {"lagging_node",DataIssue::lagging_node},{"node_disagreement",DataIssue::node_disagreement},
        {"reorganization",DataIssue::reorganization},{"stale_oracle_feed",DataIssue::stale_oracle_feed},
        {"missing_data",DataIssue::missing_data}};
    if (!issues.contains(text)) throw std::invalid_argument("Неизвестный статус данных " + text);
    return issues.at(text);
}
}
UInt256 collateral_value(UInt256 collateral, UInt256 oracle) { return collateral * oracle / kScale; }

MarketHistory::MarketHistory(const Dataset& data, const RunSettings& settings) : data_(data) {
    if (data.meta("market") != settings.market)
        throw std::invalid_argument("Рынок " + settings.market + " не найден на блоке " + data.meta("start_block"));
    const auto provenance = data.meta("provenance");
    const bool synthetic = provenance == "synthetic";
    const bool historical_overlay = provenance == "historical_simulated_execution";
    simulated_quotes_ = synthetic || historical_overlay;
    const auto cost_columns = data.query(
        "SELECT name FROM pragma_table_info('quotes') WHERE name IN ('pool_fee_usdc','slippage_usdc')");
    if (cost_columns.size() == 1)
        throw std::invalid_argument("Для расходов котировки нужны комиссия и проскальзывание");
    has_quote_costs_ = cost_columns.size() == 2;
    const auto oracle_kind = data.meta("oracle_kind");
    meta_twap_ = oracle_kind == "meta_pendle_twap";
    twap_ = oracle_kind == "pendle_pt_to_asset_twap" || meta_twap_;
    has_liquidity_ = !data.query("SELECT 1 FROM sqlite_master WHERE type='table' AND name='morpho_liquidity'").empty();
    if (meta_twap_ && data.query("SELECT 1 FROM sqlite_master WHERE type='table' AND name='morpho_meta_twap'").empty())
        throw std::invalid_argument("Для MetaOracle нет данных о резервном и действующем источниках");
    if (!(synthetic && oracle_kind == "synthetic-linear") && !twap_)
        throw std::invalid_argument("Неподдерживаемый компонент оракула " + data.meta("oracle_address"));
    if (!twap_ && !settings.has_depeg) throw std::invalid_argument("depeg: обязателен для линейного Morpho");
    indexed_morpho_ = !data.query(
        "SELECT name FROM sqlite_master WHERE type='table' AND name='morpho_borrow_state'").empty();
    if (historical_overlay && !indexed_morpho_)
        throw std::invalid_argument("Исторический сценарий требует рыночные индексы Morpho");
    maturity_ = std::stoll(data.meta("maturity"));
    twap_config_ = settings.twap_config();
    if (twap_) {
        const auto days = std::stoll(data.meta("calibration_days"));
        if (days!=1 && days!=3 && days!=7 && days!=14) throw std::invalid_argument("calibration_days: 1, 3, 7 или 14");
        window_seconds_ = days * 86400;
    }
    const std::string query = "SELECT b.number,b.hash,b.parent,b.timestamp,d.sequence,d.kind,d.log_index,"
        "d.issue,d.ancestor,l.accrued,l.liquidated,l.seized FROM delivery d JOIN blocks b ON b.hash=d.hash "
        "LEFT JOIN logs l ON l.hash=d.hash AND l.log_index=d.log_index ";
    auto order = data.meta("order");
    delivery_order_ = order == "delivery";
    if (order != "delivery" && order != "historical") throw std::invalid_argument("Неизвестный порядок входных событий");
    if (!delivery_order_) {
        std::string identities = "SELECT number,hash FROM blocks";
        if (!data.query("SELECT 1 FROM sqlite_master WHERE type='table' AND name='rate_trades'").empty())
            identities += " UNION ALL SELECT number,hash FROM rate_trades";
        const auto conflicts = data.query(("SELECT number FROM (" + identities +
            ") GROUP BY number HAVING MIN(hash) != MAX(hash) LIMIT 1").c_str());
        if (!conflicts.empty())
            throw std::invalid_argument("Противоречивые хеши исторического блока " + field(conflicts.front(),0));
        if (!data.query("SELECT 1 FROM blocks b JOIN blocks p ON p.number=b.number-1 "
                        "WHERE b.parent != p.hash LIMIT 1").empty())
            throw std::invalid_argument("Родитель исторического блока не соответствует предыдущему блоку");
    }
    records_ = data.query((query + (order == "delivery" ? "ORDER BY d.sequence" :
        "ORDER BY b.number,(d.kind='end_block'),d.log_index,d.sequence")).c_str());
    if (records_.empty()) throw std::invalid_argument("В наборе нет событий");
}
BlockRef MarketHistory::start() const { return block(records_.front()); }
std::int64_t MarketHistory::maturity() const { return maturity_; }
std::optional<MarketObservation> MarketHistory::observation(const BlockRef& ref) const {
    const auto rows = data_.query("SELECT oracle,base_price,discount_wad,lltv_wad,debt_rate,stress_rate,"
        "switch_seconds,pt_yield,borrow_apr,rebalance_cost,gas,fee,slippage,redemption_num,redemption_den "
        "FROM observations WHERE hash=?", {ref.hash});
    if (rows.empty()) return {};
    const auto& row = rows.front();
    auto u = [&](int i){ return UInt256(field(row,i)); };
    auto d = [&](int i){ return finite_number(field(row,i),"наблюдение блока"); };
    MarketObservation o{u(0),u(1),u(2),u(3),d(4),d(5),d(6),d(7),d(8),u(9),
                        {u(11),u(10),u(12)},u(13),u(14)};
    if (twap_) {
        auto rows = data_.query("SELECT cumulative_before,cumulative_now,duration,sy_index,py_index,cached,scale "
                                "FROM pendle_twap WHERE hash=?", {ref.hash});
        if (rows.size() != 1 || ref.timestamp < 0 || maturity_ < 0 || o.oracle == 0 || o.redemption_den == 0)
            return {};
        const auto& t=rows[0];
        if (field(t,5) != "0" && field(t,5) != "1") return {};
        const auto duration=std::stoull(field(t,2));
        if (!duration || duration>std::numeric_limits<std::uint32_t>::max()) return {};
        PendleTwap state{UInt256(field(t,0)),UInt256(field(t,1)),static_cast<std::uint32_t>(duration),
            static_cast<std::uint64_t>(ref.timestamp),static_cast<std::uint64_t>(maturity_),
            UInt256(field(t,3)),UInt256(field(t,4)),field(t,5)=="1"};
        const auto pt = pendle_pt_to_asset(state);
        const UInt256 scale(field(t,6));
        if (meta_twap_) {
            const auto meta = data_.query(
                "SELECT backup_numerator,backup_denominator,backup_price,active,switch_at FROM morpho_meta_twap "
                "WHERE hash=? AND (switch_at IS NULL OR (typeof(switch_at)='integer' AND switch_at>0))", {ref.hash});
            if (meta.size() != 1) return {};
            const auto& m = meta.front();
            const auto& active = field(m,3);
            const UInt256 backup(field(m,2));
            if ((active != "primary" && active != "backup") ||
                !matches_meta_twap_price(pt, scale, UInt256(field(m,0)), UInt256(field(m,1)), backup,
                                         active == "primary", o.oracle)) return {};
            if (m.at(4)) {
                o.reserve_price = backup;
                o.switch_at = std::stoll(*m.at(4));
            }
        } else if (pt * scale != o.oracle) return {};
        return o;
    }
    if (ref.timestamp < 0 || maturity_ < 0 || o.oracle == 0 || o.redemption_den == 0 ||
        linear_discount_price(ref.timestamp, maturity_, o.discount_wad, o.base_price, kWad) != o.oracle)
        return {};
    // Таблица присутствует в записях рынка с мета-оракулом. Источник сохраняет его таймер.
    if (!data_.query("SELECT name FROM sqlite_master WHERE type='table' AND name='oracle_switch'").empty()) {
        auto timer = data_.query("SELECT reserve_price,switch_at FROM oracle_switch WHERE hash=?", {ref.hash});
        if (!timer.empty()) {
            o.reserve_price = UInt256(field(timer[0],0));
            o.switch_at = std::stoll(field(timer[0],1));
        }
    }
    return o;
}
bool MarketHistory::uses_twap() const { return twap_; }

std::optional<UInt256> MarketHistory::available_borrow(const BlockRef& ref) const {
    if (!has_liquidity_) return {};
    const auto rows = data_.query("SELECT available_usdc FROM morpho_liquidity WHERE hash=?", {ref.hash});
    if (rows.size() != 1) throw std::invalid_argument("Нет доступной ликвидности на блоке " + std::to_string(ref.number));
    return UInt256(field(rows.front(),0));
}

std::optional<MorphoBorrowIndex> MarketHistory::borrow_index(const BlockRef& ref) const {
    if (!indexed_morpho_) return {};
    const auto rows = data_.query(
        "SELECT m.total_borrow_assets,m.total_borrow_shares,m.borrow_rate_wad,m.last_update "
        "FROM morpho_borrow_state m JOIN blocks b ON b.hash=m.hash "
        "WHERE b.hash=? AND b.number=CAST(? AS INTEGER) AND b.timestamp=CAST(? AS INTEGER)",
        {ref.hash, std::to_string(ref.number), std::to_string(ref.timestamp)});
    if (rows.size() != 1 || ref.timestamp < 0)
        throw std::invalid_argument("Нет состояния индекса Morpho на блоке " + std::to_string(ref.number));
    const auto& row = rows.front();
    return morpho_borrow_index({UInt256(field(row,0)), UInt256(field(row,1)), UInt256(field(row,2)),
                                std::stoull(field(row,3)), static_cast<std::uint64_t>(ref.timestamp)});
}

std::vector<RateTrade> MarketHistory::rates_at(const BlockRef& ref,std::int64_t since) const {
    // Фиксированная история имеет одну каноническую ветвь. При повторе потока
    // после реорганизации набор хранит также логи отброшенных блоков.
    const std::string source=delivery_order_ ?
        "WITH RECURSIVE chain(number,hash,parent) AS ("
        "SELECT number,hash,parent FROM blocks WHERE hash=?1 UNION ALL "
        "SELECT b.number,b.hash,b.parent FROM blocks b JOIN chain c ON c.parent=b.hash AND b.number=c.number-1),"
        "available AS (SELECT r.* FROM rate_trades r JOIN chain c ON c.hash=r.hash AND c.number=r.number) " :
        "WITH available AS (SELECT * FROM rate_trades WHERE number<=CAST(?1 AS INTEGER)) ";
    auto query=source+"SELECT timestamp,rate_wad FROM available WHERE timestamp<=CAST(?2 AS INTEGER) AND "
        "(timestamp>=CAST(?3 AS INTEGER) OR timestamp=(SELECT MAX(timestamp) FROM available "
        "WHERE timestamp<CAST(?3 AS INTEGER))) ORDER BY number,log_index";
    auto rows=data_.query(query.c_str(),{delivery_order_?ref.hash:std::to_string(ref.number),
                                        std::to_string(ref.timestamp),std::to_string(since)});
    std::vector<RateTrade> trades;
    for (const auto& r:rows) trades.push_back({std::stoll(field(r,0)),real(UInt256(field(r,1)))/1e18});
    return trades;
}

std::optional<MarketForecast> MarketHistory::forecast(const Position& p,const Event& e,const MarketObservation& o) {
    if (!twap_) return {};
    const bool trade=!data_.query("SELECT 1 FROM rate_trades WHERE hash=? LIMIT 1", {e.block.hash}).empty();
    // Даже при одинаковой высоте новый хеш не наследует кеш покинутой ветви.
    const bool changed_branch = !forecast_block_.empty() && frontier_hash_ != e.block.hash &&
                                frontier_hash_ != e.block.parent_hash;
    if (!last_forecast_ || changed_branch || twap_forecast_due(e.block.timestamp,forecast_at_,trade)) {
        const auto since=e.block.timestamp-window_seconds_;
        auto trades=rates_at(e.block,since);
        if (trades.empty() || trades.front().timestamp>since) return {};
        const auto seconds=data_.query("SELECT duration FROM pendle_twap WHERE hash=?",{e.block.hash});
        if (seconds.empty()) return {};
        TwapRiskInput inputs{trades,e.block.timestamp,maturity_,std::stoll(field(seconds[0],0)),real(o.lltv_wad)/1e18};
        auto model=calibrate_twap_jumps(trades,since,e.block.timestamp);
        // FNV-1a над хешем блока стабилен между процессами и не зависит от std::hash.
        std::uint64_t event_key=14695981039346656037ULL;
        for (unsigned char c:e.block.hash) event_key=(event_key^c)*1099511628211ULL;
        last_forecast_=estimate_twap_risk(inputs,model,twap_config_,event_key);
        forecast_at_=e.block.timestamp;
        forecast_block_=e.block.hash;
    }
    frontier_hash_=e.block.hash;
    const auto value=collateral_value(p.collateral,o.oracle);
    if (value==0) return {};
    return MarketForecast{last_forecast_->upper_ltv,last_forecast_->liquidation_probability(real(p.debt)/real(value))};
}

std::optional<Event> MarketHistory::next() {
    if (cursor_ == records_.size()) return {};
    const auto& r = records_[cursor_++];
    Event e;
    e.block = block(r); e.sequence = std::stoull(field(r,4)); e.kind = kind(field(r,5));
    if (r.at(6)) e.log_index = std::stoull(*r[6]);
    e.issue = issue(field(r,7)); e.common_ancestor = field(r,8);
    if (e.kind == EventKind::log) {
        e.accrued_debt = UInt256(field(r,9)); e.liquidated_debt = UInt256(field(r,10));
        e.seized_collateral = UInt256(field(r,11));
    } else if (e.kind == EventKind::end_block || e.kind == EventKind::recovered) {
        if (auto o = observation(e.block)) {
            e.costs = o->costs;
            e.observed_oracle_price = o->oracle;
            e.morpho_lltv_wad = o->lltv_wad;
            e.morpho_borrow_index = borrow_index(e.block);
        }
        else if (e.issue == DataIssue::none) {
            e.issue = DataIssue::missing_data;
            e.oracle_price_unverified = !delivery_order_ && e.kind == EventKind::end_block;
        }
    }
    e.matured = e.block.timestamp >= maturity_;
    return e;
}
QuoteResponse MarketHistory::quote(const QuoteRequest& req) {
    const auto leg = leg_name(req.leg);
    const std::string columns = has_quote_costs_ ? ",pool_fee_usdc,slippage_usdc" : "";
    const auto sql = "SELECT amount_out,oracle_out,missing" + columns +
        " FROM quotes WHERE hash=? AND leg=? AND amount_in=?";
    const auto stored = data_.query(sql.c_str(), {req.block.hash,leg,req.amount_in.str()});
    if (!stored.empty()) {
        const auto& r = stored.front();
        QuoteResponse q;
        if (r[0]) q.amount_out = UInt256(*r[0]);
        if (r[1]) q.oracle_amount_out = UInt256(*r[1]);
        q.pool_missing = field(r,2) == "1";
        if (has_quote_costs_ && (r[3] || r[4])) {
            if (!q.amount_out || q.pool_missing)
                throw std::invalid_argument("Расходы пула требуют подтверждённую котировку");
            q.included_costs = {UInt256(field(r,3)), {}, UInt256(field(r,4))};
        }
        return q;
    }
    if (simulated_quotes_) {
        auto r = data_.query("SELECT num,den FROM synthetic_quotes WHERE hash=? AND leg=?", {req.block.hash,leg});
        if (!r.empty()) return {req.amount_in * UInt256(field(r[0],0)) / UInt256(field(r[0],1)),{},false};
    }
    return {};
}
std::optional<HistoricalQuote> MarketHistory::previous_quote(const QuoteRequest& req) {
    // Только родительская цепочка, даже когда в записи сохранены обе ветви.
    auto hash = req.block.parent_hash;
    std::uint64_t ceiling = req.block.number;
    while (!hash.empty()) {
        auto rows = data_.query("SELECT number,hash,parent,timestamp FROM blocks WHERE hash=?", {hash});
        if (rows.empty()) break;
        const auto prior = block(rows[0]);
        if (prior.number >= ceiling) throw std::invalid_argument("Ошибочная связь блоков в наборе");
        auto q = quote({prior,req.leg,req.amount_in});
        if (q.amount_out && q.oracle_amount_out) return HistoricalQuote{prior,*q.amount_out,*q.oracle_amount_out};
        hash = prior.parent_hash; ceiling = prior.number;
    }
    return {};
}

Position open_position(EventSource& source, const BlockRef& ref, const MarketObservation& o,
                       const RunSettings& s, Costs* opening_costs) {
    const auto fixed = o.costs.protocol_fee + o.costs.gas;
    if (fixed >= s.capital) throw std::invalid_argument("capital: недостаточно для оплаты открытия");
    const auto invest = s.capital - fixed;
    Costs quoted_costs;
    auto buy = [&](const UInt256& debt) {
        const auto base = source.quote({ref,ExchangeLeg::usdc_to_base,invest+debt});
        if (!base.amount_out) throw std::invalid_argument("Открытие: отсутствует котировка на полный объём");
        const auto pt = source.quote({ref,ExchangeLeg::base_to_pt,*base.amount_out});
        if (!pt.amount_out || *pt.amount_out == 0)
            throw std::invalid_argument("Открытие: отсутствует котировка на полный объём");
        quoted_costs = base.included_costs + pt.included_costs;
        return *pt.amount_out;
    };
    UInt256 debt = quantize(real(invest) * s.target / (1-s.target));
    UInt256 pt = buy(debt);
    for (int i = 0; i < 32; ++i) {
        const auto value = collateral_value(pt,o.oracle);
        if (value == 0) throw std::invalid_argument("Открытие: нулевая стоимость залога");
        if (std::abs(real(debt)/real(value)-s.target) <= .001) {
            if (opening_costs) *opening_costs = o.costs + quoted_costs;
            return {pt,debt,0,true};
        }
        debt = quantize(real(value)*s.target);
        pt = buy(debt);
    }
    throw std::invalid_argument("Открытие: целевой LTV недостижим по котировкам");
}

std::optional<RiskAssessment> linear_risk(MarketHistory& market, const RunSettings& settings,
                                         const Position& p, const Event& e, const std::optional<ExitQuote>& q) {
    // Наблюдение конца блока не было доступно при получении лога.
    if (e.kind == EventKind::log) return {};
    auto o = market.observation(e.block);
    if (!o) return {};
    auto forecast=market.forecast(p,e,*o);
    if (market.uses_twap() && !forecast) return {};
    return market_risk(market,*o,market.maturity(),settings,p,e,q,forecast);
}

std::optional<RiskAssessment> market_risk(EventSource& market,const MarketObservation& obs,
    std::int64_t maturity,const RunSettings& settings,const Position& p,const Event& e,
    const std::optional<ExitQuote>&,std::optional<MarketForecast> forecast,
    std::optional<double> linear_upper) {
    const auto* o = &obs;
    const auto value = collateral_value(p.collateral,o->oracle);
    if (value == 0) return {};
    const double v = real(value), debt = real(p.debt);
    RiskAssessment r;
    r.ltv = debt / v; r.target = settings.target;
    const auto threshold = real(o->lltv_wad) / 1e18;
    if (threshold <= 0 || threshold >= 1) return {};
    if (debt > 0) {
        r.health_factor = threshold / r.ltv;
        r.debt_growth_to_liquidation = *r.health_factor - 1;
    }
    r.price_drop_to_liquidation = 1 - r.ltv / threshold;
    r.probability_available = forecast.has_value();
    if (forecast) {
        r.upper = forecast->upper_ltv;
        r.liquidation_probability = forecast->liquidation_probability;
    } else if (linear_upper) {
        r.upper = *linear_upper;
    } else {
        r.upper = linear_upper_ltv(threshold,settings.depeg,borrow_growth(o->stress_rate,o->switch_seconds));
    }
    const double equity = v + real(p.cash) - debt;
    r.lower = equity > 0 ? lower_ltv(r.target,equity,real(o->rebalance_cost),o->pt_yield,o->borrow_apr,.25) : 0;
    const auto target = std::min(r.target,r.upper);
    auto constraint_price = o->oracle;
    if (o->reserve_price && o->switch_at) {
        const auto reserve_value = collateral_value(p.collateral,*o->reserve_price);
        if (reserve_value == 0) return {};
        r.reserve_ltv = debt / real(reserve_value);
        r.switch_seconds_left = std::max<std::int64_t>(0,*o->switch_at-e.block.timestamp);
        constraint_price = std::min(constraint_price,*o->reserve_price);
    }
    if ((r.ltv > r.upper || r.reserve_ltv.value_or(0) > r.upper) && target < 1) {
        const UInt256 fixed = o->costs.gas + o->costs.protocol_fee;
        const auto target_wad=quantize(target*1e18);
        auto repay_needed = [&](UInt256 sold) {
            auto value_after = collateral_value(p.collateral-sold,constraint_price);
            auto limit = value_after * target_wad / kWad;
            return limit < p.debt ? p.debt - limit : UInt256{};
        };
        if (market.supports_sale_batch()) {
            const auto sold = minimum_sale(market, e.block, p.collateral, p.cash, fixed, repay_needed,
                                           &r.reduction_infeasible);
            if (sold) {
                r.reduce_collateral = *sold;
                r.reduce_debt = repay_needed(*sold);
            }
        } else {
            auto proceeds_for = [&](UInt256 sold) -> std::optional<UInt256> {
                if (sold == 0)
                    return UInt256{};
                auto base = market.quote({e.block, ExchangeLeg::pt_to_base, sold}).amount_out;
                if (!base)
                    return {};
                return market.quote({e.block, ExchangeLeg::base_to_usdc, *base}).amount_out;
            };
            // Оба обмена монотонны по входу. Продажа всего залога может быть убыточна,
            // даже когда меньшая продажа достигает цели. Выручку и остаток долга
            // сравниваем отдельно: избыток выручки над долгом сам по себе немонотонен.
            UInt256 sold{};
            auto proceeds = proceeds_for(sold);
            while (proceeds) {
                const auto repay = repay_needed(sold);
                if (*proceeds + p.cash >= repay + fixed) {
                    r.reduce_collateral = sold;
                    r.reduce_debt = repay;
                    break;
                }
                const auto need = repay + fixed - p.cash;
                auto maximum = proceeds_for(p.collateral);
                if (!maximum || *maximum < need)
                    break;
                UInt256 low = sold + 1, high = p.collateral;
                bool missing = false;
                while (low < high) {
                    auto mid = low + (high - low) / 2;
                    auto out = proceeds_for(mid);
                    if (!out) {
                        missing = true;
                        break;
                    }
                    if (*out >= need)
                        high = mid;
                    else
                        low = mid + 1;
                }
                if (missing)
                    break;
                // Для меньшего объёма выручки недостаточно даже для прежней суммы
                // погашения, а требуемое погашение с продажей залога только растёт.
                sold = low;
                proceeds = proceeds_for(sold);
            }
        }
    } else if (r.ltv < r.lower && target > r.ltv)
        r.increase_debt = quantize((target*v-debt)/(1-target));
    auto redeem = p.collateral * o->redemption_num / o->redemption_den;
    auto proceeds = market.quote({e.block,ExchangeLeg::base_to_usdc,redeem}).amount_out;
    auto grown = quantize(debt * borrow_growth(o->debt_rate,
        std::max<std::int64_t>(0,maturity-e.block.timestamp)),true);
    auto due = grown + o->costs.gas + o->costs.protocol_fee;
    if (proceeds) r.hold_usdc.emplace(p.cash + *proceeds, due);
    return r;
}
}
