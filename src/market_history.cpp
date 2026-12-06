/// @file
/// @brief FR-DATA-03/06, FR-POS-05, FR-RISK-08/11/15. Привязка наблюдений к ветви.
#include "market_history.hpp"
#include "risk_corridor.hpp"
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
    synthetic_ = data.meta("provenance") == "synthetic";
    if (!synthetic_ || data.meta("oracle_kind") != "synthetic-linear")
        throw std::invalid_argument("Неподдерживаемый компонент оракула " + data.meta("oracle_address"));
    if (!settings.has_depeg) throw std::invalid_argument("depeg: обязателен для линейного Morpho");
    maturity_ = std::stoll(data.meta("maturity"));
    const std::string query = "SELECT b.number,b.hash,b.parent,b.timestamp,d.sequence,d.kind,d.log_index,"
        "d.issue,d.ancestor,l.accrued,l.liquidated,l.seized FROM delivery d JOIN blocks b ON b.hash=d.hash "
        "LEFT JOIN logs l ON l.hash=d.hash AND l.log_index=d.log_index ";
    auto order = data.meta("order");
    if (order != "delivery" && order != "historical") throw std::invalid_argument("Неизвестный порядок входных событий");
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
    const auto remaining = std::max<std::int64_t>(0, maturity_ - ref.timestamp);
    const auto discount = o.discount_wad * UInt256(remaining) / UInt256(kYear);
    if (discount >= kWad || o.oracle == 0 || o.redemption_den == 0 ||
        o.base_price * (kWad-discount) / kWad != o.oracle) return {};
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
        }
        else if (e.issue == DataIssue::none) e.issue = DataIssue::missing_data;
    }
    e.matured = e.block.timestamp >= maturity_;
    return e;
}
QuoteResponse MarketHistory::quote(const QuoteRequest& req) {
    const auto leg = leg_name(req.leg);
    const auto stored = data_.query("SELECT amount_out,oracle_out,missing FROM quotes "
        "WHERE hash=? AND leg=? AND amount_in=?", {req.block.hash,leg,req.amount_in.str()});
    if (!stored.empty()) {
        const auto& r = stored.front();
        QuoteResponse q;
        if (r[0]) q.amount_out = UInt256(*r[0]);
        if (r[1]) q.oracle_amount_out = UInt256(*r[1]);
        q.pool_missing = field(r,2) == "1";
        return q;
    }
    if (synthetic_) {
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

Position open_position(EventSource& source, const BlockRef& ref, const MarketObservation& o, const RunSettings& s) {
    const auto fixed = o.costs.protocol_fee + o.costs.gas;
    if (fixed >= s.capital) throw std::invalid_argument("capital: недостаточно для оплаты открытия");
    const auto invest = s.capital - fixed;
    auto buy = [&](const UInt256& debt) {
        auto base = source.quote({ref,ExchangeLeg::usdc_to_base,invest+debt}).amount_out;
        auto pt = base ? source.quote({ref,ExchangeLeg::base_to_pt,*base}).amount_out : std::nullopt;
        if (!pt || *pt == 0) throw std::invalid_argument("Открытие: отсутствует котировка на полный объём");
        return *pt;
    };
    UInt256 debt = quantize(real(invest) * s.target / (1-s.target));
    UInt256 pt = buy(debt);
    for (int i = 0; i < 32; ++i) {
        const auto value = collateral_value(pt,o.oracle);
        if (value == 0) throw std::invalid_argument("Открытие: нулевая стоимость залога");
        if (std::abs(real(debt)/real(value)-s.target) <= .001) return {pt,debt,0,true};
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
    return market_risk(market,*o,market.maturity(),settings,p,e,q);
}

std::optional<RiskAssessment> market_risk(EventSource& market,const MarketObservation& obs,
    std::int64_t maturity,const RunSettings& settings,const Position& p,const Event& e,
    const std::optional<ExitQuote>&,std::optional<MarketForecast> forecast) {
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
    } else r.upper = linear_upper_ltv(real(o->lltv_wad)/1e18,settings.depeg,borrow_growth(o->stress_rate,o->switch_seconds));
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
        // Ищем минимальную продажу, при которой выручка и свободные USDC покрывают
        // погашение до цели по остаткам долга и залога. Монотонность нужна для данного пула.
        const UInt256 fixed = o->costs.gas + o->costs.protocol_fee;
        auto amounts = [&](const UInt256& sold) -> std::optional<UInt256> {
            auto new_value = collateral_value(p.collateral-sold,constraint_price);
            auto target_debt = quantize(real(new_value)*target);
            auto repay = target_debt < p.debt ? p.debt-target_debt : UInt256{};
            auto base = market.quote({e.block,ExchangeLeg::pt_to_base,sold}).amount_out;
            auto usdc = base ? market.quote({e.block,ExchangeLeg::base_to_usdc,*base}).amount_out : std::nullopt;
            if (!usdc || *usdc+p.cash < repay+fixed) return {};
            return repay;
        };
        UInt256 low{}, high=p.collateral;
        if (amounts(high)) {
            while (low < high) {
                auto mid = low+(high-low)/2;
                if (amounts(mid)) high=mid; else low=mid+1;
            }
            r.reduce_collateral = low; r.reduce_debt = amounts(low);
        }
    } else if (r.ltv < r.lower && target > r.ltv)
        r.increase_debt = quantize((target*v-debt)/(1-target));
    auto redeem = p.collateral * o->redemption_num / o->redemption_den;
    auto proceeds = market.quote({e.block,ExchangeLeg::base_to_usdc,redeem}).amount_out;
    auto grown = quantize(debt * borrow_growth(o->debt_rate,
        std::max<std::int64_t>(0,maturity-e.block.timestamp)),true);
    auto due = grown + o->costs.gas + o->costs.protocol_fee;
    if (proceeds && *proceeds >= due) r.hold_usdc = *proceeds-due;
    return r;
}
}
