/// @file
/// @brief FR-POS-12, FR-POS-06. Считывает Aave и передаёт события единому исполнителю.
#include "aave_run.hpp"
#include "run_backtest.hpp"
#include "run_journal.hpp"

#include <cerrno>
#include <charconv>
#include <csignal>
#include <fcntl.h>
#include <iostream>
#include <map>
#include <memory>
#include <limits>
#include <poll.h>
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

class AaveQuotes final : public EventSource {
public:
    std::optional<Event> next() override { return {}; }
    QuoteResponse quote(const QuoteRequest&) override { return {}; }
    std::optional<HistoricalQuote> previous_quote(const QuoteRequest&) override { return {}; }
};

class Reader {
public:
    explicit Reader(const RunSettings& s) {
        int fd[2];
        if (pipe2(fd, O_CLOEXEC) != 0) throw std::runtime_error("Не удалось создать канал Aave");
        const std::string pt = s.market.substr(8);
        const bool replay = !s.recording.empty();
        const auto source = replay ? s.recording.string() : (s.mode == "backtest" ? s.dataset.string() : s.rpc);
        pid_ = fork();
        if (pid_ == 0) {
            close(fd[0]);
            if (dup2(fd[1], STDOUT_FILENO) < 0) _exit(127);
            close(fd[1]);
            execlp("python3", "python3", "-B", DRE_AAVE_SOURCE_PATH, s.mode.c_str(), pt.c_str(),
                   source.c_str(), s.account.c_str(), replay ? "--replay" : static_cast<const char*>(nullptr),
                   static_cast<char*>(nullptr));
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
            if (buffer_.size() > 16384) throw std::runtime_error("Слишком длинная запись Aave");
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
              >> out.action >> repaid >> seized >> rate >> upper >> out.discount_updates) || known > 1 || in >> extra)
        throw std::invalid_argument("Неполная запись Aave");
    out.collateral = UInt256(c); out.debt = UInt256(d); out.hf_wad = UInt256(hf);
    out.lt_bps = UInt256(lt); out.collateral_base = UInt256(cv); out.debt_base = UInt256(dv);
    out.known = known != 0; out.repaid = UInt256(repaid); out.seized = UInt256(seized);
    if (rate != "-") out.rate_wad = UInt256(rate);
    if (upper != "-") out.upper_wad = UInt256(upper);
    return out;
}

}  // namespace

bool is_aave_market(const std::string& market) { return market.starts_with("aave-v3:"); }

