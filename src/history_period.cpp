/// @file
/// @brief FR-MODE-01/05, FR-DATA-01/06. Выбор исторического интервала до загрузки.
#include "history_period.hpp"
#include "run_settings.hpp"
#include "run_backtest.hpp"
#include <algorithm>
#include <charconv>
#include <chrono>
#include <iostream>
#include <limits>
#include <map>
#include <thread>
#include <vector>

namespace defi_risk {
namespace {
int digits(std::string_view date, std::size_t at, std::size_t length) {
    const auto part = date.substr(at, length);
    int number{};
    const auto [end, error] = std::from_chars(part.data(), part.data() + part.size(), number);
    if (error != std::errc{} || end != part.data() + part.size() ||
        part.find_first_not_of("0123456789") != part.npos)
        throw std::invalid_argument("Историческая дата должна иметь формат YYYY-MM-DD UTC");
    return number;
}
std::int64_t utc_time(std::string_view value) {
    const bool with_time = value.size() == 20;
    if ((!with_time && value.size() != 10) || value[4] != '-' || value[7] != '-' ||
        (with_time && (value[10] != 'T' || value[13] != ':' || value[16] != ':' || value[19] != 'Z')))
        throw std::invalid_argument("Укажите границу UTC в формате YYYY-MM-DD или YYYY-MM-DDTHH:MM:SSZ");
    using namespace std::chrono;
    const year_month_day date{year{digits(value, 0, 4)}, month{static_cast<unsigned>(digits(value, 5, 2))},
                              day{static_cast<unsigned>(digits(value, 8, 2))}};
    if (!date.ok())
        throw std::invalid_argument("Несуществующая историческая дата " + std::string(value));
    const auto midnight = duration_cast<seconds>(sys_days{date}.time_since_epoch()).count();
    if (!with_time)
        return midnight;
    const auto h = digits(value, 11, 2);
    const auto m = digits(value, 14, 2);
    const auto s = digits(value, 17, 2);
    if (h > 23 || m > 59 || s > 59)
        throw std::invalid_argument("Несуществующее время UTC " + std::string(value));
    return midnight + 3600 * h + 60 * m + s;
}
std::string quantity(std::uint64_t number) {
    char digits[16];
    const auto result = std::to_chars(digits, digits + sizeof digits, number, 16);
    return "0x" + std::string(digits, result.ptr);
}
std::uint64_t parse_quantity(std::string_view value) {
    if (!value.starts_with("0x") || value.size() < 3 || (value.size() > 3 && value[2] == '0'))
        throw std::invalid_argument("Неверное целое в заголовке Ethereum");
    value.remove_prefix(2);
    std::uint64_t number{};
    const auto [end, error] = std::from_chars(value.data(), value.data() + value.size(), number, 16);
    if (error != std::errc{} || end != value.data() + value.size())
        throw std::invalid_argument("Неверное целое в заголовке Ethereum");
    return number;
}
std::string hex_bytes(std::string value, std::size_t bytes) {
    if (!value.starts_with("0x") || value.size() != 2 + 2 * bytes ||
        value.find_first_not_of("0123456789abcdefABCDEF", 2) != std::string::npos)
        throw std::invalid_argument("Некорректная длина или символы шестнадцатеричного аргумента Ethereum");
    std::transform(value.begin() + 2, value.end(), value.begin() + 2,
                   [](char c) { return c >= 'A' && c <= 'F' ? static_cast<char>(c - 'A' + 'a') : c; });
    return value;
}
BlockRef header(EthereumRpc& rpc, std::string_view tag) {
    JsonDocument block(rpc.request("eth_getBlockByNumber", "[" + json_string(tag) + ",false]"));
    const auto number = parse_quantity(block.text("$.number"));
    if (tag.starts_with("0x") && number != parse_quantity(tag))
        throw std::invalid_argument("Узел прислал заголовок другой высоты");
    const auto t = parse_quantity(block.text("$.timestamp"));
    if (t > static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max()))
        throw std::invalid_argument("Время блока вне диапазона");
    return {number, hex_bytes(block.text("$.hash"), 32), hex_bytes(block.text("$.parentHash"), 32),
            static_cast<std::int64_t>(t)};
}
std::string token_word(std::string_view address) {
    return std::string(24, '0') + std::string(address.substr(2));
}
std::string read_words(EthereumRpc& rpc, const BlockRef& head, std::string_view address,
                       const std::string& input, std::size_t count) {
    const std::string args = "[{\"to\":" + json_string(address) + ",\"data\":" + json_string(input) +
                             "},{\"blockHash\":" + json_string(head.hash) + ",\"requireCanonical\":true}]";
    return hex_bytes(JsonDocument(rpc.request("eth_call", args)).text("$"), count * 32).substr(2);
}
}

