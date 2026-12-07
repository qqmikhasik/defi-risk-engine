/// @file
/// @brief Сетевые режимы и повтор записи (FR-MODE-02…04/07, FR-DATA-01…03/07/08).

#include "network_run.hpp"
#include "checkpoint_journal.hpp"

#include "market_history.hpp"
#include "protocol_morpho.hpp"
#include "protocol_oracle.hpp"
#include "risk_model.hpp"
#include "run_backtest.hpp"
#include "run_journal.hpp"

#include <cerrno>
#include <charconv>
#include <cmath>
#include <csignal>
#include <iostream>
#include <iterator>
#include <limits>
#include <map>
#include <memory>
#include <set>
#include <stdexcept>
#include <string_view>
#include <utility>

#include <poll.h>
#include <sys/socket.h>
#include <sys/prctl.h>
#include <sys/wait.h>
#include <unistd.h>

#ifndef DRE_MARKET_STREAM_PATH
/// Путь к сетевому источнику для сборки без определения CMake.
#define DRE_MARKET_STREAM_PATH "tools/market_stream.py"
#endif

namespace defi_risk {
namespace {

constexpr std::string_view kMissing = "-";
constexpr std::string_view kSyntheticPaperSource = "synthetic-paper-fixture-v1";
constexpr std::string_view kUsdc = "0xa0b86991c6218b36c1d19d4a2e9eb0ce3606eb48";
const UInt256 kWad(1000000000000000000ULL);
constexpr std::int64_t kCalibrationSeconds = 14 * 24 * 60 * 60;
constexpr std::int64_t kYear = 365 * 24 * 60 * 60;

class Stopped {};

std::vector<std::string> split(std::string_view input, char separator) {
    std::vector<std::string> result;
    for (;;) {
        const auto boundary = input.find(separator);
        result.emplace_back(input.substr(0, boundary));
        if (boundary == std::string_view::npos) {
            return result;
        }
        input.remove_prefix(boundary + 1);
    }
}

class Process {
public:
    Process(const std::filesystem::path& recording, bool replay, const std::filesystem::path& journal, int lease) {
        const std::string script = DRE_MARKET_STREAM_PATH;
        const std::string path = recording.string();
        const auto checkpoint = journal.string() + ".source.sqlite";
        const auto fd = std::to_string(lease);
        const auto owner = getpid();
        int channel[2];
        if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, channel) != 0) {
            throw std::runtime_error("Не удалось открыть канал источника Ethereum");
        }
        child_ = fork();
        if (child_ == 0) {
            if (prctl(PR_SET_PDEATHSIG, SIGTERM) < 0 || getppid() != owner) _exit(127);
            ::close(channel[0]);
            if (::dup2(channel[1], STDIN_FILENO) == -1 ||
                ::dup2(channel[1], STDOUT_FILENO) == -1) {
                _exit(127);
            }
            ::close(channel[1]);
            if (replay) {
                execlp("python3", "python3", "-B", script.c_str(), "--replay", path.c_str(), nullptr);
            } else if (path.empty()) {
                execlp("python3", "python3", "-B", script.c_str(), "--checkpoint", checkpoint.c_str(), "--lease-fd", fd.c_str(), nullptr);
            } else {
                execlp("python3", "python3", "-B", script.c_str(), "--record", path.c_str(),
                       "--checkpoint", checkpoint.c_str(), "--lease-fd", fd.c_str(), nullptr);
            }
            _exit(127);
        }
        ::close(channel[1]);
        if (child_ == -1) {
            ::close(channel[0]);
            throw std::runtime_error("Не удалось запустить источник Ethereum");
        }
        channel_ = channel[0];
    }

    ~Process() { stop(); }

    void stop() {
        if (child_ <= 0) return;
        ::shutdown(channel_, SHUT_WR);
        // При остановке между запросами источник сначала получает EOF и дописывает SHA-256.
        for (int attempt = 0; attempt < 15; ++attempt) {
            const auto done = ::waitpid(child_, nullptr, WNOHANG);
            if (done == child_ || (done < 0 && errno == ECHILD)) {
                ::close(channel_);
                child_ = -1;
                return;
            }
            ::poll(nullptr, 0, 20);
        }
        ::kill(child_, SIGTERM);
        ::close(channel_);
        while (::waitpid(child_, nullptr, 0) < 0 && errno == EINTR) {}
        child_ = -1;
    }

