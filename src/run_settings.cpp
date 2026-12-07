/// @file
/// @brief FR-MODE-05, FR-POS-04. Минимальный формат конфигурации.
#include "run_settings.hpp"
#include <algorithm>
#include <charconv>
#include <cmath>
#include <fstream>
#include <limits>
#include <set>
#include <stdexcept>
#include <vector>

namespace defi_risk {
namespace {
std::string trim(const std::string& s) {
    const auto start = s.find_first_not_of(" \t\r");
    return start == std::string::npos ? "" : s.substr(start, s.find_last_not_of(" \t\r") - start + 1);
}
UInt256 usdc(const std::string& value) {
    const auto point = value.find('.');
    auto digits = value.substr(0, point);
    auto fraction = point == std::string::npos ? "" : value.substr(point + 1);
    if (digits.empty() || fraction.size() > 6 || digits.find_first_not_of("0123456789") != std::string::npos
        || fraction.find_first_not_of("0123456789") != std::string::npos)
        throw std::invalid_argument("capital: положительное число USDC, до 6 знаков после точки");
    fraction.resize(6, '0');
    UInt256 amount;
    try {
        amount = UInt256(digits + fraction);
    } catch (const std::invalid_argument&) {
        throw std::invalid_argument("capital: диапазон в минимальных единицах USDC от 1 до 2^256−1");
    }
    if (amount == 0) throw std::invalid_argument("capital: требуется значение > 0");
    return amount;
}
}

double finite_number(const std::string& value, const std::string& parameter, const std::string& expectation) {
    double v{};
    auto [end, error] = std::from_chars(value.data(), value.data() + value.size(), v);
    if (error != std::errc{} || end != value.data() + value.size() || !std::isfinite(v))
        throw std::invalid_argument(parameter + ": " + expectation);
    return v;
}
std::map<std::string, std::string> read_fields(const std::filesystem::path& path) {
    std::ifstream file(path);
    if (!file) throw std::invalid_argument("Не удалось открыть " + path.string());
    std::map<std::string,std::string> result;
    for (std::string line; std::getline(file, line);) {
        line = trim(line);
        if (line.empty() || line.front() == '#') continue;
        auto pos = line.find('=');
        auto key = trim(line.substr(0, pos));
        if (pos == std::string::npos || key.empty()) throw std::invalid_argument("Ожидается имя=значение");
        auto value = trim(line.substr(pos + 1));
        if (value.empty() || !result.emplace(key, value).second)
            throw std::invalid_argument(key + ": пустое или повторное поле");
    }
    if (file.bad()) throw std::runtime_error("Сбой чтения " + path.string());
    return result;
}
void require_distinct_paths(const std::filesystem::path& input, const std::filesystem::path& output) {
    if (input.empty() || output.empty()) return;
    if (std::filesystem::weakly_canonical(input) == std::filesystem::weakly_canonical(output) ||
        (std::filesystem::exists(input) && std::filesystem::exists(output) &&
         std::filesystem::equivalent(input, output)))
        throw std::invalid_argument("Входной и выходной файлы должны различаться: " + input.string());
}

RunSettings read_settings(const std::filesystem::path& path) {
    const auto fields = read_fields(path);
    const std::set<std::string> names{"mode","market","account","rpc","capital","target","depeg",
        "epsilon","dataset","journal","recording","start_date","end_date","history_bulk","interval_minutes","twap_horizon_seconds","twap_paths","twap_seed"};
    for (const auto& [k,v] : fields)
        if (!names.contains(k)) throw std::invalid_argument(k + ": неизвестный параметр");
    auto get = [&](const std::string& key) -> std::string {
        if (!fields.contains(key)) throw std::invalid_argument(key + ": обязательный параметр");
        return fields.at(key);
    };
    auto fraction = [&](const std::string& key, double fallback) {
        if (!fields.contains(key)) return fallback;
        const bool positive = key == "epsilon";
        const std::string range = positive ? "диапазон (0,1)" : "диапазон [0,1)";
        const auto v = finite_number(get(key), key, range);
        if (v < 0 || v >= 1 || (positive && v == 0)) throw std::invalid_argument(key + ": " + range);
        return v;
    };
    auto unsigned_setting = [&](const std::string& key, std::uint64_t fallback,
                                std::uint64_t minimum, std::uint64_t maximum) {
        if (!fields.contains(key)) return fallback;
        const auto& text = fields.at(key);
        std::uint64_t value{};
        const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), value);
        if (error != std::errc{} || end != text.data() + text.size() || value < minimum || value > maximum)
            throw std::invalid_argument(key + ": целое в диапазоне [" + std::to_string(minimum) + "," +
                                        std::to_string(maximum) + "]");
        return value;
    };
    RunSettings s;
    s.mode = get("mode"); s.market = get("market");
    if (s.mode != "backtest" && s.mode != "paper-trading" && s.mode != "live")
        throw std::invalid_argument("mode: допустимы backtest, paper-trading, live");
    if (s.market.find(',') != std::string::npos) throw std::invalid_argument("market: требуется один рынок");
    if (s.mode != "live") s.capital = usdc(get("capital"));
    else {
        s.account = get("account");
        if (s.account.size() != 42 || s.account.substr(0,2) != "0x" ||
            s.account.find_first_not_of("0123456789abcdefABCDEF",2) != std::string::npos)
            throw std::invalid_argument("account: ожидается адрес Ethereum");
    }
    if (fields.contains("start_date") || fields.contains("end_date")) {
        if (s.mode != "backtest" || fields.contains("recording"))
            throw std::invalid_argument("start_date и end_date доступны для исторического backtest с dataset");
        s.period = HistoryPeriod::from_dates(get("start_date"),get("end_date"));
    }
    if (s.mode == "backtest") {
        if (fields.contains("rpc")) s.rpc = get("rpc");
        if (fields.contains("dataset") && fields.contains("recording"))
            throw std::invalid_argument("dataset, recording: выберите один источник backtest");
        if (!fields.contains("recording")) s.dataset = path.parent_path() / get("dataset");
    } else s.rpc = get("rpc");
    if (fields.contains("history_bulk")) {
        if (!s.period || get("history_bulk") != "sqd")
            throw std::invalid_argument("history_bulk=sqd применяется при сборе заданного периода backtest");
        s.bulk_history = true;
    }
    if (fields.contains("recording")) s.recording = path.parent_path() / get("recording");
    s.journal = fields.contains("journal") ? std::filesystem::path(get("journal")) : "decisions.jsonl.gz";
    s.target = fraction("target", .8); s.epsilon = fraction("epsilon", s.epsilon);
    // Время моделируется в double, число путей в расчёте вероятности тоже переводится в double.
    constexpr auto kMaxExactInteger = std::uint64_t{1} << std::numeric_limits<double>::digits;
    const auto max_paths = std::min<std::uint64_t>(kMaxExactInteger, std::vector<double>{}.max_size());
    s.twap_horizon_seconds = static_cast<std::int64_t>(unsigned_setting(
        "twap_horizon_seconds", s.twap_horizon_seconds, 1, kMaxExactInteger));
    s.twap_paths = static_cast<std::size_t>(unsigned_setting("twap_paths", s.twap_paths, 1, max_paths));
    s.twap_seed = unsigned_setting("twap_seed", s.twap_seed, 0, std::numeric_limits<std::uint64_t>::max());
    s.has_depeg = fields.contains("depeg"); s.depeg = fraction("depeg", 0);
    if (fields.contains("interval_minutes")) {
        const std::string range = "целое в диапазоне [1,4294967295]";
        auto v = finite_number(get("interval_minutes"), "interval_minutes", range);
        if (v != std::floor(v) || v < 1 || v > 4294967295.)
            throw std::invalid_argument("interval_minutes: " + range);
        s.interval_minutes = static_cast<unsigned>(v);
    }
    require_distinct_paths(path, s.journal);
    require_distinct_paths(s.dataset, s.journal);
    require_distinct_paths(s.recording, s.journal);
    require_distinct_paths(path, s.recording);
    for (const std::string suffix : {".checkpoint.sqlite", ".source.sqlite"}) {
        const std::filesystem::path checkpoint = s.journal.string() + suffix;
        require_distinct_paths(path, checkpoint);
        require_distinct_paths(s.dataset, checkpoint);
        require_distinct_paths(s.recording, checkpoint);
        require_distinct_paths(s.journal, checkpoint);
    }
    return s;
}
}