HistoryPeriod HistoryPeriod::from_dates(std::string_view first, std::string_view until) {
    HistoryPeriod period{utc_time(first), utc_time(until)};
    if (period.end <= period.begin)
        throw std::invalid_argument("end_date должна быть позже start_date");
    return period;
}

EthereumRpc archive_endpoints(std::string_view endpoints) {
    using Nodes = std::vector<std::unique_ptr<EthereumRpc>>;
    auto nodes = std::make_shared<Nodes>();
    do {
        const auto comma = endpoints.find(',');
        nodes->push_back(std::make_unique<EthereumRpc>(std::string(endpoints.substr(0, comma))));
        if (comma == endpoints.npos)
            break;
        endpoints.remove_prefix(comma + 1);
    } while (true);
    auto last_good = std::make_shared<std::map<std::string, std::size_t>>();
    using Clock = std::chrono::steady_clock;
    auto ready_at = std::make_shared<std::vector<Clock::time_point>>(nodes->size());
    // На каждом реальном endpoint проверяем сеть до первого чтения состояния.
    auto mainnet = std::make_shared<std::vector<int>>(nodes->size(), 0);
    auto attempt = [nodes, last_good, ready_at, mainnet](std::string key, auto read) {
        auto& preferred = (*last_good)[std::move(key)];
        std::string failures;
        for (unsigned round = 0; round < 2; ++round) {
            auto earliest = Clock::time_point::max();
            for (std::size_t i = 0; i < nodes->size(); ++i) {
                const auto index = (preferred + i) % nodes->size();
                auto& available = ready_at->at(index);
                if (available > Clock::now()) {
                    earliest = std::min(earliest, available);
                    continue;
                }
                try {
                    auto& chain = mainnet->at(index);
                    auto& node = *nodes->at(index);
                    if (chain == 0)
                        chain = JsonDocument(node.request("eth_chainId", "[]")).text("$") == "0x1" ? 1 : -1;
                    if (chain < 0)
                        throw RpcError("Этот RPC подключён к другой сети");
                    auto result = read(node);
                    preferred = index;
                    return result;
                } catch (const ContractRevert&) {
                    throw;
                } catch (const RpcRateLimited& limit) {
                    available = Clock::now() + std::chrono::seconds(std::min(86400L, limit.retry_seconds()));
                    earliest = std::min(earliest, available);
                    failures += std::string(limit.what()) + " ";
                } catch (const RpcError& error) {
                    if (stop_requested())
                        throw;
                    if (!failures.empty())
                        failures += "; ";
                    failures += error.what();
                }
            }
            if (round || earliest == Clock::time_point::max() ||
                earliest - Clock::now() > std::chrono::seconds(60))
                break;
            while (Clock::now() < earliest && !stop_requested())
                std::this_thread::sleep_for(std::chrono::milliseconds(100));
            if (stop_requested())
                throw RpcError("Сбор истории остановлен");
        }
        throw RpcError("Указанные RPC-узлы не выполнили чтение: " + failures);
    };
    return EthereumRpc(
        [attempt](std::string_view method, std::string_view params) {
            return attempt(std::string(method), [&](EthereumRpc& node) {
                auto response = node.request(method, params);
                if (response == "null")
                    throw RpcError(std::string(method) + ": данные отсутствуют на узле");
                validate_pinned_reply(method, params, response);
                return response;
            });
        },
        [attempt](const auto& calls) {
            return attempt("batch/" + calls.front().first, [&](EthereumRpc& node) {
                auto replies = node.batch(calls);
                if (std::find(replies.begin(), replies.end(), "null") != replies.end())
                    throw RpcError("В пакетном чтении нет одного из архивных ответов");
                for (std::size_t i = 0; i < calls.size(); ++i)
                    validate_pinned_reply(calls[i].first, calls[i].second, replies[i]);
                return replies;
            });
        });
}

