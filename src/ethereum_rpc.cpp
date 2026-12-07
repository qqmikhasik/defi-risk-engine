/// @file
/// @brief FR-DATA-01/02/06. HTTP(S) через libcurl, JSON через системную SQLite.
#include "ethereum_rpc.hpp"
#include "run_backtest.hpp"
#include <curl/curl.h>
#include <algorithm>
#include <array>
#include <climits>
#include <charconv>
#include <cstdint>
#include <limits>
#include <optional>

/// @cond INTERNAL
extern "C" {
struct sqlite3;
struct sqlite3_stmt;
unsigned char* SHA256(const unsigned char*, std::size_t, unsigned char*);
int sqlite3_open(const char*, sqlite3**);
int sqlite3_close(sqlite3*);
int sqlite3_prepare_v2(sqlite3*, const char*, int, sqlite3_stmt**, const char**);
int sqlite3_bind_text(sqlite3_stmt*, int, const char*, int, void (*)(void*));
int sqlite3_step(sqlite3_stmt*);
const unsigned char* sqlite3_column_text(sqlite3_stmt*, int);
int sqlite3_column_bytes(sqlite3_stmt*, int);
int sqlite3_finalize(sqlite3_stmt*);
}

/// @endcond

namespace defi_risk {
namespace {
using Db = std::unique_ptr<sqlite3, decltype(&sqlite3_close)>;
using Statement = std::unique_ptr<sqlite3_stmt, decltype(&sqlite3_finalize)>;

Db open_parser() {
    sqlite3* raw{};
    const int status = sqlite3_open(":memory:", &raw);
    Db owner(raw, sqlite3_close);
    if (status != 0)
        throw std::runtime_error("Не удалось открыть SQLite для разбора JSON");
    return owner;
}

std::optional<std::string> scalar(const char* sql, std::string_view json, std::string_view path = {}) {
    thread_local const Db parser = open_parser();
    sqlite3_stmt* raw{};
    const int status = sqlite3_prepare_v2(parser.get(), sql, -1, &raw, nullptr);
    Statement statement(raw, sqlite3_finalize);
    if (status != 0)
        throw std::runtime_error("Для разбора JSON требуется SQLite с JSON1 и операторами ->");
    auto bind = [&](int index, std::string_view input) {
        if (input.size() > INT_MAX || sqlite3_bind_text(raw, index, input.empty() ? "" : input.data(),
                                                        static_cast<int>(input.size()), nullptr) != 0)
            throw std::runtime_error("Не удалось передать JSON в SQLite");
    };
    bind(1, json);
    if (!path.empty())
        bind(2, path);
    if (sqlite3_step(raw) != 100)
        throw std::invalid_argument("Ошибка чтения JSON или пути к полю");
    const auto* value = sqlite3_column_text(raw, 0);
    if (!value)
        return {};
    return std::string(reinterpret_cast<const char*>(value), sqlite3_column_bytes(raw, 0));
}

constexpr std::size_t kResponseLimit = 32 * 1024 * 1024;
std::size_t receive(char* bytes, std::size_t size, std::size_t count, void* target) noexcept {
    auto& response = *static_cast<std::string*>(target);
    if (size != 0 && count > (kResponseLimit - response.size()) / size)
        return 0;
    const auto n = count * size;
    try {
        response.append(bytes, n);
        return n;
    } catch (...) {
        return 0;
    }
}

int progress(void*, curl_off_t, curl_off_t, curl_off_t, curl_off_t) noexcept {
    return stop_requested() ? 1 : 0;
}

void require_running() {
    if (stop_requested())
        throw RpcError("Чтение Ethereum остановлено пользователем");
}

void ensure_curl() {
    static const auto status = curl_global_init(CURL_GLOBAL_DEFAULT);
    if (status != CURLE_OK)
        throw RpcError("Не удалось инициализировать libcurl");
}

constexpr std::array<std::string_view, 10> kReadMethods{"eth_chainId",
                                                        "eth_blockNumber",
                                                        "eth_getBlockByNumber",
                                                        "eth_getBlockByHash",
                                                        "eth_getLogs",
                                                        "eth_call",
                                                        "eth_getCode",
                                                        "eth_getTransactionReceipt",
                                                        "eth_getTransactionByHash",
                                                        "eth_getStorageAt"};

template <class T> void set_option(CURL* easy, CURLoption option, T value) {
    if (curl_easy_setopt(easy, option, value) != CURLE_OK)
        throw RpcError("Не удалось настроить HTTP-клиент Ethereum");
}
}

JsonDocument::JsonDocument(std::string_view json) : json_(json) {
    if (scalar("SELECT json_valid(?1)", json_) != "1")
        throw std::invalid_argument("Источник вернул некорректный JSON");
}
std::string JsonDocument::text(std::string_view path) const {
    auto result =
        scalar("SELECT CASE WHEN json_type(?1,?2)='text' THEN json_extract(?1,?2) END", json_, path);
    if (!result)
        throw std::invalid_argument("В JSON нет обязательной строки " + std::string(path));
    return std::move(*result);
}
std::size_t JsonDocument::size(std::string_view path) const {
    const auto length =
        scalar("SELECT CASE WHEN json_type(?1,?2)='array' THEN json_array_length(?1,?2) END", json_, path);
    if (!length)
        throw std::invalid_argument("В JSON нет обязательного массива " + std::string(path));
    return static_cast<std::size_t>(std::stoull(*length));
}

void validate_pinned_reply(std::string_view method, std::string_view params, std::string_view raw) {
    if (method != "eth_getBlockByNumber" && method != "eth_getBlockByHash" && method != "dre_gasBlock" &&
        method != "eth_getTransactionReceipt")
        return;
    try {
        JsonDocument request(params), reply(raw);
        const auto key = request.text("$[0]");
        if (method == "eth_getBlockByNumber" && !key.starts_with("0x"))
            return;
        const auto actual = method == "eth_getBlockByNumber"        ? reply.text("$.number")
                            : method == "eth_getTransactionReceipt" ? reply.text("$.transactionHash")
                                                                    : reply.text("$.hash");
        if (actual != key)
            throw RpcError(std::string(method) + ": ответ не соответствует запрошенной высоте или хешу");
    } catch (const std::invalid_argument&) {
        throw RpcError(std::string(method) + ": неполный или некорректный архивный ответ");
    }
}

std::string sha256_hex(std::string_view input) {
    std::array<unsigned char, 32> digest{};
    if (!SHA256(reinterpret_cast<const unsigned char*>(input.data()), input.size(), digest.data()))
        throw std::runtime_error("Ошибка SHA-256");
    constexpr char hex[] = "0123456789abcdef";
    std::string out;
    out.reserve(64);
    for (auto byte : digest) {
        out += hex[byte >> 4];
        out += hex[byte & 15];
    }
    return out;
}
std::string JsonDocument::value(std::string_view path) const {
    auto result = scalar("SELECT ?1 -> ?2", json_, path);
    if (!result)
        throw std::invalid_argument("В JSON нет обязательного поля " + std::string(path));
    return std::move(*result);
}
std::vector<std::string> JsonDocument::texts(std::string_view array_path,
                                             std::string_view relative_path) const {
    return array_fields(array_path, relative_path, false);
}

std::vector<std::string> JsonDocument::integer_texts(std::string_view array_path,
                                                     std::string_view relative_path) const {
    return array_fields(array_path, relative_path, true);
}

std::vector<std::string> JsonDocument::array_fields(std::string_view array_path,
                                                    std::string_view relative_path, bool integer) const {
    const auto count = size(array_path);
    thread_local const Db parser = open_parser();
    constexpr auto sql = "SELECT CASE WHEN ?3='$' AND j.type=?4 THEN j.atom "
                         "WHEN j.type IN ('object','array') THEN CASE WHEN json_type(j.value,?3)=?4 "
                         "THEN json_extract(j.value,?3) END END FROM json_each(?1,?2) AS j";
    sqlite3_stmt* raw{};
    const int rc = sqlite3_prepare_v2(parser.get(), sql, -1, &raw, nullptr);
    Statement statement(raw, sqlite3_finalize);
    if (rc != 0)
        throw std::runtime_error("Не удалось подготовить разбор массива JSON");
    const auto bind = [&](int i, std::string_view v) {
        if (v.size() > INT_MAX ||
            sqlite3_bind_text(raw, i, v.data(), static_cast<int>(v.size()), nullptr) != 0)
            throw std::runtime_error("Не удалось передать путь к массиву JSON");
    };
    bind(1, json_);
    bind(2, array_path);
    bind(3, relative_path);
    bind(4, integer ? "integer" : "text");
    std::vector<std::string> out;
    out.reserve(count);
    int status{};
    while ((status = sqlite3_step(raw)) == 100) {
        const auto* item = sqlite3_column_text(raw, 0);
        if (!item)
            throw std::invalid_argument("Недопустимый тип поля элемента массива: " +
                                        std::string(relative_path));
        out.emplace_back(reinterpret_cast<const char*>(item), sqlite3_column_bytes(raw, 0));
    }
    if (status != 101 || out.size() != count)
        throw std::invalid_argument("Не удалось прочитать весь массив JSON");
    return out;
}

bool JsonDocument::contains(std::string_view path) const {
    return scalar("SELECT json_type(?1,?2)", json_, path).has_value();
}
std::string json_string(std::string_view input) {
    return scalar("SELECT json_quote(?1)", input).value();
}

/// @cond INTERNAL
struct EthereumRpc::Connection {
    std::unique_ptr<CURL, decltype(&curl_easy_cleanup)> easy{nullptr, curl_easy_cleanup};
    std::unique_ptr<curl_slist, decltype(&curl_slist_free_all)> headers{nullptr, curl_slist_free_all};
    std::uint64_t last_id{};
    std::string post(const std::string& body, std::string_view method);
};

/// @endcond

RpcRateLimited::RpcRateLimited(long seconds)
    : RpcError("RPC просит повторить чтение через " + std::to_string(seconds) + " с"), seconds_(seconds) {}

EthereumRpc::EthereumRpc(std::string endpoint) : connection_(std::make_unique<Connection>()) {
    ensure_curl();
    if (!(endpoint.starts_with("https://") || endpoint.starts_with("http://")) ||
        endpoint.find('\0') != std::string::npos)
        throw std::invalid_argument("rpc: требуется URL http:// или https://");
    auto& c = *connection_;
    c.easy.reset(curl_easy_init());
    c.headers.reset(curl_slist_append(nullptr, "Content-Type: application/json"));
    if (!c.easy || !c.headers)
        throw RpcError("Не удалось создать HTTP-клиент Ethereum");
    auto* easy = c.easy.get();
    set_option(easy, CURLOPT_URL, endpoint.c_str());
    set_option(easy, CURLOPT_PROTOCOLS_STR, "http,https");
    set_option(easy, CURLOPT_HTTPHEADER, c.headers.get());
    set_option(easy, CURLOPT_USERAGENT, "defi-risk-engine");
    set_option(easy, CURLOPT_ACCEPT_ENCODING, "");
    set_option(easy, CURLOPT_NOSIGNAL, 1L);
    set_option(easy, CURLOPT_CONNECTTIMEOUT, 10L);
    set_option(easy, CURLOPT_TIMEOUT, 30L);
    set_option(easy, CURLOPT_WRITEFUNCTION, receive);
    set_option(easy, CURLOPT_NOPROGRESS, 0L);
    set_option(easy, CURLOPT_XFERINFOFUNCTION, progress);
}
EthereumRpc::EthereumRpc(Read read, ReadBatch batch_read)
    : read_(std::move(read)), batch_read_(std::move(batch_read)) {
    if (!read_)
        throw std::invalid_argument("Пустой источник Ethereum");
}
EthereumRpc::~EthereumRpc() = default;

/// @cond INTERNAL
std::string EthereumRpc::Connection::post(const std::string& body, std::string_view method) {
    std::string response;
    auto* handle = easy.get();
    set_option(handle, CURLOPT_POSTFIELDSIZE_LARGE, static_cast<curl_off_t>(body.size()));
    set_option(handle, CURLOPT_POSTFIELDS, body.c_str());
    set_option(handle, CURLOPT_WRITEDATA, &response);
    require_running();
    const auto status = curl_easy_perform(handle);
    require_running();
    if (status != CURLE_OK)
        throw RpcError(std::string(method) + ": " + curl_easy_strerror(status));
    long http{};
    if (curl_easy_getinfo(handle, CURLINFO_RESPONSE_CODE, &http) == CURLE_OK &&
        (http == 429 || http == 503)) {
        curl_off_t after{};
        curl_easy_getinfo(handle, CURLINFO_RETRY_AFTER, &after);
        throw RpcRateLimited(after > 0 ? static_cast<long>(std::min<curl_off_t>(after, LONG_MAX)) : 5);
    }
    if (http != 200)
        throw RpcError(std::string(method) + ": HTTP " + std::to_string(http));
    return response;
}

/// @endcond
namespace {
std::string make_call(std::string_view method, std::string_view params, std::uint64_t id) {
    if (method == "dre_gasBlock") {
        JsonDocument request(params);
        if (request.size("$") != 2 || request.value("$[1]") != "true")
            throw std::invalid_argument("Для стоимости газа требуются транзакции закреплённого блока");
        method = "eth_getBlockByHash";
    }
    if (std::find(kReadMethods.begin(), kReadMethods.end(), method) == kReadMethods.end())
        throw std::invalid_argument("Недопустимый метод чтения Ethereum");
    if (scalar("SELECT CASE WHEN json_valid(?1) THEN json_type(?1) END", params) != "array")
        throw std::invalid_argument("Параметры JSON-RPC должны быть массивом");
    return "{\"jsonrpc\":\"2.0\",\"id\":" + std::to_string(id) + ",\"method\":" + json_string(method) +
           ",\"params\":" + std::string(params) + "}";
}
std::string result(const JsonDocument& reply, std::string_view method, std::uint64_t id) {
    if (reply.text("$.jsonrpc") != "2.0" || reply.value("$.id") != std::to_string(id))
        throw RpcError("Ответ Ethereum не соответствует отправленному запросу");
    if (reply.contains("$.error")) {
        const auto code = reply.value("$.error.code");
        const auto message = reply.contains("$.error.message") ? reply.text("$.error.message") : "";
        if (code == "429" || message.find("rate limit") != message.npos ||
            message.find("Too Many Requests") != message.npos)
            throw RpcRateLimited(5);
        if (method == "eth_call" && (code == "3" || message.find("execution reverted") != message.npos))
            throw ContractRevert("eth_call: выполнение контракта отклонено (EVM revert)");
        throw RpcError(std::string(method) + ": ошибка JSON-RPC " + code);
    }
    return reply.value("$.result");
}
}
std::string EthereumRpc::request(std::string_view method, std::string_view params_json) {
    require_running();
    if (read_) {
        static_cast<void>(make_call(method, params_json, 0));
        return read_(method, params_json);
    }
    const auto id = ++connection_->last_id;
    const auto body = make_call(method, params_json, id);
    try {
        return result(JsonDocument(connection_->post(body, method)), method, id);
    } catch (const std::invalid_argument&) {
        throw RpcError(std::string(method) + ": некорректный JSON-RPC ответ");
    }
}

std::vector<std::string> EthereumRpc::batch(const std::vector<std::pair<std::string, std::string>>& calls) {
    require_running();
    if (calls.empty())
        return {};
    if (batch_read_) {
        for (const auto& [m, p] : calls)
            static_cast<void>(make_call(m, p, 0));
        auto results = batch_read_(calls);
        if (results.size() != calls.size())
            throw RpcError("Источник вернул неполный пакет");
        return results;
    }
    if (read_) {
        std::vector<std::string> out;
        out.reserve(calls.size());
        for (const auto& [method, params] : calls)
            out.push_back(request(method, params));
        return out;
    }
    const auto first_id = connection_->last_id + 1;
    std::string body = "[";
    for (const auto& [method, params] : calls) {
        if (body.size() > 1)
            body += ',';
        body += make_call(method, params, ++connection_->last_id);
    }
    body += ']';
    try {
        JsonDocument replies(connection_->post(body, "batch"));
        if (replies.size("$") != calls.size())
            throw RpcError("Узел вернул неполный пакет Ethereum");
        std::vector<std::string> values(calls.size());
        for (std::size_t i = 0; i < calls.size(); ++i) {
            JsonDocument reply(replies.value("$[" + std::to_string(i) + "]"));
            const auto id_text = reply.value("$.id");
            std::uint64_t id{};
            auto [p, ec] = std::from_chars(id_text.data(), id_text.data() + id_text.size(), id);
            if (ec != std::errc{} || p != id_text.data() + id_text.size() || id < first_id ||
                id - first_id >= calls.size())
                throw RpcError("Неверный id в пакете Ethereum");
            const auto index = static_cast<std::size_t>(id - first_id);
            if (!values[index].empty())
                throw RpcError("Повторный id в пакете Ethereum");
            values[index] = result(reply, calls[index].first, id);
        }
        return values;
    } catch (const std::invalid_argument&) {
        throw RpcError("Узел вернул некорректный ответ на пакет Ethereum");
    }
}
}
