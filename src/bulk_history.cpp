/// @file
/// @brief FR-DATA-01/06. Проверка проекции цен газа SQD по независимому архивному RPC.
#include "bulk_history.hpp"
#include "run_backtest.hpp"
#include <curl/curl.h>
#include <algorithm>
#include <array>
#include <charconv>
#include <chrono>
#include <deque>
#include <iostream>
#include <limits>
#include <set>
#include <stdexcept>

namespace defi_risk {
namespace {
constexpr std::uint64_t kWindow = 64;
constexpr std::size_t kMaxBytes = 16 * 1024 * 1024;
constexpr auto kPortal = "https://portal.sqd.dev/datasets/ethereum-mainnet/finalized-stream";

void require(bool valid, const char* message) {
    if (!valid) throw std::invalid_argument(message);
}

std::string checked_hex(std::string value, bool hash) {
    require(value.starts_with("0x") && value.size() >= 3 && value.size() <= 66 &&
                (hash ? value.size() == 66 : (value.size() == 3 || value[2] != '0')) &&
                value.find_first_not_of("0123456789abcdefABCDEF", 2) == std::string::npos,
            "Некорректный хеш или цена газа в ответе");
    for (auto& c : value) {
        if (c >= 'A' && c <= 'F') c = static_cast<char>(c - 'A' + 'a');
    }
    return value;
}

std::uint64_t number(std::string_view text, bool hex) {
    if (hex) {
        require(text.starts_with("0x"), "Ожидается шестнадцатеричное число Ethereum");
        text.remove_prefix(2);
    }
    std::uint64_t n{};
    const auto [end, ec] = std::from_chars(text.data(), text.data() + text.size(), n, hex ? 16 : 10);
    require(ec == std::errc{} && end == text.data() + text.size(), "Некорректное число в заголовке");
    return n;
}

std::string quantity(std::uint64_t n) {
    std::array<char, 16> digits{};
    auto end = std::to_chars(digits.data(), digits.data() + digits.size(), n, 16).ptr;
    return "0x" + std::string(digits.data(), end);
}

class PortalUnavailable : public RpcError {
public:
    PortalUnavailable(std::string message, std::chrono::seconds wait)
        : RpcError(std::move(message)), wait(wait) {}
    std::chrono::seconds wait;
};

std::size_t receive(char* data, std::size_t size, std::size_t count, void* context) noexcept {
    auto& out = *static_cast<std::string*>(context);
    if (size && count > (kMaxBytes - out.size()) / size) return 0;
    try {
        out.append(data, size * count);
        return size * count;
    } catch (...) {
        return 0;
    }
}

int progress(void*, curl_off_t, curl_off_t, curl_off_t, curl_off_t) noexcept {
    return stop_requested() ? 1 : 0;
}

std::string fetch_prices(std::uint64_t first, std::uint64_t last) {
    static const auto init = curl_global_init(CURL_GLOBAL_DEFAULT);
    if (init != CURLE_OK) throw RpcError("Не удалось инициализировать HTTPS для SQD");
    std::unique_ptr<CURL, decltype(&curl_easy_cleanup)> http(curl_easy_init(), curl_easy_cleanup);
    std::unique_ptr<curl_slist, decltype(&curl_slist_free_all)> headers(
        curl_slist_append(nullptr, "Content-Type: application/json"), curl_slist_free_all);
    if (!http || !headers) throw RpcError("Не удалось создать клиент SQD");
    auto set = [&](CURLoption option, auto value) {
        if (curl_easy_setopt(http.get(), option, value) != CURLE_OK)
            throw RpcError("Ошибка настройки HTTPS для SQD");
    };
    const std::string query = "{\"type\":\"evm\",\"fromBlock\":" + std::to_string(first) +
        ",\"toBlock\":" + std::to_string(last) +
        R"(,"includeAllBlocks":true,"fields":{"block":{"number":true,"hash":true,"parentHash":true,"timestamp":true,"baseFeePerGas":true},"transaction":{"hash":true,"transactionIndex":true,"gasPrice":true}},"transactions":[{}]})";
    std::string response;
    set(CURLOPT_URL, kPortal);
    set(CURLOPT_PROTOCOLS_STR, "https");
    set(CURLOPT_HTTPHEADER, headers.get());
    set(CURLOPT_POSTFIELDS, query.c_str());
    set(CURLOPT_ACCEPT_ENCODING, "");
    set(CURLOPT_USERAGENT, "defi-risk-engine");
    set(CURLOPT_CONNECTTIMEOUT, 5L);
    set(CURLOPT_TIMEOUT, 25L);
    set(CURLOPT_NOSIGNAL, 1L);
    set(CURLOPT_WRITEFUNCTION, receive);
    set(CURLOPT_WRITEDATA, &response);
    set(CURLOPT_NOPROGRESS, 0L);
    set(CURLOPT_XFERINFOFUNCTION, progress);
    const auto result = curl_easy_perform(http.get());
    long status{};
    curl_easy_getinfo(http.get(), CURLINFO_RESPONSE_CODE, &status);
    if (result != CURLE_OK || status != 200) {
        curl_off_t delay{};
        curl_easy_getinfo(http.get(), CURLINFO_RETRY_AFTER, &delay);
        const auto reason = result == CURLE_OK ? "SQD HTTP " + std::to_string(status)
                                                : std::string("SQD: ") + curl_easy_strerror(result);
        throw PortalUnavailable(reason, std::chrono::seconds(std::clamp<curl_off_t>(delay, 10, 86400)));
    }
    return response;
}

struct Header {
    std::uint64_t height{}, timestamp{};
    std::string hash, parent, base_fee;
    std::vector<std::string> hashes;
};

Header header(const JsonDocument& json, bool portal) {
    const std::string prefix = portal ? "$.header." : "$.";
    const auto field = [&](const char* name) { return prefix + name; };
    Header h;
    h.height = portal ? number(json.value(field("number")), false) : number(json.text(field("number")), true);
    h.timestamp = portal ? number(json.value(field("timestamp")), false) : number(json.text(field("timestamp")), true);
    h.hash = checked_hex(json.text(field("hash")), true);
    h.parent = checked_hex(json.text(field("parentHash")), true);
    h.base_fee = checked_hex(json.text(field("baseFeePerGas")), false);
    return h;
}

bool same_header(const Header& a, const Header& b) {
    return a.height == b.height && a.hash == b.hash && a.parent == b.parent &&
           a.timestamp == b.timestamp && a.base_fee == b.base_fee;
}

struct GasBlock {
    Header header;
    std::vector<std::string> prices;