HistoryRange locate_history(EthereumRpc& rpc, HistoryPeriod period) {
    if (JsonDocument(rpc.request("eth_chainId", "[]")).text("$") != "0x1")
        throw std::invalid_argument("Для архивной проверки нужен Ethereum mainnet");
    const auto latest = header(rpc, "finalized");
    const auto genesis = header(rpc, "0x0");
    if (period.begin < genesis.timestamp || period.end > latest.timestamp || period.begin >= period.end)
        throw std::invalid_argument("Интервал выходит за доступную финализированную историю Ethereum");
    std::map<std::uint64_t, BlockRef> cache{{genesis.number, genesis}, {latest.number, latest}};
    auto at = [&](std::uint64_t n) -> const BlockRef& {
        if (auto found = cache.find(n); found != cache.end())
            return found->second;
        return cache.emplace(n, header(rpc, quantity(n))).first->second;
    };
    auto bound = [&](std::int64_t time, const BlockRef& lower) {
        auto lo = lower.number;
        auto hi = latest.number;
        if (at(lo).timestamp >= time)
            hi = lo;
        // На PoS-истории эта подсказка часто охватывает короткий период одним
        // чтением. Её проверяем по времени, поэтому пропущенные слоты допустимы.
        if (lo != hi && lower.number != genesis.number) {
            const auto slots = static_cast<std::uint64_t>((time - lower.timestamp + 11) / 12);
            const auto guess = lo + std::min(slots, hi - lo);
            if (at(guess).timestamp >= time)
                hi = guess;
            else
                lo = guess;
        }
        // Регулярное время слотов позволяет быстро сузить интервал. В истории
        // с нерегулярными блоками после восьми уточнений действует двоичный поиск.
        unsigned attempts = 0;
        while (lo + 1 < hi) {
            const auto span = hi - lo;
            auto next = lo + span / 2;
            if (attempts == 0 && lo == genesis.number) {
                const auto slots = static_cast<std::uint64_t>((at(hi).timestamp - time) / 12);
                if (slots > 0 && slots < span)
                    next = hi - slots;
            } else if (attempts < 8) {
                const auto dt = at(hi).timestamp - at(lo).timestamp;
                if (dt <= 0)
                    throw std::invalid_argument("Неверный порядок времени заголовков Ethereum");
                const long double fraction = static_cast<long double>(time - at(lo).timestamp) / dt;
                const auto offset = static_cast<std::uint64_t>(fraction * span);
                next = lo + std::clamp(offset, std::uint64_t{1}, span - 1);
            }
            const auto timestamp = at(next).timestamp;
            if (timestamp < time)
                lo = next;
            else
                hi = next;
            ++attempts;
        }
        const auto hit = at(hi);
        if (hit.timestamp < time)
            throw std::invalid_argument("Не найден блок для указанной даты");
        if (hi > 0) {
            const auto& prev = at(hi - 1);
            if (prev.timestamp >= time || prev.hash != hit.parent_hash)
                throw std::invalid_argument("Расхождение канонических заголовков на границе даты");
        }
        return hit;
    };
    const auto first = bound(period.begin, genesis);
    const auto after = bound(period.end, first);
    if (first.number >= after.number)
        throw std::invalid_argument("В периоде нет блоков");
    return {first, at(after.number - 1), after};
}