    void finish() {
        // После ответа на последний запрос дочерний процесс ждёт строку или EOF.
        // Дожидаемся закрытия файла записи до того, как CLI сообщит об успехе.
        ::shutdown(channel_, SHUT_WR);
        int status{};
        pid_t done;
        do { done = ::waitpid(child_, &status, 0); } while (done < 0 && errno == EINTR);
        ::close(channel_);
        channel_ = -1;
        child_ = -1;
        if (done < 0 || !WIFEXITED(status) || WEXITSTATUS(status) != 0)
            throw std::runtime_error("Источник Ethereum не подтвердил завершение записи");
    }

    Process(const Process&) = delete;
    Process& operator=(const Process&) = delete;

    std::vector<std::string> request(const std::vector<std::string>& words, bool stoppable = true) {
        std::string message;
        for (const auto& word : words) {
            if (word.find_first_of("\t\r\n") != std::string::npos) {
                throw std::invalid_argument("В запросе источника обнаружен разделитель строки");
            }
            if (!message.empty()) {
                message += '\t';
            }
            message += word;
        }
        message += '\n';
        std::size_t offset = 0;
        while (offset < message.size()) {
            const auto wrote = ::send(channel_, message.data() + offset, message.size() - offset,
                                      MSG_NOSIGNAL);
            if (wrote > 0) {
                offset += static_cast<std::size_t>(wrote);
            } else if (wrote == 0 || errno != EINTR) {
                throw std::runtime_error("Не удалось передать запрос источнику Ethereum");
            }
        }
        return split(read_line(stoppable), '\t');
    }

private:
    std::string read_line(bool stoppable) {
        for (;;) {
            const auto boundary = buffer_.find('\n');
            if (boundary != std::string::npos) {
                std::string line = buffer_.substr(0, boundary);
                buffer_.erase(0, boundary + 1);
                return line;
            }
            if (stoppable && stop_requested()) {
                throw Stopped{};
            }
            pollfd waiting{channel_, POLLIN, 0};
            const int ready = ::poll(&waiting, 1, 100);
            if (ready == 0 || (ready == -1 && errno == EINTR)) {
                continue;
            }
            if (ready == -1) {
                throw std::runtime_error("Не удалось дождаться ответа источника Ethereum");
            }
            char incoming[2048];
            const auto count = ::recv(channel_, incoming, sizeof(incoming), 0);
            if (count > 0) {
                buffer_.append(incoming, static_cast<std::size_t>(count));
                if (buffer_.size() > 1'048'576) {
                    throw std::runtime_error("Ответ источника Ethereum слишком велик");
                }
            } else if (count == 0 || errno != EINTR) {
                if (stoppable && stop_requested()) {
                    throw Stopped{};
                }
                throw std::runtime_error("Источник Ethereum завершился без ответа");
            }
        }
    }

    int channel_{-1};
    pid_t child_{-1};
    std::string buffer_;
};

template<class Integer>
Integer integer(std::string_view value) {
    Integer result{};
    const auto begin = value.data();
    const auto end = begin + value.size();
    const auto [after, error] = std::from_chars(begin, end, result);
    if (error != std::errc{} || end != after) {
        throw std::invalid_argument("Неверное целое в ответе источника Ethereum");
    }
    return result;
}

std::optional<UInt256> optional_amount(const std::string& text) {
    return text == kMissing ? std::nullopt : std::optional{UInt256(text)};
}

BlockRef block(const std::vector<std::string>& row, std::size_t first) {
    return {integer<std::uint64_t>(row.at(first)), row.at(first + 1), row.at(first + 2),
            integer<std::int64_t>(row.at(first + 3))};
}

std::string leg_name(ExchangeLeg leg) {
    switch (leg) {
        case ExchangeLeg::pt_to_base: return "pt_to_base";
        case ExchangeLeg::base_to_usdc: return "base_to_usdc";
        case ExchangeLeg::usdc_to_base: return "usdc_to_base";
        case ExchangeLeg::base_to_pt: return "base_to_pt";
        case ExchangeLeg::redeem_pt: return "redeem_pt";
    }
    throw std::invalid_argument("Неизвестное направление в источнике Ethereum");
}

EventKind event_kind(const std::string& name) {
    static const std::map<std::string, EventKind> kinds{
        {"log", EventKind::log}, {"end_block", EventKind::end_block},
        {"interrupted", EventKind::interrupted}, {"recovered", EventKind::recovered},
        {"reorg", EventKind::reorg},
    };
    if (const auto found = kinds.find(name); found != kinds.end()) {
        return found->second;
    }
    throw std::invalid_argument("Неизвестный вид события Ethereum");
}