    std::string projection() const {
        std::string out = "{\"_dre_projection\":\"gas-transactions-v1\",\"hash\":\"" + header.hash +
            "\",\"parentHash\":\"" + header.parent + "\",\"number\":\"" + quantity(header.height) +
            "\",\"timestamp\":\"" + quantity(header.timestamp) + "\",\"baseFeePerGas\":\"" +
            header.base_fee + "\",\"transactions\":[";
        for (std::size_t i = 0; i < prices.size(); ++i) {
            if (i) out.push_back(',');
            out += "{\"hash\":\"" + header.hashes[i] + "\",\"transactionIndex\":\"" + quantity(i) +
                   "\",\"gasPrice\":\"" + prices[i] + "\"}";
        }
        return out + "]}";
    }
};

GasBlock gas_block(std::string_view line, bool portal) {
    JsonDocument json(line);
    require(portal || !json.contains("$._dre_projection"), "Для независимой сверки нужен полный блок Ethereum RPC");
    GasBlock b{header(json, portal), {}};
    // SQD может опустить пустой массив. Список хешей блока затем сверяется с Ethereum.
    if (portal && !json.contains("$.transactions")) return b;
    b.header.hashes = json.texts("$.transactions", "$.hash");
    b.prices = json.texts("$.transactions", "$.gasPrice");
    const auto indices = portal ? json.integer_texts("$.transactions", "$.transactionIndex")
                                : json.texts("$.transactions", "$.transactionIndex");
    for (std::size_t i = 0; i < indices.size(); ++i) {
        require(number(indices[i], !portal) == i, "Изменён порядок транзакций блока");
        b.header.hashes[i] = checked_hex(std::move(b.header.hashes[i]), true);
        b.prices[i] = checked_hex(std::move(b.prices[i]), false);
    }
    return b;
}

std::vector<GasBlock> window(std::string_view raw, std::uint64_t first, std::uint64_t last) {
    require(raw.size() <= kMaxBytes, "Ответ SQD превысил лимит памяти");
    std::vector<GasBlock> blocks;
    while (!raw.empty()) {
        const auto boundary = raw.find('\n');
        const auto line = raw.substr(0, boundary);
        if (!line.empty() && line != "\r") {
            auto block = gas_block(line, true);
            require(blocks.size() <= last - first && block.header.height == first + blocks.size(),
                    "Пропуск, повтор или лишний блок в выборке SQD");
            require(blocks.empty() || (block.header.parent == blocks.back().header.hash &&
                                       block.header.timestamp > blocks.back().header.timestamp),
                    "Разорвана цепочка заголовков SQD");
            blocks.push_back(std::move(block));
        }
        if (boundary == raw.npos) break;
        raw.remove_prefix(boundary + 1);
    }
    require(!blocks.empty(), "Пустая выборка SQD");
    return blocks;
}
}  // namespace

/// Состояние чтения одного финализированного диапазона.
struct BulkHistory::State {
    EthereumRpc& upstream; ///< Независимый клиент для сверки цен начального блока.
    std::uint64_t first; ///< Нижняя включённая высота периода.
    std::uint64_t last; ///< Верхняя включённая высота периода.
    Fetch fetch; ///< Получает выборку строк NDJSON по включённым границам.
    std::deque<Header> observed; ///< Недавние заголовки Ethereum со списками хешей.
    std::vector<GasBlock> blocks; ///< Текущая проверяемая выборка портала.
    std::optional<std::uint64_t> failed_through; ///< Последняя высота диапазона, переданного обычному RPC.
    std::chrono::steady_clock::time_point retry_after{}; ///< Ближайшее разрешённое обращение к SQD.

