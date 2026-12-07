/// @file
/// @brief FR-POS-12, FR-POS-06, FR-MODE-08. Считывает Aave и восстанавливает подтверждённые события.
#include "aave_run.hpp"
#include "checkpoint_journal.hpp"
#include "run_backtest.hpp"
#include "run_journal.hpp"

#include <cerrno>
#include <charconv>
#include <csignal>
#include <fcntl.h>
#include <iostream>
#include <map>
#include <memory>
#include <algorithm>
#include <cmath>
#include <limits>
#include <poll.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sstream>
#include <stdexcept>
#include <sys/wait.h>
#include <unistd.h>

#ifndef DRE_AAVE_SOURCE_PATH
/// Путь к источнику Aave для сборки без определения CMake.
#define DRE_AAVE_SOURCE_PATH "tools/aave_source.py"
#endif

namespace defi_risk {
namespace {

const UInt256 kPriceScale("1000000000000000000000000000000000000");
const UInt256 kWad("1000000000000000000");

UInt256 read_amount(std::istream& in) {
    std::string text;
    if (!(in >> text)) throw std::invalid_argument("Отсутствует числовое поле Aave");
    return UInt256(text);
}

UInt256 ceil_div(const UInt256& a, const UInt256& b) {
    return a / b + UInt256(a % b != 0);
}

UInt256 value_usdc(const AavePoint& o, const UInt256& collateral) {
    return collateral * o.pt_price * o.debt_unit / (o.pt_unit * o.usdc_price);
}

class AaveQuotes final : public EventSource {
public:
    explicit AaveQuotes(const std::map<std::uint64_t, AavePoint>& canonical) : canonical_(canonical) {}
    const AavePoint* current{};
    std::function<QuoteResponse(const QuoteRequest&)> rpc_quote;
    std::optional<Event> next() override { return {}; }
    QuoteResponse quote(const QuoteRequest& request) override {
        if (!current || current->block != request.block || !current->trading) return {};
        auto response = rpc_quote ? rpc_quote(request) : fixed_quote(*current, request);
        if (rpc_quote && response.amount_out && response.oracle_amount_out && *response.oracle_amount_out != 0) {
            confirmed_[request.block.hash][{request.leg, request.amount_in}] =
                {request.block, *response.amount_out, *response.oracle_amount_out};
        }
        return response;
    }
    std::optional<HistoricalQuote> previous_quote(const QuoteRequest& request) override {
        auto hash = request.block.parent_hash;
        auto prior = canonical_.lower_bound(request.block.number);
        while (prior != canonical_.begin()) {
            const auto& row = (--prior)->second;
            if (row.block.hash != hash) break;
            if (rpc_quote) {
                const auto block = confirmed_.find(hash);
                if (block != confirmed_.end()) {
                    const auto quote = block->second.find({request.leg, request.amount_in});
                    if (quote != block->second.end()) return quote->second;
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
private:
    const std::map<std::uint64_t, AavePoint>& canonical_;
    std::map<std::string, std::map<std::pair<ExchangeLeg, UInt256>, HistoricalQuote>> confirmed_;
    static QuoteResponse fixed_quote(const AavePoint& row, const QuoteRequest& request) {
        if (!row.trading) return {};
        const AaveQuote* rate{};
        for (const auto& q : row.trading->quotes) {
            if (q.leg != request.leg) continue;
            if (q.synthetic_rate) rate = &q;
            else if (q.amount_in == request.amount_in)
                return {q.pool_missing ? std::nullopt : std::optional{q.amount_out}, q.oracle_amount_out, q.pool_missing};
        }
        if (rate) return {request.amount_in * rate->amount_out / rate->amount_in, {}, false};
        return {};
    }
};

// Величины до ликвидации, в базовых единицах Aave (USD, 8 знаков).
void virtual_health(AavePoint& o, const Position& p) {
    o.collateral = p.collateral;
    o.debt = p.debt;
    o.collateral_base = p.collateral * o.pt_price / o.pt_unit;
    o.debt_base = ceil_div(p.debt * o.usdc_price, o.debt_unit);
    o.hf_wad = o.debt_base == 0 ? UInt256("115792089237316195423570985008687907853269984665640564039457584007913129639935") :
        (o.collateral_base * o.lt_bps * kWad + o.debt_base / 2) / o.debt_base / 10000;
}

void apply_liquidation(Event& event, const AavePoint& o) {
    if (o.debt == 0 || o.hf_wad >= kWad) return;
    if (!o.known) {
        event.liquidated_debt = o.debt;
        event.seized_collateral = o.collateral;
        event.fully_liquidated = true;
        return;
    }
    auto amounts = [&](const UInt256& payment) {
        auto seized = o.usdc_price * payment * o.pt_unit / (o.pt_price * o.debt_unit) * o.bonus_bps / 10000;
        if (seized <= o.collateral) return std::pair{payment, seized};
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
            if (legal(mid)) lo = mid;
            else hi = mid - 1;
        }
        limit = lo;
    }
    const auto [repaid, seized] = amounts(limit);
    event.liquidated_debt = repaid;
    event.seized_collateral = seized;
    event.fully_liquidated = repaid == o.debt || seized == o.collateral;
}

class Reader {
public:
    Reader(const RunSettings& s, int lease) {
        int fd[2];
        if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, fd) != 0) throw std::runtime_error("Не удалось создать канал Aave");
        const std::string pt = s.market.substr(8);
        const bool replay = !s.recording.empty();
        const auto source = replay ? s.recording.string() : (s.mode == "backtest" ? s.dataset.string() : s.rpc);
        const auto checkpoint = s.journal.string() + ".source.sqlite";
        const auto lease_fd = std::to_string(lease);
        const auto owner = getpid();
        pid_ = fork();
        if (pid_ == 0) {
            if (prctl(PR_SET_PDEATHSIG, SIGTERM) < 0 || getppid() != owner) _exit(127);
            close(fd[0]);
            if (dup2(fd[1], STDIN_FILENO) < 0 || dup2(fd[1], STDOUT_FILENO) < 0) _exit(127);
            close(fd[1]);
            if (lease >= 0) {
                execlp("python3", "python3", "-B", DRE_AAVE_SOURCE_PATH, s.mode.c_str(), pt.c_str(),
                       source.c_str(), s.account.c_str(), "--checkpoint", checkpoint.c_str(),
                       "--lease-fd", lease_fd.c_str(), static_cast<char*>(nullptr));
            } else {
                execlp("python3", "python3", "-B", DRE_AAVE_SOURCE_PATH, s.mode.c_str(), pt.c_str(),
                       source.c_str(), s.account.c_str(), replay ? "--replay" : static_cast<const char*>(nullptr),
                       static_cast<char*>(nullptr));
            }
            _exit(127);
        }
        close(fd[1]);
        if (pid_ < 0) {
            close(fd[0]);
            throw std::runtime_error("Не удалось запустить источник Aave");
        }
        fd_ = fd[0];
    }
    Reader(const Reader&) = delete;
    Reader& operator=(const Reader&) = delete;
    ~Reader() {
        close(fd_);
        if (pid_ > 0) {
            kill(pid_, SIGTERM);
            while (waitpid(pid_, nullptr, 0) < 0 && errno == EINTR) {}
        }
    }

    void send_request(const std::string& message) {
        std::size_t sent = 0;
        while (sent < message.size()) {
            const auto count = send(fd_, message.data()+sent, message.size()-sent, MSG_NOSIGNAL);
            if (count < 0 && errno == EINTR) continue;
            if (count <= 0) throw std::runtime_error("Не удалось передать запрос к источнику Aave");
            sent += static_cast<std::size_t>(count);
        }
    }

    QuoteResponse quote(const QuoteRequest& q) {
        send_request("QUOTE\t" + q.block.hash + "\t" + std::to_string(static_cast<int>(q.leg)) +
                     "\t" + q.amount_in.str() + "\n");
        const auto reply = line();
        if (!reply || *reply == "QUOTE\t-") return {};
        std::istringstream in(*reply);
        std::string type, out, fee, slip, oracle, missing, extra;
        if (!(in >> type >> out >> fee >> slip) || type != "QUOTE")
            throw std::runtime_error("Не удалось прочитать котировку Aave");
        QuoteResponse result;
        if (out != "-") result.amount_out = UInt256(out);
        if (in >> oracle) {
            if (!(in >> missing) || (missing != "0" && missing != "1") || in >> extra)
                throw std::runtime_error("Не удалось прочитать источник оценки Aave");
            result.pool_missing = missing == "1";
            if (oracle != "-") result.oracle_amount_out = UInt256(oracle);
            if (result.pool_missing && result.amount_out) throw std::runtime_error("Противоречивая котировка Aave");
        }
        result.included_costs.protocol_fee = UInt256(fee);
        result.included_costs.slippage = UInt256(slip);
        return result;
    }

    std::optional<std::string> line() {
        while (!stop_requested()) {
            const auto end = buffer_.find('\n');
            if (end != std::string::npos) {
                auto result = buffer_.substr(0, end);
                buffer_.erase(0, end + 1);
                return result;
            }
            pollfd pfd{fd_, POLLIN, 0};
            const auto ready = poll(&pfd, 1, 200);
            if (ready < 0 && errno != EINTR) throw std::runtime_error("Ошибка опроса источника Aave");
            if (ready <= 0) continue;
            char buf[2048];
            const auto count = read(fd_, buf, sizeof(buf));
            if (count < 0 && errno == EINTR) continue;
            if (count < 0) throw std::runtime_error("Ошибка чтения источника Aave");
            if (count == 0) {
                int status{};
                pid_t waited;
                do { waited = waitpid(pid_, &status, 0); } while (waited < 0 && errno == EINTR);
                if (waited >= 0) pid_ = -1;
                if (waited < 0 || !WIFEXITED(status) || WEXITSTATUS(status) || !buffer_.empty())
                    throw std::runtime_error("Источник Aave завершился с ошибкой");
                return {};
            }
            buffer_.append(buf, static_cast<std::size_t>(count));
            if (buffer_.size() > 524288) throw std::runtime_error("Слишком длинная запись Aave");
        }
        return {};
    }

private:
    int fd_{-1};
    pid_t pid_{-1};
    std::string buffer_;
};

AavePoint point(const std::string& line) {
    AavePoint out;
    unsigned known;
    std::string c, d, hf, lt, cv, dv, repaid, seized, rate, upper, extra;
    std::istringstream in(line);
    if (line.starts_with("INTERRUPTED ") || line.starts_with("RECOVERED ") || line.starts_with("REORG ") ||
        line.starts_with("INTERRUPTED\t") || line.starts_with("RECOVERED\t") || line.starts_with("REORG\t")) {
        std::string kind;
        if (!(in >> kind >> out.block.number >> out.block.hash) || in >> extra)
            throw std::invalid_argument("Неверная запись состояния транспорта Aave");
        out.kind = kind == "INTERRUPTED" ? EventKind::interrupted :
                   kind == "RECOVERED" ? EventKind::recovered : EventKind::reorg;
        return out;
    }
    if (!(in >> out.block.number >> out.block.hash >> out.block.parent_hash >> out.block.timestamp
             >> out.implementation >> out.revision >> c >> d >> hf >> lt >> cv >> dv >> known
              >> out.action >> repaid >> seized >> rate >> upper >> out.discount_updates) || known > 1)
        throw std::invalid_argument("Неполная запись Aave");
    out.collateral = UInt256(c); out.debt = UInt256(d); out.hf_wad = UInt256(hf);
    out.lt_bps = UInt256(lt); out.collateral_base = UInt256(cv); out.debt_base = UInt256(dv);
    out.known = known != 0; out.repaid = UInt256(repaid); out.seized = UInt256(seized);
    if (rate != "-") out.rate_wad = UInt256(rate);
    if (upper != "-") out.upper_wad = UInt256(upper);
    out.pt_price = read_amount(in); out.usdc_price = read_amount(in);
    out.pt_unit = read_amount(in); out.debt_unit = read_amount(in); out.bonus_bps = read_amount(in);
    std::string index;
    if (!(in >> out.maturity >> index) || out.pt_price == 0 || out.usdc_price == 0 ||
        out.pt_unit == 0 || out.debt_unit != 1000000)
        throw std::invalid_argument("Непригодные цены, единицы токенов или срок Aave");
    if (index != "-") {
        auto& trading = out.trading.emplace();
        auto& market = trading.market;
        trading.borrow_index = UInt256(index);
        trading.supply_index = read_amount(in);
        std::string pt_yield;
        if (!(in >> market.borrow_apr >> pt_yield) || !std::isfinite(market.borrow_apr) || market.borrow_apr < 0 ||
            trading.supply_index == 0 || trading.borrow_index == 0)
            throw std::invalid_argument("Недопустимый индекс или ставка резерва Aave");
        trading.has_pt_yield = pt_yield != "-";
        if (trading.has_pt_yield) market.pt_yield = finite_number(pt_yield, "доходность PT");
        market.debt_rate = market.borrow_apr / (365.0 * 86400);
        market.rebalance_cost = read_amount(in); market.costs.protocol_fee = read_amount(in);
        market.costs.gas = read_amount(in); market.costs.slippage = read_amount(in);
        market.redemption_num = read_amount(in); market.redemption_den = read_amount(in);
        if (market.redemption_den == 0) throw std::invalid_argument("Нулевой знаменатель выкупа PT");
        market.oracle = kPriceScale * out.pt_price * out.debt_unit / (out.pt_unit * out.usdc_price);
        market.lltv_wad = out.lt_bps * kWad / 10000;
        unsigned count{};
        in >> std::ws;
        if (in.peek() == 'L') {
            std::string tag;
            unsigned limit{};
            if (!(in >> tag >> limit) || tag != "LTV" || limit > 10000)
                throw std::invalid_argument("Некорректный предел открытия Aave");
            trading.opening_ltv_bps = limit;
        }
        if (!(in >> count) || count > 1024) throw std::invalid_argument("Число котировок Aave вне диапазона");
        for (unsigned i = 0; i < count; ++i) {
            unsigned leg{}, synthetic{};
            if (!(in >> leg >> synthetic) || leg > 4 || synthetic > 3)
                throw std::invalid_argument("Неверное направление обмена Aave");
            auto amount_in = read_amount(in), amount_out = read_amount(in);
            if (amount_in == 0) throw std::invalid_argument("Нулевой вход котировки Aave");
            AaveQuote quote{static_cast<ExchangeLeg>(leg), amount_in, amount_out, synthetic == 1};
            if (synthetic >= 2) {
                quote.pool_missing = synthetic == 3;
                std::string oracle;
                if (!(in >> oracle) || (quote.pool_missing && amount_out != 0))
                    throw std::invalid_argument("Противоречивая оценка пула Aave");
                if (oracle != "-") quote.oracle_amount_out = UInt256(oracle);
            }
            trading.quotes.push_back(std::move(quote));
        }
    }
    if (in >> extra) {
        if (extra == "STALE_FEED") {
            out.stale_oracle_feed = true;
            if (!(in >> extra)) return out;
        }
        std::uint64_t count{};
        if (extra != "LOGS" || !(in >> count) || count > 65535)
            throw std::invalid_argument("Неверный список логов Aave");
        for (std::uint64_t i = 0; i < count; ++i) {
            AaveLog log;
            if (!(in >> log.index >> log.address >> log.topic) || log.address.size() != 42 ||
                (log.topic != "-" && log.topic.size() != 66))
                throw std::invalid_argument("Неполный лог Aave");
            if (log.topic == "-") log.topic.clear();
            out.logs.push_back(std::move(log));
        }
        if (in >> extra) throw std::invalid_argument("Лишнее поле записи Aave");
    }
    return out;
}

}  // namespace

bool is_aave_market(const std::string& market) { return market.starts_with("aave-v3:"); }

int run_aave_points(const RunSettings& s, const std::string& version, const std::string& digest,
                    const std::function<std::optional<AavePoint>()>& next, const std::string& provenance,
                    const std::function<QuoteResponse(const QuoteRequest&)>& rpc_quote) {
    auto observation = next();
    if (!observation) {
        if (stop_requested()) return 0;
        throw std::invalid_argument("Нет начального состояния позиции Aave");
    }
    std::map<std::uint64_t, AavePoint> canonical;
    AaveQuotes quotes(canonical);
    quotes.rpc_quote = rpc_quote;
    Costs opening_costs;
    std::unique_ptr<Execution> execution;
    if (s.mode == "live") execution = std::make_unique<RecommendationExecution>("Aave v3");
    else execution = std::make_unique<SimulatedExecution>();
    const bool live = s.mode == "live";
    quotes.current = &*observation;
    Position initial{observation->collateral, observation->debt, 0,
                     observation->collateral != 0 || observation->debt != 0};
    if (!live) {
        if (observation->maturity <= observation->block.timestamp)
            throw std::invalid_argument("Открытие Aave: отсутствует будущий срок погашения PT");
        if (!observation->trading || !observation->upper_wad)
            throw std::invalid_argument("Открытие Aave: нужны индексы, граница риска, котировки и расходы на этом блоке");
        const auto limit = observation->trading->opening_ltv_bps;
        if (limit && (*limit == 0 || s.target > *limit / 10000.0))
            throw std::invalid_argument("Целевой LTV превышает доступный предел открытия резерва Aave");
        initial = open_position(quotes, observation->block, observation->trading->market, s, &opening_costs);
        if (limit && initial.debt * 10000 > value_usdc(*observation, initial.collateral) * *limit)
            throw std::invalid_argument("Котировка открытия превышает доступный LTV Aave");
    }
    EventEngine engine(quotes, *execution, [&](const Position& p, const Event& e, const std::optional<ExitQuote>& q) {
        if (e.kind == EventKind::log) return std::optional<RiskAssessment>{};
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
    }, initial);
    JournalContext context;
    context.start_block = observation->block;
    context.dataset_version = version;
    context.dataset_sha256 = digest == "-" ? "" : digest;
    context.provenance = digest == "-" ? "ethereum_rpc" : provenance;
    if (provenance == "synthetic_aave") context.network = "synthetic";
    if (!live) context.opening_costs = opening_costs;
    context.initial_oracle_value_of_collateral = value_usdc(*observation, initial.collateral);
    context.initial_position = initial;
    RunJournal journal(s, context, true);
    ConsoleOutput console(std::cout, s);
    console.legend();
    if (observation->rate_wad) std::cout << "Фактор риска: изменение ставки дисконта Aave.\n";
    std::uint64_t sequence = 0;
    std::optional<AavePoint> previous;
    // Между сделками обе суммы считаются от одного исходного индекса без накопления округлений.
    struct AccrualBase { Position balances; UInt256 debt_index, supply_index; };
    AccrualBase base{initial, 1, 1};
    if (!live) base = {initial, observation->trading->borrow_index, observation->trading->supply_index};
    std::map<std::uint64_t, AccrualBase> accrual_history;
    while (observation && !stop_requested()) {
        auto& o = *observation;
        Event event;
        event.kind = o.kind; event.block = o.block;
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
            if (!restored) console.append(control);
            observation = next();
            continue;
        }
        if (o.stale_oracle_feed) event.issue = DataIssue::stale_oracle_feed;
        quotes.current = &o;
        // Виртуальная позиция открыта по состоянию конца стартового блока.
        // Его логи предшествуют открытию. Первый расчёт использует сам end_block.
        if (!live && o.block.hash == context.start_block.hash) o.logs.clear();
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
            if (!restored) console.append(result);
        }
        event.sequence = ++sequence;
        if (o.trading) event.costs = o.trading->market.costs;
        if (live) event.observed_position = Position{o.collateral, o.debt, 0, o.collateral != 0 || o.debt != 0};
        else if (engine.position().open) {
            if (!o.trading) throw std::invalid_argument("Отсутствуют индексы или данные операций Aave");
            if (previous && previous->trading && (o.trading->borrow_index < previous->trading->borrow_index ||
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
                ? "срок обращения PT уже завершился" : "отсутствуют проверенные данные исполнения рынка";
            warn("Рекомендация для " + s.market + " недоступна: " + reason);
        }
        if (previous && (previous->implementation != o.implementation || previous->revision != o.revision))
            warn("Блок " + std::to_string(o.block.number) + ": реализация Aave " + previous->implementation +
                 " (ревизия " + std::to_string(previous->revision) + ") → " + o.implementation +
                 " (ревизия " + std::to_string(o.revision) + ")");
        if (!o.known && (!previous || previous->known || previous->implementation != o.implementation))
            warn("Неизвестная реализация Aave: при HF < 1 предполагается полная ликвидация");
        if (o.action == "warn") warn("Предупреждение Aave: HF < 1, риск ликвидации");
        if (!o.known && event.fully_liquidated && !live) {
            for (auto& operation : result.operations)
                if (operation.kind == OperationKind::liquidation) operation.reason += " (модельное допущение)";
            warn("Полная ликвидация Aave (модельное допущение)");
        }
        if (o.discount_updates || (previous && o.rate_wad && previous->rate_wad && previous->rate_wad != o.rate_wad))
            warn("Блок " + std::to_string(o.block.number) + ": изменена ставка дисконта Aave, граница пересчитана");
        if (!live) virtual_health(o, result.position);
        ObservedRisk risk;
        const double infinity = std::numeric_limits<double>::infinity();
        risk.ltv = o.debt_base == 0 ? 0.0 : o.collateral_base == 0 ? infinity :
            finite_number(o.debt_base.str(), "долг Aave") / finite_number(o.collateral_base.str(), "залог Aave");
        risk.health_factor = o.debt_base == 0 ? infinity : finite_number(o.hf_wad.str(), "HF Aave") / 1e18;
        if (o.upper_wad) risk.upper_ltv = finite_number(o.upper_wad->str(), "граница Aave") / 1e18;
        result.observed_risk = std::move(risk);
        auto metrics = "Aave HF_wad=" + o.hf_wad.str() + " LT_bps=" + o.lt_bps.str() +
                             " collateral_base=" + o.collateral_base.str() + " debt_base=" + o.debt_base.str();
        if (o.debt_base == 0) metrics += " LTV=0";
        else if (o.collateral_base == 0) metrics += " LTV=inf";
        else metrics += " LTV=" + o.debt_base.str() + "/" + o.collateral_base.str();
        if (o.upper_wad) metrics += " L_U_wad=" + o.upper_wad->str();
        const bool restored = journal.restoring();
        if (!restored) console.append(result);
        for (const auto& message : protocol_warnings) {
            if (!restored) {
                std::cout << '[' << event.block.timestamp << "] Предупреждение на блоке " << event.block.number
                          << ". " << message << ". " << metrics << '\n';
            }
            if (!result.reason.empty()) result.reason += ". ";
            result.reason += message;
        }
        if (!result.reason.empty()) result.reason += ". ";
        result.reason += metrics;
        journal.append(result, value_usdc(o, result.position.collateral));
        if (!live) {
            if (std::any_of(result.operations.begin(), result.operations.end(), [](const auto& op) {
                return op.kind == OperationKind::executed || op.kind == OperationKind::liquidation ||
                       op.kind == OperationKind::redemption;
            })) base = {result.position, o.trading->borrow_index, o.trading->supply_index};
            accrual_history.insert_or_assign(o.block.number, base);
        }
        canonical.insert_or_assign(o.block.number, o);
        previous = o;
        if (!live && !engine.position().open) break;
        observation = next();
    }
    if (auto tail = engine.finish()) {
        const bool restored = journal.restoring();
        journal.append(*tail);
        if (!restored) console.append(*tail);
    }
    const auto report = journal.finish();
    console.finish(report, engine.position());
    write_report(std::cout, report);
    return 0;
}

namespace {
int read_aave(const RunSettings& s, Reader& reader, bool external) {
    auto line = reader.line();
    std::string marker, version, digest, provenance, extra;
    if (!line && stop_requested()) return 0;
    if (!line) throw std::invalid_argument("Нет заголовка источника Aave");
    std::istringstream header(*line);
    if (!(header >> marker >> version >> digest) || marker != "META" ||
        ((header >> provenance) && (header >> extra)))
        throw std::invalid_argument("Неверный заголовок источника Aave");
    bool first = true;
    std::function<QuoteResponse(const QuoteRequest&)> quote;
    const bool request_quotes = external || (s.mode == "backtest" && provenance == "fixed_aave_rpc");
    if (request_quotes) quote = [&](const QuoteRequest& q) { return reader.quote(q); };
    return run_aave_points(s, version, digest, [&]() -> std::optional<AavePoint> {
        if (request_quotes && !first) reader.send_request("NEXT\n");
        first = false;
        auto row = reader.line();
        if (!row) return {};
        return point(*row);
    }, provenance.empty() ? "fixed_aave_snapshot" : provenance, quote);
}
}  // namespace

int run_aave(const RunSettings& s) {
    const bool external = s.mode != "backtest" && s.recording.empty();
    SourceLease lease(external ? s.journal.string() + ".source.sqlite" : "");
    int status{};
    {
        Reader reader(s, lease.fd());
        status = read_aave(s, reader, external);
    }
    if (external && status == 0 && !std::filesystem::exists(s.journal.string() + ".checkpoint.sqlite"))
        lease.finish();
    return status;
}

}  // namespace defi_risk