DataIssue data_issue(const std::string& name) {
    static const std::map<std::string, DataIssue> issues{
        {"none", DataIssue::none}, {"disconnected", DataIssue::disconnected},
        {"stale_data", DataIssue::stale_data}, {"lagging_node", DataIssue::lagging_node},
        {"node_disagreement", DataIssue::node_disagreement},
        {"reorganization", DataIssue::reorganization}, {"stale_oracle_feed", DataIssue::stale_oracle_feed},
        {"missing_data", DataIssue::missing_data},
    };
    if (const auto found = issues.find(name); found != issues.end()) {
        return found->second;
    }
    throw std::invalid_argument("Неизвестное состояние входных данных Ethereum");
}

struct Snapshot {
    std::string loan_token;
    std::string market_id;
    std::string oracle_type;
    std::string oracle_address;
    std::optional<std::uint32_t> twap_duration;
    bool price_verified{false};
    UInt256 oracle;
    UInt256 collateral;
    UInt256 borrow_shares;
    UInt256 lltv;
    MorphoMarket market;
    std::optional<std::int64_t> expiry;
    std::optional<double> log_implied_rate;
    std::optional<MarketObservation> risk;
    std::optional<HybridOracleSnapshot> hybrid;
    std::uint64_t hybrid_discount_wad{};
    std::string meta_component;
    std::optional<UInt256> opening_liquidity;

    bool uses_twap() const {
        return oracle_type == "pendle_pt_to_asset_twap" || oracle_type == "ojo_pt_feed" ||
               oracle_type == "meta_pendle_twap";
    }

    std::string active_component() const {
        if (!meta_component.empty()) return meta_component;
        if (!hybrid) return {};
        return hybrid->twap_price <= hybrid->linear_price ? "TWAP Pendle" : "Линейный дисконт";
    }
};

std::optional<MarketObservation> risk_inputs(const std::vector<std::string>& row,
                                             const Snapshot& observation) {
    if (!observation.log_implied_rate || !observation.expiry) {
        return std::nullopt;
    }
    const bool twap = observation.uses_twap();
    if (!observation.price_verified) {
        return std::nullopt;
    }
    const std::size_t last_required = twap ? 35 : 39;
    for (std::size_t index = 30; index <= last_required; ++index) {
        if (row.at(index) == kMissing) {
            return std::nullopt;
        }
    }
    MarketObservation inputs;
    inputs.oracle = observation.oracle;
    inputs.lltv_wad = observation.lltv;
    inputs.debt_rate = finite_number(observation.market.borrow_rate_wad.str(), "ставка IRM") / 1e18;
    inputs.borrow_apr = inputs.debt_rate * kYear;
    inputs.pt_yield = std::expm1(*observation.log_implied_rate);
    inputs.costs = {UInt256(row.at(31)), UInt256(row.at(30)), UInt256(row.at(32))};
    inputs.rebalance_cost = UInt256(row.at(33));
    inputs.redemption_num = UInt256(row.at(34));
    inputs.redemption_den = UInt256(row.at(35));
    if (!twap) {
        inputs.stress_rate = finite_number(row.at(36), "стрессовая ставка");
        inputs.switch_seconds = finite_number(row.at(37), "срок переключения оракула");
        inputs.base_price = UInt256(row.at(38));
        inputs.discount_wad = UInt256(row.at(39));
    }
    if (inputs.redemption_den == 0) {
        throw std::invalid_argument("Нулевой знаменатель коэффициента при погашении PT");
    }
    if (row.size() >= 50 && row.at(49) != kMissing) {
        inputs.switch_at = integer<std::int64_t>(row.at(49));
        inputs.reserve_price = UInt256(row.at(48));
        if (*inputs.switch_at < 0 || *inputs.reserve_price == 0) {
            throw std::invalid_argument("Некорректная резервная цена или время переключения");
        }
    }
    return inputs;
}