int run_aave_points(const RunSettings& s, const std::string& version, const std::string& digest,
                    const std::function<std::optional<AavePoint>()>& next) {
    auto observation = next();
    if (!observation) {
        if (stop_requested()) return 0;
        throw std::invalid_argument("Нет начального состояния позиции Aave");
    }
    AaveQuotes quotes;
    std::unique_ptr<Execution> execution;
    if (s.mode == "live") execution = std::make_unique<RecommendationExecution>("Aave v3");
    else execution = std::make_unique<SimulatedExecution>();
    const Position initial{observation->collateral, observation->debt, 0,
                           observation->collateral != 0 || observation->debt != 0};
    EventEngine engine(quotes, *execution, [](const auto&, const auto&, const auto&) {
        return std::optional<RiskAssessment>{};
    }, initial);
    JournalContext context;
    context.start_block = observation->block;
    context.dataset_version = version;
    context.dataset_sha256 = digest == "-" ? "" : digest;
    context.provenance = digest == "-" ? "ethereum_rpc" : "fixed_aave_snapshot";
    context.initial_position = initial;
    RunJournal journal(s, context);
    std::uint64_t sequence = 0;
    std::optional<AavePoint> previous;
    std::map<std::uint64_t, AavePoint> canonical;
    while (observation && !stop_requested()) {
        const auto& o = *observation;
        Event event;
        event.kind = o.kind; event.block = o.block; event.sequence = ++sequence;
        if (o.kind != EventKind::end_block) {
            auto saved = canonical.find(o.block.number);
            if (saved == canonical.end() || saved->second.block.hash != o.block.hash)
                throw std::invalid_argument("Неизвестный опорный блок сообщения транспорта Aave");
            event.block = saved->second.block;
            if (o.kind == EventKind::reorg) {
                event.common_ancestor = event.block.hash;
                previous = saved->second;
                canonical.erase(std::next(saved), canonical.end());
            } else if (o.kind == EventKind::interrupted) {
                event.issue = DataIssue::disconnected;
            }
            auto control = engine.process(event);
            std::cout << "Блок " << event.block.number << ": " << control.reason << std::endl;
            journal.append(control);
            observation = next();
            continue;
        }
        const bool live = s.mode == "live";
        if (live) event.observed_position = Position{o.collateral, o.debt, 0, o.collateral != 0 || o.debt != 0};
        else if (engine.position().open) {
            // Источник виртуальной позиции обязан продолжать остатки после частичной ликвидации.
            if (engine.position().collateral != o.collateral || engine.position().debt > o.debt)
                throw std::invalid_argument("Снимок Aave не продолжает остатки виртуальной позиции");
            if (o.known && o.seized != 0 && o.seized == o.collateral && o.repaid < o.debt)
                throw std::invalid_argument("Требуется отдельный учёт дефицита Aave после исчерпания залога");
            event.accrued_debt = o.debt - engine.position().debt;
            event.liquidated_debt = o.repaid; event.seized_collateral = o.seized;
            event.fully_liquidated = o.action == "assumed_full" || o.action == "full";
        }
        auto result = engine.process(event);
        const auto warn = [&](const std::string& message) {
            if (!result.reason.empty()) result.reason += ". ";
            result.reason += message;
            std::cout << message << '\n';
        };
        if (previous && (previous->implementation != o.implementation || previous->revision != o.revision))
            warn("Блок " + std::to_string(o.block.number) + ": реализация Aave " + previous->implementation +
                 " (ревизия " + std::to_string(previous->revision) + ") → " + o.implementation +
                 " (ревизия " + std::to_string(o.revision) + ")");
        if (!o.known && (!previous || previous->known || previous->implementation != o.implementation))
            warn("Неизвестная реализация Aave: при HF < 1 предполагается полная ликвидация");
        if (o.action == "warn") warn("Предупреждение Aave: HF < 1, риск ликвидации");
        if (o.action == "assumed_full" && !live && !result.operations.empty()) {
            for (auto& operation : result.operations)
                if (operation.kind == OperationKind::liquidation) operation.reason += " (модельное допущение)";
            warn("Полная ликвидация Aave (модельное допущение)");
        }
        if (o.discount_updates || (previous && o.rate_wad && previous->rate_wad && previous->rate_wad != o.rate_wad))
            warn("Блок " + std::to_string(o.block.number) + ": изменена ставка дисконта Aave, граница пересчитана");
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
        if (!result.reason.empty()) result.reason += ". ";
        result.reason += metrics;
        std::cout << metrics << '\n';
        journal.append(result);
        canonical.insert_or_assign(o.block.number, o);
        previous = o;
        if (!live && !engine.position().open) break;
        observation = next();
    }
    write_report(std::cout, journal.finish());
    return 0;
}

int run_aave(const RunSettings& s) {
    Reader reader(s);
    auto line = reader.line();
    std::string marker, version, digest, extra;
    if (!line && stop_requested()) return 0;
    if (!line) throw std::invalid_argument("Нет заголовка источника Aave");
    std::istringstream header(*line);
    if (!(header >> marker >> version >> digest) || marker != "META" || header >> extra)
        throw std::invalid_argument("Неверный заголовок источника Aave");
    return run_aave_points(s, version, digest, [&]() -> std::optional<AavePoint> {
        auto row = reader.line();
        if (!row) return {};
        return point(*row);
    });
}

}  // namespace defi_risk