    /// Создаёт читатель заданного диапазона с запасным архивным узлом.
    State(EthereumRpc& rpc, std::uint64_t begin, std::uint64_t end, Fetch reader)
        : upstream(rpc), first(begin), last(end), fetch(reader ? std::move(reader) : fetch_prices) {}

    /// Проверяет, входит ли высота в уже загруженный префикс выборки.
    bool covers(std::uint64_t height) const {
        return !blocks.empty() && blocks.front().header.height <= height && height <= blocks.back().header.height;
    }
};

BulkHistory::BulkHistory(EthereumRpc& upstream, std::uint64_t first, std::uint64_t last, Fetch fetch)
    : state_(std::make_unique<State>(upstream, first, last, std::move(fetch))) {
    require(first <= last, "Пустой диапазон массовой истории");
}
BulkHistory::~BulkHistory() = default;

void BulkHistory::observe_header(std::uint64_t height, std::string_view raw) {
    auto& s = *state_;
    if (height < s.first || height > s.last) return;
    try {
        JsonDocument json(raw);
        auto h = header(json, false);
        require(h.height == height, "Высота заголовка Ethereum расходится с запросом");
        h.hashes = json.texts("$.transactions", "$");
        for (auto& hash : h.hashes) hash = checked_hex(std::move(hash), true);
        require(std::set<std::string>(h.hashes.begin(), h.hashes.end()).size() == h.hashes.size(),
                "Повтор хеша транзакции Ethereum");
        if (s.observed.size() == 8) s.observed.pop_front();
        s.observed.push_back(std::move(h));
    } catch (const std::invalid_argument&) {
        // Заголовок без независимого списка транзакций оставляет запрос обычному RPC.
    }
}

std::optional<std::string> BulkHistory::read(std::string_view method, std::string_view params) {
    if (method != "eth_getBlockByHash" || stop_requested()) return {};
    auto& s = *state_;
    std::uint64_t height{};
    std::uint64_t end{};
    try {
        JsonDocument args(params);
        if (args.size("$") != 2 || args.value("$[1]") != "true") return {};
        const auto hash = checked_hex(args.text("$[0]"), true);
        auto found = std::find_if(s.observed.rbegin(), s.observed.rend(), [&](const Header& h) { return h.hash == hash; });
        if (found == s.observed.rend() || found->hashes.empty()) return {};
        height = found->height;
        end = height + std::min(kWindow - 1, s.last - height);
        if ((s.failed_through && height <= *s.failed_through) || std::chrono::steady_clock::now() < s.retry_after)
            return {};
        if (!s.covers(height)) {
            auto candidate = window(s.fetch(height, end), height, end);
            const auto& anchor = candidate.front();
            require(same_header(anchor.header, *found) && anchor.header.hashes == found->hashes,
                    "Первый блок SQD расходится с заголовком Ethereum");
            const auto independent = gas_block(s.upstream.request("eth_getBlockByHash", params), false);
            require(same_header(anchor.header, independent.header) && anchor.header.hashes == independent.header.hashes &&
                    anchor.prices == independent.prices, "Цены газа из SQD расходятся с полным блоком Ethereum RPC");
            s.blocks = std::move(candidate);
        }
        const auto& b = s.blocks.at(height - s.blocks.front().header.height);
        require(same_header(b.header, *found) && b.header.hashes == found->hashes,
                "Транзакции или заголовок SQD расходятся с Ethereum RPC");
        return b.projection();
    } catch (const std::bad_alloc&) {
        throw;
    } catch (const std::exception& error) {
        if (height != 0 || end != 0) s.failed_through = end;
        s.blocks.clear();
        const auto* outage = dynamic_cast<const PortalUnavailable*>(&error);
        if (outage) s.retry_after = std::chrono::steady_clock::now() + outage->wait;
        if (!stop_requested()) std::cerr << "Переход с SQD на архивный RPC. " << error.what() << '\n';
        return {};
    }
}
}  // namespace defi_risk