bool verify_twap_price(const std::vector<std::string>& row, const BlockRef& header,
                       Snapshot& snapshot) {
    if (!snapshot.twap_duration || !snapshot.expiry || row.size() < 48 ||
        header.timestamp < 0 || *snapshot.expiry < 0) {
        return false;
    }
    for (std::size_t index = 42; index <= 47; ++index) {
        if (row.at(index) == kMissing) {
            return false;
        }
    }
    if (row.at(46) != "0" && row.at(46) != "1") {
        return false;
    }
    PendleTwap inputs{UInt256(row.at(42)), UInt256(row.at(43)), *snapshot.twap_duration,
                      static_cast<std::uint64_t>(header.timestamp),
                      static_cast<std::uint64_t>(*snapshot.expiry), UInt256(row.at(44)),
                      UInt256(row.at(45)), row.at(46) == "1"};
    const auto twap = pendle_pt_to_asset(inputs);
    const auto scale = UInt256(row.at(47));
    if (snapshot.oracle_type == "meta_pendle_twap") {
        if (row.size() != 53 || (row[52] != "primary" && row[52] != "backup")) return false;
        const bool primary_active = row[52] == "primary";
        if (!matches_meta_twap_price(twap, scale, UInt256(row[50]), UInt256(row[51]), UInt256(row[48]),
                                     primary_active, snapshot.oracle)) return false;
        snapshot.meta_component = primary_active ? "Основной TWAP Pendle" : "Резервный TWAP Pendle × USDe/USD ÷ USDC/USD";
        return true;
    }
    if (snapshot.oracle_type != "ojo_pt_feed") return twap * scale == snapshot.oracle;
    if (row.size() != 56) return false;
    const HybridOracleSnapshot feeds{integer<std::uint64_t>(row[50]), integer<std::uint64_t>(row[51]),
                                     integer<std::int64_t>(row[52]), integer<std::int64_t>(row[53])};
    const auto active = hybrid_oracle_price(feeds, header.timestamp);
    snapshot.hybrid_discount_wad = integer<std::uint64_t>(row[54]);
    const auto time_left = std::max<std::int64_t>(0, *snapshot.expiry - header.timestamp);
    const auto discount = UInt256(snapshot.hybrid_discount_wad) * static_cast<std::uint64_t>(time_left) / kYear;
    if (discount > kWad || kWad - discount != UInt256(feeds.linear_price) || twap != UInt256(feeds.twap_price)
        || UInt256(active.price) * scale != snapshot.oracle
        || row[55] != (active.component == HybridOracleComponent::kTwap ? "twap" : "linear")) return false;
    snapshot.hybrid = feeds;
    return true;
}

Snapshot snapshot_at(const std::vector<std::string>& row, const BlockRef& header) {
    Snapshot snapshot;
    snapshot.loan_token = row.at(13);
    snapshot.market_id = row.at(28);
    snapshot.oracle_type = row.at(15);
    snapshot.oracle_address = row.size() > 41 ? row.at(41) : "-";
    snapshot.oracle = UInt256(row.at(16));
    snapshot.collateral = UInt256(row.at(17));
    snapshot.borrow_shares = UInt256(row.at(18));
    snapshot.market = {UInt256(row.at(19)), UInt256(row.at(20)), UInt256(row.at(22)),
                       integer<std::uint64_t>(row.at(21)), static_cast<std::uint64_t>(header.timestamp)};
    snapshot.lltv = UInt256(row.at(23));
    if (row.at(24) != kMissing) {
        snapshot.expiry = integer<std::int64_t>(row.at(24));
    }
    if (row.at(25) != kMissing) {
        const auto duration = integer<std::uint32_t>(row.at(25));
        if (duration > 0) {
            snapshot.twap_duration = duration;
        }
    }
    if (snapshot.uses_twap()) {
        snapshot.price_verified = verify_twap_price(row, header, snapshot);
    } else {
        if ((snapshot.oracle_type == "linear" || snapshot.oracle_type == "synthetic-linear") &&
            snapshot.expiry && *snapshot.expiry >= 0 && header.timestamp >= 0 &&
            row.at(38) != kMissing && row.at(39) != kMissing) {
            const auto numerator = UInt256(row.size() == 52 ? row.at(50) : row.at(38));
            const auto denominator = row.size() == 52 ? UInt256(row.at(51)) : kWad;
            snapshot.price_verified = linear_discount_price(header.timestamp, *snapshot.expiry,
                    UInt256(row.at(39)), numerator, denominator) == snapshot.oracle;
        }
    }
    if (row.at(29) != kMissing) {
        snapshot.log_implied_rate = finite_number(row.at(29), "implied rate") / 1e18;
    }
    snapshot.risk = risk_inputs(row, snapshot);
    return snapshot;
}

Position read_live_position(const Snapshot& snapshot) {
    const auto actual = morpho_balances(snapshot.market, snapshot.borrow_shares,
                                        snapshot.collateral, snapshot.oracle, snapshot.lltv);
    return {snapshot.collateral, actual.debt, 0, snapshot.collateral != 0 || actual.debt != 0};
}