void verify_history_chain(EthereumRpc& archived, const HistoryRange& range, HistoryPeriod period) {
    if (range.first.number == 0 || range.after.number <= range.first.number ||
        range.last.number != range.after.number - 1)
        throw std::invalid_argument("Неверные границы высот архива");
    auto previous = header(archived, quantity(range.first.number - 1));
    if (previous.timestamp >= period.begin)
        throw std::invalid_argument("Пропущено начало выбранного периода");
    for (auto number = range.first.number;; ++number) {
        const auto block = header(archived, quantity(number));
        if (block.parent_hash != previous.hash || block.timestamp <= previous.timestamp)
            throw std::invalid_argument("Разрыв цепочки архива на блоке " + std::to_string(number));
        if ((number == range.first.number && block != range.first) ||
            (number == range.last.number && block != range.last))
            throw std::invalid_argument("Хеш границы периода изменился во время сбора");
        if (number == range.after.number) {
            if (block != range.after || block.timestamp < period.end)
                throw std::invalid_argument("Пропущен конец выбранного периода");
            return;
        }
        if (block.timestamp < period.begin || block.timestamp >= period.end)
            throw std::invalid_argument("В архив попал блок за пределами выбранного периода");
        previous = block;
    }
}

void check_history_market(EthereumRpc& rpc, const HistoryRange& range, std::string_view market) {
    constexpr std::string_view morpho = "0xbbbbbbbbbb9cc5e90e3b3af64bdaf62c37eeffcb";
    constexpr std::string_view pool = "0x87870bca3f3fd6335c3f4ce8392d69350b4fa4e2";
    constexpr std::string_view usdc = "0xa0b86991c6218b36c1d19d4a2e9eb0ce3606eb48";
    const std::string zero(64, '0');
    auto check_maturity = [&](const BlockRef& head, const std::string& token) {
        if (head.number != range.first.number)
            return;
        const auto expiry = read_words(rpc, head, token, "0xe184c9be", 1);
        const auto first_digit = expiry.find_first_not_of('0');
        const auto significant = first_digit == expiry.npos ? std::string("0") : expiry.substr(first_digit);
        if (parse_quantity("0x" + significant) <= static_cast<std::uint64_t>(head.timestamp))
            throw std::invalid_argument("К началу выбранного периода срок PT уже истёк");
    };
    for (const auto& head : {range.first, range.last}) {
        if (market.starts_with("aave-v3:")) {
            const auto token = hex_bytes(std::string(market.substr(8)), 20);
            const auto collateral = read_words(rpc, head, pool, "0x35ea6a75" + token_word(token), 15);
            const auto loan = read_words(rpc, head, pool, "0x35ea6a75" + token_word(usdc), 15);
            if (collateral.substr(8 * 64, 64) != zero && loan.substr(10 * 64, 64) != zero) {
                check_maturity(head, token);
                continue;
            }
        } else {
            const auto id = hex_bytes(std::string(market), 32).substr(2);
            const auto params = read_words(rpc, head, morpho, "0x2c3c9157" + id, 5);
            if (params.substr(0, 64) == token_word(usdc) && params.substr(64, 64) != zero &&
                params.substr(128, 64) != zero) {
                const auto state = read_words(rpc, head, morpho, "0x5c60e39a" + id, 6);
                if (state.substr(4 * 64, 64) != zero) {
                    check_maturity(head, "0x" + params.substr(64 + 24, 40));
                    continue;
                }
            }
        }
        throw std::invalid_argument("Рынок PT/USDC недоступен на блоке " + std::to_string(head.number));
    }
}

int check_history(const std::filesystem::path& path) {
    const auto settings = read_settings(path);
    if (settings.mode != "backtest" || settings.rpc.empty() || !settings.period)
        throw std::invalid_argument(
            "Для проверки укажите mode=backtest, rpc, start_date и end_date в конфиге");
    auto rpc = archive_endpoints(settings.rpc);
    const auto range = locate_history(rpc, *settings.period);
    check_history_market(rpc, range, settings.market);
    std::cout
        << "Период UTC [" << settings.period->begin << ", " << settings.period->end << "). Блоки "
        << range.first.number << "–" << range.last.number << ", всего "
        << range.after.number - range.first.number << ".\n"
        << "Рынок доступен на обеих границах. Покрытие данных внутри периода проверяется при загрузке.\n";
    return 0;
}
}