class NetworkSource final : public EventSource {
public:
    NetworkSource(const RunSettings& settings, bool replay, int lease)
        : wire_(settings.recording, replay, settings.journal, lease), live_(settings.mode == "live") {
        std::vector<std::string> init{"INIT"};
        const auto provenance = wire_.request({"META"});
        checkpoint = !replay && provenance.size() == 4 && provenance[3] == "checkpoint";
        if ((!checkpoint && provenance.size() != 3) || provenance.front() != "META" ||
            (replay && (provenance[1] == kMissing || provenance[2] == kMissing))) {
            throw std::invalid_argument("Нет подтверждения происхождения источника");
        }
        if (provenance[1] != kMissing) {
            version = provenance[1];
        }
        if (provenance[2] != kMissing) {
            digest = provenance[2];
        }
        if (version == kSyntheticPaperSource && live_) {
            throw std::invalid_argument("Синтетический источник доступен только в имитации");
        }
        if (!replay) {
            init.push_back(settings.mode);
            init.push_back(settings.market);
            init.push_back(settings.account.empty() ? "-" : settings.account);
            const auto urls = split(settings.rpc, ',');
            for (const auto& url : urls) {
                if (!std::string_view(url).starts_with("https://") &&
                    !std::string_view(url).starts_with("http://")) {
                    throw std::invalid_argument("RPC Ethereum требует URL HTTP или HTTPS");
                }
                init.push_back(url);
            }
        }
        auto response = wire_.request(init);
        std::optional<UInt256> opening_liquidity;
        if (response.size() > 2 && response[response.size() - 2] == "morpho-gas-22516665-v1") {
            opening_liquidity = UInt256(response.back());
            response.resize(response.size() - 2);
        }
        if ((response.size() != 41 && response.size() != 48 && response.size() != 50 &&
             response.size() != 52 && response.size() != 53 && response.size() != 56) ||
            response[0] != "EVENT" || response[1] != "start") {
            throw std::invalid_argument("Нет начального снимка Ethereum");
        }
        start = block(response, 2);
        auto initial = snapshot_at(response, start);
        initial.opening_liquidity = opening_liquidity;
        std::string selected_market = settings.market;
        for (char& character : selected_market) {
            if (character >= 'A' && character <= 'F') {
                character = static_cast<char>(character - 'A' + 'a');
            }
        }
        if (replay && initial.market_id != selected_market) {
            throw std::invalid_argument("Рынок " + settings.market + " не найден на блоке " +
                                        std::to_string(start.number));
        }
        if (initial.market_id != selected_market || initial.loan_token != kUsdc) {
            throw std::invalid_argument("Входной снимок не содержит выбранный рынок Morpho PT/USDC");
        }
        if (!initial.uses_twap() &&
            initial.oracle_type != "linear" && initial.oracle_type != "synthetic-linear") {
            throw std::invalid_argument("Неподдерживаемый компонент оракула " +
                                        initial.oracle_address + " на блоке " +
                                        std::to_string(start.number));
        }
        snapshots_.emplace(start.hash, std::move(initial));
    }

    std::optional<Event> next() override {
        const auto row = wire_.request({"NEXT"});
        if (row == std::vector<std::string>{"EOF"}) {
            return std::nullopt;
        }
        if ((row.size() != 41 && row.size() != 48 && row.size() != 50 &&
             row.size() != 52 && row.size() != 53 && row.size() != 56) || row[0] != "EVENT") {
            throw std::runtime_error("Источник не вернул событие Ethereum");
        }
        Event event;
        event.sequence = ++sequence_;
        event.kind = event_kind(row[1]);
        event.block = block(row, 2);
        event.issue = data_issue(row[6]);
        if (row[7] != kMissing) {
            event.common_ancestor = row[7];
        }
        if (row[8] != kMissing) {
            event.log_index = integer<std::uint64_t>(row[8]);
            if (row[10] != kMissing) event.log_address = row[10];
            if (row[11] != kMissing) event.log_topic = row[11].substr(0, row[11].find(','));
        }

        if (event.kind == EventKind::reorg) {
            last_forecast_.reset();
            forecast_at_.reset();
        }
        if (row[40] != kMissing) {
            event.observed_log_implied_rate_wad = UInt256(row[40]);
            trade_blocks_.insert(event.block.hash);
        }
        if (row[13] != kMissing) {
            const auto saved = snapshots_.insert_or_assign(event.block.hash,
                                                            snapshot_at(row, event.block));
            const auto& snapshot = saved.first->second;
            event.observed_oracle_price = snapshot.oracle;
            event.oracle_price_unverified = !snapshot.price_verified;
            event.observed_log_implied_rate_wad = optional_amount(row[29]);
            if (snapshot.risk) {
                event.costs = snapshot.risk->costs;
            }
            event.matured = snapshot.expiry && event.block.timestamp >= *snapshot.expiry;
            if (live_) {
                event.observed_position = read_live_position(snapshot);
            }
        }
        return event;
    }

    QuoteResponse quote(const QuoteRequest& request) override {
        const auto response = wire_.request(
            {"QUOTE", request.block.hash, leg_name(request.leg), request.amount_in.str()});
        if ((response.size() != 4 && response.size() != 6) || response[0] != "QUOTE" ||
            (response[3] != "1" && response[3] != "0")) {
            throw std::runtime_error("Источник не вернул котировку Ethereum");
        }
        QuoteResponse result{optional_amount(response[1]), optional_amount(response[2]), response[3] == "1"};
        if (response.size() == 6) {
            if (!result.amount_out || result.pool_missing)
                throw std::invalid_argument("Расходы пула требуют подтверждённую котировку");
            result.included_costs = {UInt256(response[4]), {}, UInt256(response[5])};
        }
        return result;
    }

    std::optional<HistoricalQuote> previous_quote(const QuoteRequest& request) override {
        const auto response = wire_.request(
            {"PRIOR", request.block.hash, leg_name(request.leg), request.amount_in.str()});
        if (response == std::vector<std::string>{"PRIOR", "-"}) {
            return std::nullopt;
        }
        if (response.size() != 7 || response[0] != "PRIOR") {
            throw std::runtime_error("Источник не вернул данные для скидки к оракулу");
        }
        return HistoricalQuote{block(response, 1), UInt256(response[5]), UInt256(response[6])};
    }

    void finish() { if (stop_requested()) wire_.stop(); else wire_.finish(); }

    void accept() {
        if (wire_.request({"ACCEPT"}, false) != std::vector<std::string>{"ACCEPTED"}) {
            throw std::runtime_error("Не удалось зафиксировать принятую запись Ethereum");
        }
    }

    const Snapshot* observation(const BlockRef& header) const {
        const auto found = snapshots_.find(header.hash);
        return found == snapshots_.end() ? nullptr : &found->second;
    }

    void update_virtual_position(Event& event, const Position& position) const {
        const auto* snapshot = observation(event.block);
        if (live_ || event.kind != EventKind::end_block || !snapshot || !position.open ||
            !position.borrow_shares) {
            return;
        }
        const auto index = morpho_borrow_index(snapshot->market);
        event.morpho_borrow_index = index;
        const auto debt = morpho_debt_assets(index, *position.borrow_shares);
        const auto value = collateral_value(position.collateral, snapshot->oracle);
        if (debt > value * snapshot->lltv / kWad) {
            event.fully_liquidated = true;
            event.liquidated_debt = debt;
            event.seized_collateral = morpho_seized_collateral(
                index, *position.borrow_shares, position.collateral, snapshot->oracle, snapshot->lltv);
        }
    }

    std::optional<MarketForecast> forecast(const Snapshot& snapshot, const Event& event,
                                            const Position& position, const RunSettings& settings) {
        if (!snapshot.uses_twap() || !snapshot.price_verified ||
            !snapshot.expiry || !snapshot.twap_duration || event.block.timestamp >= *snapshot.expiry) {
            return std::nullopt;
        }
        const auto value = collateral_value(position.collateral, snapshot.oracle);
        if (value == 0) {
            return std::nullopt;
        }
        if (!last_forecast_ || twap_forecast_due(event.block.timestamp, forecast_at_,
                                                trade_blocks_.contains(event.block.hash))) {
            last_forecast_.reset();
            forecast_at_.reset();
            const auto rows = wire_.request({"HISTORY", event.block.hash,
                                             std::to_string(kCalibrationSeconds)});
            if (rows.size() < 2 || rows[0] != "HISTORY" || rows[1] == kMissing) {
                return std::nullopt;
            }
            const auto since = event.block.timestamp - kCalibrationSeconds;
            std::vector<RateTrade> trades;
            trades.reserve(rows.size() - 1);
            for (auto cursor = std::next(rows.begin()); cursor != rows.end(); ++cursor) {
                const auto fields = split(*cursor, ':');
                if (fields.size() != 3 || fields[2].size() != 66 ||
                    !std::string_view(fields[2]).starts_with("0x")) {
                    throw std::invalid_argument("Неверная запись истории implied rate");
                }
                const auto timestamp = integer<std::int64_t>(fields[0]);
                if (timestamp < since || timestamp > event.block.timestamp ||
                    (!trades.empty() && timestamp < trades.back().timestamp)) {
                    throw std::invalid_argument("Нарушен порядок истории implied rate");
                }
                trades.push_back({timestamp, finite_number(fields[1], "implied rate") / 1e18});
            }
            if (trades.front().timestamp != since) {
                return std::nullopt;
            }

            std::uint64_t event_key = 14695981039346656037ULL;
            for (const unsigned char character : event.block.hash) {
                event_key = (event_key ^ character) * 1099511628211ULL;
            }
            const TwapRiskInput input{trades, event.block.timestamp, *snapshot.expiry,
                                     *snapshot.twap_duration,
                                     finite_number(snapshot.lltv.str(), "LLTV") / 1e18};
            const auto config = settings.twap_config();
            try {
                const auto model = calibrate_twap_jumps(trades, since, event.block.timestamp);
                if (snapshot.hybrid) {
                    last_forecast_ = estimate_hybrid_twap_risk(input, model, config, event_key, *snapshot.hybrid,
                        static_cast<double>(snapshot.hybrid_discount_wad) / 1e18).risk;
                } else {
                    last_forecast_ = estimate_twap_risk(input, model, config, event_key);
                }
                forecast_at_ = event.block.timestamp;
            } catch (const std::invalid_argument&) {
                return std::nullopt;
            }
        }
        const double ltv = finite_number(position.debt.str(), "долг") /
                           finite_number(value.str(), "стоимость залога");
        return MarketForecast{last_forecast_->upper_ltv, last_forecast_->liquidation_probability(ltv)};
    }

    bool checkpoint{};
    BlockRef start;
    std::string version;
    std::string digest;

private:
    Process wire_;
    bool live_;
    std::uint64_t sequence_{};

    std::map<std::string, Snapshot> snapshots_;
    std::set<std::string> trade_blocks_;
    std::optional<std::int64_t> forecast_at_;
    std::optional<TwapRiskResult> last_forecast_;
};

bool same_path(const std::filesystem::path& lhs, const std::filesystem::path& rhs) {
    return !lhs.empty() && !rhs.empty() &&
           std::filesystem::weakly_canonical(lhs) == std::filesystem::weakly_canonical(rhs);
}

int run_market(const RunSettings& settings, bool replay) {
    if (same_path(settings.recording, settings.journal)) {
        throw std::invalid_argument("Пути записи доставки и журнала должны различаться");
    }
    SourceLease lease(replay ? "" : settings.journal.string() + ".source.sqlite");
    NetworkSource source(settings, replay, lease.fd());
    const auto& initial = *source.observation(source.start);
    if ((initial.oracle_type == "linear" || initial.oracle_type == "synthetic-linear") &&
        !settings.has_depeg) {
        throw std::invalid_argument("depeg: обязательный параметр линейного оракула Morpho");
    }
    Position position;
    Costs opening_costs;
    if (settings.mode == "live") {
        position = read_live_position(initial);
    } else {
        if (!initial.expiry || source.start.timestamp >= *initial.expiry) {
            throw std::invalid_argument("Открытие виртуальной позиции требует PT до погашения");
        }
        if (!initial.risk) {
            throw std::invalid_argument("Открытие виртуальной позиции: нет подтверждённых расходов "
                                        "или обязательных рыночных данных на блоке " +
                                        std::to_string(source.start.number));
        }
        position = open_position(source, source.start, *initial.risk, settings, &opening_costs);
        const auto index = morpho_borrow_index(initial.market);
        position.borrow_shares = morpho_borrow_shares_up(position.debt, index.total_assets,
                                                        index.total_shares);
        position.debt = morpho_debt_assets(index, *position.borrow_shares);
        if (initial.opening_liquidity && position.debt > *initial.opening_liquidity) {
            throw std::invalid_argument("Запрошенный долг превышает доступную ликвидность рынка Morpho");
        }
    }

    JournalContext context;
    if (source.version == kSyntheticPaperSource) {
        context.network = "synthetic";
    }
    context.provenance = source.version == kSyntheticPaperSource
        ? "synthetic_paper_fixture" : replay ? "recorded_delivery" : "ethereum_rpc";
    context.start_block = source.start;
    if (initial.uses_twap()) context.calibration_days = kCalibrationSeconds / 86400;
    context.dataset_version = source.version;
    context.dataset_sha256 = source.digest;
    context.opening_costs = opening_costs;
    context.initial_morpho_liquidity = initial.opening_liquidity;
    context.morpho_opening_gas_sample = initial.opening_liquidity.has_value();
    context.initial_position = position;
    context.initial_oracle_value_of_collateral = collateral_value(position.collateral, initial.oracle);
    source.accept();
    RunJournal journal(settings, context, replay || source.checkpoint);
    ConsoleOutput console(std::cout, settings);
    console.legend();
    if (initial.hybrid) {
        std::cout << "Оракул Ojo на блоке " << source.start.number << " использует "
                  << initial.active_component() << ".\n";
        std::cout << "Факторы риска Ojo: implied rate Pendle и ставка линейного дисконта.\n";
    } else {
        if (!initial.meta_component.empty()) {
            std::cout << "Источник цены MetaOracle на блоке " << source.start.number << ": "
                      << initial.meta_component << ".\n";
        }
        console.morpho_risk_factor(initial.uses_twap());
        if (!initial.uses_twap() && initial.risk) {
            console.depeg_table(finite_number(initial.lltv.str(), "LLTV") / 1e18,
                                initial.risk->stress_rate, initial.risk->switch_seconds);
        }
    }

    std::unique_ptr<Execution> execution;
    if (settings.mode == "live") {
        execution = std::make_unique<RecommendationExecution>("Morpho");
    } else {
        execution = std::make_unique<SimulatedExecution>();
    }

    std::optional<MarketForecast> observed_forecast;
    EventEngine engine(source, *execution, [&](const Position& current, const Event& event,
                                              const std::optional<ExitQuote>& exit) {
        const auto* observation = source.observation(event.block);
        if (!observation || !observation->expiry || !observation->price_verified) {
            return std::optional<RiskAssessment>{};
        }
        if (observation->uses_twap()) {
            observed_forecast = source.forecast(*observation, event, current, settings);
            if (!observed_forecast) {
                return std::optional<RiskAssessment>{};
            }
        }
        if (!observation->risk) {
            return std::optional<RiskAssessment>{};
        }
        return market_risk(source, *observation->risk, *observation->expiry, settings, current,
                           event, exit, observed_forecast);
    }, position, source.start);

    bool natural_end=false;
    while (!stop_requested()) {
        std::optional<Event> event;
        try {
            event = source.next();
        } catch (const Stopped&) {
            break;
        }
        if (!event || stop_requested()) {
            natural_end=!event && !stop_requested();
            break;
        }
        source.update_virtual_position(*event, engine.position());
        EventResult result;
        observed_forecast.reset();
        try {
            result = engine.process(*event);
        } catch (const Stopped&) {
            break;
        }
        std::optional<UInt256> oracle_value;
        if (event->kind == EventKind::end_block || event->kind == EventKind::recovered) {
            if (const auto* observation = source.observation(event->block)) {
                oracle_value = collateral_value(result.position.collateral, observation->oracle);
                const double debt = finite_number(result.position.debt.str(), "долг");
                const double value = finite_number(oracle_value->str(), "стоимость залога");
                const double lltv = finite_number(observation->lltv.str(), "LLTV") / 1e18;
                const double infinity = std::numeric_limits<double>::infinity();
                ObservedRisk metrics;
                metrics.oracle_component = observation->active_component();
                metrics.ltv = debt == 0 ? 0 : value == 0 ? infinity : debt / value;
                metrics.health_factor = debt == 0 ? infinity : value * lltv / debt;
                if (observed_forecast) {
                    metrics.upper_ltv = observed_forecast->upper_ltv;
                    metrics.liquidation_probability = observed_forecast->liquidation_probability;
                    metrics.warning = "Окно калибровки 14 суток. Частота редких ликвидаций "
                                      "на доступной истории не подтверждает оценку хвоста";
                }
                result.observed_risk = std::move(metrics);
                if (result.position.open && result.status == EventStatus::paused &&
                    (observation->uses_twap() || !observation->price_verified)) {
                    if (!result.reason.empty()) {
                        result.reason += ". ";
                    }
                    if (!observation->price_verified) {
                        result.reason += "Формула price() Morpho не подтверждена на этом блоке";
                    } else if (!observed_forecast) {
                        result.reason += "Нет подтверждённой истории для прогноза TWAP";
                    } else if (!observation->risk) {
                        result.reason += "Нет подтверждённых расходов и условий погашения";
                    }
                }
            }
        }
        source.accept();
        const bool restored = journal.restoring();
        journal.append(result, oracle_value);
        if (!restored) console.append(result);
        std::cout << std::flush;
        if (!replay && settings.mode == "paper-trading" && !result.position.open) {
            break;
        }
    }
    if (replay && natural_end) {
        if (const auto last=engine.finish()) {
            const bool restored = journal.restoring();
            journal.append(*last);
            if (!restored) console.append(*last);
        }
    }
    source.finish();
    const auto report = journal.finish();
    if (source.checkpoint) lease.finish();
    console.finish(report, engine.position());
    write_report(std::cout, report);
    return 0;
}

}  // namespace

int run_network(const RunSettings& settings) {
    try {
        return run_market(settings, false);
    } catch (const Stopped&) {
        return 0;
    }
}

int replay_recording(const RunSettings& settings) {
    try {
        return run_market(settings, true);
    } catch (const Stopped&) {
        return 0;
    }
}

}  // namespace defi_risk
