/// @file
/// @brief FR-POS-06/12, FR-RISK-01/02/18. Декодирование и независимая сверка данных Aave.
#include "aave_contracts.hpp"
#include <algorithm>
#include <charconv>
#include <cctype>
#include <limits>
#include <map>

namespace defi_risk::aave {
namespace {
constexpr char kDigits[] = "0123456789abcdef";
U pow_small(unsigned base, unsigned exp) {
    U v = 1;
    while (exp--)
        v = v * base;
    return v;
}
bool bit(const U& v, unsigned offset) {
    return v / pow_small(2, offset) % 2 == 1;
}
unsigned digit(char ch) {
    auto i = std::string_view(kDigits).find(static_cast<char>(std::tolower(static_cast<unsigned char>(ch))));
    if (i >= 16)
        throw std::invalid_argument("Недопустимая hex-цифра Ethereum");
    return static_cast<unsigned>(i);
}
std::string bytecode(const std::string& code) {
    if (!code.starts_with("0x") || code.size() % 2)
        throw std::invalid_argument("Неполный байткод Ethereum");
    std::string out;
    for (std::size_t i = 2; i < code.size(); i += 2)
        out += static_cast<char>(16 * digit(code[i]) + digit(code[i + 1]));
    return out;
}
const Route kJuly{"0x3b3fb9c57858ef816833dc91565efcd85d96f634",
                  "0x4339ffe2b7592dc783ed13cce310531ab366deac",
                  "0xf541aa4d6f29ec2423a0d306dbc677021a02dbc0",
                  "0xb7e51d15161c49c823f3951d579ded61cd27272b",
                  "0x759b9b72700a129cd7ad8e53f9c99cb48fd57105",
                  "ccd4af800ef429eabb1dee15d760baab858d7f9c5fbe25a3e3ccb03f6566e6b9",
                  "0x892efc8cc7912d8b1c9a578a7b5df8524251e1ccf51eb6959486f57b2aaa5806",
                  "0x3e7400db8f73cfa443e9a49fce8b22098a071ad11560533786f8349cd6add604",
                  8,
                  {325, 335, 341, 347}};
const Route kFeb{"0xe8483517077afa11a9b07f849cee2552f040d7b2",
                 "0xed81f8ba2941c3979de2265c295748a6b6956567",
                 "0x50cbf8837791ab3d8dcfb3ce3d1b0d128e1105d4",
                 "0xe36c6c271779c080ba2e68e1e68410291a1b3f7a",
                 "0x4e89f87f24c13819bbddb56f99b38746c91677d8",
                 "e40b644276e08e9a7a37e066d9ee4748b470187a141fbec59de5a2f87614e67b",
                 "0xe8fb85266289e78d64b86fd869adfa41e7042fbabaff98bf4f361d748e9304be",
                 "0x1dc703227c3c34c6459877b4deb501fb7780ec177153344e131ba4d50b5cacaa",
                 31,
                 {846, 859, 865, 871}};
} // namespace
const Route& route(const std::string& pt) {
    if (pt == kJuly.pt)
        return kJuly;
    if (pt == kFeb.pt)
        return kFeb;
    throw std::invalid_argument("Нет проверенного маршрута Aave для PT " + pt);
}
std::string hex(std::string s, std::size_t n) {
    if (!s.starts_with("0x") || s.size() != 2 + 2 * n)
        throw std::invalid_argument("Неверная длина Ethereum hex");
    for (std::size_t i = 2; i < s.size(); ++i)
        s[i] = kDigits[digit(s[i])];
    return s;
}
U uint_hex(std::string_view s) {
    if (!s.starts_with("0x") || s.size() < 3 || s.size() > 66)
        throw std::invalid_argument("Неверный uint256 Ethereum");
    s.remove_prefix(2);
    U n;
    while (!s.empty()) {
        auto len = std::min<std::size_t>(s.size(), 7);
        unsigned piece{};
        auto end = s.data() + len;
        auto result = std::from_chars(s.data(), end, piece, 16);
        if (result.ec != std::errc{} || result.ptr != end)
            throw std::invalid_argument("Неверная запись uint256");
        n = n * (1U << (4 * len)) + piece;
        s.remove_prefix(len);
    }
    return n;
}
std::uint64_t u64(const U& n) {
    return std::stoull(n.str());
}
std::string word(const U& n) {
    auto v = n;
    std::string out(64, '0');
    constexpr std::uint64_t base = 1ULL << 32;
    for (int i = 63; i >= 0 && v != 0; i -= 8) {
        auto part = u64(v % base);
        for (unsigned j = 0; j < 8; ++j) {
            out[i - j] = kDigits[part % 16];
            part /= 16;
        }
        v = v / base;
    }
    return out;
}
std::string address(const U& n) {
    auto raw = word(n);
    if (raw.find_first_not_of('0') < 24)
        throw std::invalid_argument("Число вне диапазона Ethereum-адреса");
    return "0x" + raw.substr(24);
}
BlockRef header(const JsonDocument& j) {
    auto time = u64(uint_hex(j.text("$.timestamp")));
    if (time > static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max()))
        throw std::invalid_argument("Время блока вне диапазона");
    return {u64(uint_hex(j.text("$.number"))), hex(j.text("$.hash"), 32), hex(j.text("$.parentHash"), 32),
            static_cast<std::int64_t>(time)};
}
std::string pin(const std::string& hash) {
    return "{\"blockHash\":" + json_string(hex(hash, 32)) + ",\"requireCanonical\":true}";
}
Words words(const std::string& data, std::size_t n) {
    if (!data.starts_with("0x") || data.size() != 2 + 64 * n)
        throw std::invalid_argument("Число слов ABI не совпадает с ожидаемым");
    Words out;
    for (std::size_t i = 0; i < n; ++i)
        out.push_back(uint_hex("0x" + data.substr(2 + i * 64, 64)));
    return out;
}
std::string scalar(EthereumRpc& read, std::string_view m, const std::string& p) {
    return JsonDocument(read.request(m, p)).text("$");
}
namespace {
std::string view_params(const std::string& hash, const std::string& to, std::string_view sig,
                        const Words& args) {
    std::string data = "0x" + std::string(sig);
    for (const auto& a : args)
        data += word(a);
    return "[{\"data\":" + json_string(data) + ",\"to\":" + json_string(to) + "}," + pin(hash) + "]";
}
} // namespace
RpcCall view_request(const std::string& hash, const ViewCall& call) {
    return {"eth_call", view_params(hash, call.target, call.selector, call.arguments)};
}
Words call(EthereumRpc& read, const std::string& hash, const std::string& to, std::string_view sig,
           const Words& args, std::size_t n) {
    return words(scalar(read, "eth_call", view_params(hash, to, sig, args)), n);
}
std::vector<Words> call_batch(EthereumRpc& read, const std::string& hash,
                              const std::vector<ViewCall>& calls) {
    std::vector<std::pair<std::string, std::string>> requests;
    for (const auto& c : calls)
        requests.push_back(view_request(hash, c));
    auto raw = read.batch(requests);
    std::vector<Words> result;
    for (std::size_t i = 0; i < calls.size(); ++i)
        result.push_back(words(JsonDocument(raw[i]).text("$"), calls[i].result_words));
    return result;
}
std::vector<JsonDocument> items(const JsonDocument& doc, std::string_view path) {
    std::vector<JsonDocument> out;
    const auto size = doc.size(path);
    for (std::size_t i = 0; i < size; ++i)
        out.emplace_back(doc.value(std::string(path) + "[" + std::to_string(i) + "]"));
    return out;
}
void finish_point(AavePoint& p) {
    if (p.pt_price == 0 || p.usdc_price == 0 || p.pt_unit == 0 || p.debt_unit != 1000000 || p.lt_bps > 10000)
        throw std::invalid_argument("Непригодная цена, точность или порог Aave");
    p.known = (p.revision == 11 && p.implementation == "0x728a138a4823392c2efa55e028d434f526fe03cf") ||
              (p.revision == 12 && p.implementation == "0x4295fe69b3e978eb511e4558b4407ad871612fcb");
    p.action = p.debt != 0 && p.hf_wad < kWad ? "warn" : "none";
    if (p.rate_wad) {
        const U seconds(
            static_cast<std::uint64_t>(std::max<std::int64_t>(0, p.maturity - p.block.timestamp)));
        const U base = kWad * 31536000 - *p.rate_wad * seconds, step = kWad / 100 * seconds;
        if (base == 0)
            throw std::invalid_argument("Цена адаптера до изменения неположительна");
        p.upper_wad = p.lt_bps * kWad * (base > step ? base - step : U{}) / (base * 10000);
    }
    if (p.trading) {
        auto& t = *p.trading;
        if (t.borrow_index == 0 || t.supply_index == 0 || t.market.redemption_den == 0)
            throw std::invalid_argument("Нулевой индекс или знаменатель выкупа Aave");
        t.market.debt_rate = t.market.borrow_apr / (365. * 86400);
        t.market.oracle = kScale * p.pt_price * p.debt_unit / (p.pt_unit * p.usdc_price);
        t.market.lltv_wad = p.lt_bps * kWad / 10000;
    }
}
namespace {
/// Ускоряет последовательные проверки одного блока: независимые чтения объединяются
/// в пакет заранее, в тех же функциях проверяются результаты по прежним индивидуальным ключам.
class BlockReads {
    EthereumRpc& upstream_;
    std::map<RpcCall, std::string> results_;
    std::string one(std::string_view method, std::string_view params) {
        RpcCall key{method, params};
        if (auto it = results_.find(key); it != results_.end())
            return it->second;
        return results_[key] = upstream_.request(method, params);
    }
    std::vector<std::string> group(const std::vector<RpcCall>& calls) {
        std::vector<RpcCall> missing;
        for (const auto& key : calls)
            if (!results_.contains(key) && std::find(missing.begin(), missing.end(), key) == missing.end())
                missing.push_back(key);
        if (!missing.empty()) {
            auto values = upstream_.batch(missing);
            for (std::size_t i = 0; i < missing.size(); ++i)
                results_.emplace(std::move(missing[i]), std::move(values[i]));
        }
        std::vector<std::string> out;
        for (const auto& key : calls)
            out.push_back(results_.at(key));
        return out;
    }

public:
    EthereumRpc rpc;
    explicit BlockReads(EthereumRpc& source)
        : upstream_(source),
          rpc([this](auto m, auto p) { return one(m, p); }, [this](const auto& c) { return group(c); }) {}
};
} // namespace
AavePoint observe(EthereumRpc& source, const BlockRef& block, const std::string& pt,
                  const std::string& account) {
    BlockReads inputs(source);
    auto& read = inputs.rpc;
    const auto block_hash = block.hash;
    auto read_words = [&](const std::string& to, std::string_view sig, const Words& args = {},
                          std::size_t n = 1) { return call(read, block_hash, to, sig, args, n); };
    auto read_one = [&](const std::string& to, std::string_view sig, const Words& args = {}) {
        return read_words(to, sig, args)[0];
    };
    const U token = uint_hex(pt), usdc = uint_hex(kUsdc);
    AavePoint point;
    point.block = block;
    const auto implementation_slot = "0x360894a13ba1a3210667c828492db98dca3e2076cc3735a920a3ca505d382bbc";
    const RpcCall implementation_read{"eth_getStorageAt", "[" + json_string(kPool) + "," +
                                                              json_string(implementation_slot) + "," +
                                                              pin(block_hash) + "]"};
    const auto pool = read.batch({implementation_read, view_request(block_hash, {kPool, "0148170e"}),
                                  view_request(block_hash, {kPool, "35ea6a75", {token}}),
                                  view_request(block_hash, {kPool, "35ea6a75", {usdc}})});
    point.implementation = address(uint_hex(JsonDocument(pool[0]).text("$")));
    point.revision = u64(words(JsonDocument(pool[1]).text("$"), 1)[0]);
    // Pool.getReserveData в действующих ревизиях сохраняет 15 полей LegacyData.
    const auto collateral_reserve = words(JsonDocument(pool[2]).text("$"), 15);
    const auto debt_reserve = words(JsonDocument(pool[3]).text("$"), 15);
    if (collateral_reserve[8] == 0 || debt_reserve[10] == 0)
        throw std::invalid_argument("Рынок aave-v3:" + pt + " не найден на блоке " +
                                    std::to_string(block.number));
    if (collateral_reserve[7] >= 128 || debt_reserve[7] >= 128)
        throw std::invalid_argument("Индекс резерва Aave вне диапазона");
    const auto collateral_id = static_cast<unsigned>(u64(collateral_reserve[7])),
               debt_id = static_cast<unsigned>(u64(debt_reserve[7]));
    bool collateral_enabled = true;
    U category;
    U collateral_bitmap;
    if (account.empty()) {
        category = route(pt).category;
        for (const auto* row : {&collateral_reserve, &debt_reserve})
            if (!bit((*row)[0], 56) || bit((*row)[0], 60))
                throw std::invalid_argument("Резерв Aave неактивен");
        const auto maps = call_batch(read, block_hash,
                                     {{kPool, "b0771dba", {category}},
                                      {kPool, "903a2c71", {category}},
                                      {kProvider, "fca513a8"},
                                      {kProvider, "631adfca"}});
        collateral_bitmap = maps[0][0];
        if (!bit(collateral_bitmap, collateral_id) || !bit(maps[1][0], debt_id))
            throw std::invalid_argument("PT и USDC не входят в категорию eMode Aave");
    } else {
        const auto user = uint_hex(hex(account, 20));
        auto user_params = call_batch(read, block_hash,
                                      {{kPool, "eddf1b79", {user}},
                                       {kPool, "4417a583", {user}},
                                       {kProvider, "fca513a8"},
                                       {kProvider, "631adfca"}});
        category = user_params[0][0];
        const auto config = user_params[1][0];
        collateral_enabled = bit(config, 2 * collateral_id + 1);
        if (config != (collateral_enabled ? pow_small(2, 2 * collateral_id + 1) : U{}) +
                          (bit(config, 2 * debt_id) ? pow_small(2, 2 * debt_id) : U{}))
            throw std::invalid_argument("На счёте помимо выбранной пары есть другие активы");
        auto balances = call_batch(read, block_hash,
                                   {{address(collateral_reserve[8]), "70a08231", {user}},
                                    {address(debt_reserve[10]), "70a08231", {user}},
                                    {kPool, "bf92857c", {user}, 6}});
        point.collateral = balances[0][0];
        point.debt = balances[1][0];
        const auto& data = balances[2];
        if (category != 0)
            collateral_bitmap = read_one(kPool, "b0771dba", {category});
        point.hf_wad = data[5];
        point.collateral_base = data[0];
        point.debt_base = data[1];
        point.lt_bps = data[3];
    }
    U opening_ltv = collateral_reserve[0] % 65536,
      liquidation_threshold = collateral_reserve[0] / 65536 % 65536;
    point.bonus_bps = collateral_reserve[0] / 4294967296ULL % 65536;
    const auto oracle = address(read_one(kProvider, "fca513a8"));
    std::vector<ViewCall> prices_and_thresholds = {{oracle, "b3596f07", {token}},
                                                   {oracle, "b3596f07", {usdc}},
                                                   {oracle, "92bf2be0", {token}},
                                                   {oracle, "92bf2be0", {usdc}}};
    const bool e_mode_collateral = category != 0 && bit(collateral_bitmap, collateral_id);
    if (e_mode_collateral)
        prices_and_thresholds.push_back({kPool, "b286f467", {category}, 3});
    const auto prices = call_batch(read, block_hash, prices_and_thresholds);
    if (e_mode_collateral) {
        const auto& parameters = prices.back();
        opening_ltv = parameters[0];
        liquidation_threshold = parameters[1];
        point.bonus_bps = parameters[2];
    }
    if (account.empty())
        point.lt_bps = collateral_enabled ? liquidation_threshold : U{};
    point.pt_price = prices[0][0];
    point.usdc_price = prices[1][0];
    point.pt_unit = pow_small(10, static_cast<unsigned>(u64(collateral_reserve[0] / (1ULL << 48) % 256)));
    point.debt_unit = pow_small(10, static_cast<unsigned>(u64(debt_reserve[0] / (1ULL << 48) % 256)));
    // AaveOracle указывает price source. Для двух поддерживаемых PT сверяем код адаптера и его расчёт.
    const auto pt_source = address(prices[2][0]);
    if (pt == kJuly.pt || pt == kFeb.pt) {
        const auto& market_route = route(pt);
        const auto topic = "0xe7aeb8a1ea5fad231a3adab20d104ce54d73c54add2b15a9349d60e23ed3b645";
        const RpcCall discount_logs = {"eth_getLogs", "[{\"address\":" + json_string(pt_source) +
                                                          ",\"blockHash\":" + json_string(block_hash) +
                                                          ",\"topics\":[" + json_string(topic) + "]}]"};
        const RpcCall source_code = {"eth_getCode",
                                     "[" + json_string(pt_source) + "," + pin(block_hash) + "]"};
        if (pt_source != market_route.adapter)
            throw std::invalid_argument("Неизвестный адрес оракула Aave для " + pt);
        const auto verified = read.batch({source_code, discount_logs});
        if (sha256_hex(bytecode(JsonDocument(verified[0]).text("$"))) != market_route.code_sha)
            throw std::invalid_argument("Неизвестная реализация оракула Aave для " + pt);
        const auto adapter = call_batch(read, block_hash,
                                        {{pt_source, "df904837"},
                                         {pt_source, "ee01e5e7"},
                                         {pt_source, "c1cd409d"},
                                         {pt_source, "8e12c0cd"},
                                         {pt_source, "4ebdc284"},
                                         {pt_source, "50d25bcd"}});
        if (adapter[0][0] != token || adapter[1][0] != kWad)
            throw std::invalid_argument("Неизвестная реализация оракула Aave для " + pt);
        point.rate_wad = adapter[2][0];
        point.maturity = static_cast<std::int64_t>(u64(adapter[3][0]));
        auto logs = items(JsonDocument(verified[1]));
        for (const auto& log : logs) {
            if (log.text("$.address") != pt_source || log.text("$.blockHash") != block_hash ||
                log.value("$.removed") != "false" || log.size("$.topics") != 1 ||
                log.text("$.topics[0]") != topic)
                throw std::invalid_argument("Лог дисконта не принадлежит выбранному адаптеру и блоку");
            words(log.text("$.data"), 2);
        }
        point.discount_updates = logs.size();
        const auto stable = address(adapter[4][0]);
        const auto underlying = call_batch(read, block_hash, {{stable, "4ebdc284"}, {stable, "50d25bcd"}});
        const auto proxy = address(underlying[0][0]);
        point.stale_oracle_feed = stale_round(read, block, proxy);
        auto price = underlying[1][0];
        auto seconds =
            static_cast<std::uint64_t>(std::max<std::int64_t>(0, point.maturity - block.timestamp));
        if (price >= pow_small(2, 255) ||
            price * (kWad - *point.rate_wad * seconds / 31536000) / kWad != point.pt_price ||
            adapter[5][0] != point.pt_price)
            throw std::invalid_argument("Цена по формуле PendlePriceCapAdapter отличается от оракула Aave");
        if (account.empty() ||
            ((point.collateral != 0 || point.debt != 0) && point.maturity > block.timestamp)) {
            point.trading = trading(read, market_route, block, debt_reserve[4], point.maturity);
            point.trading->opening_ltv_bps =
                (!bit(collateral_reserve[0], 57) && !bit(debt_reserve[0], 57) && bit(debt_reserve[0], 58))
                    ? static_cast<unsigned>(u64(opening_ltv))
                    : 0;
        }
    }
    finish_point(point);
    point.logs = market_logs(read, block, pt,
                             {oracle, pt_source, address(collateral_reserve[8]), address(debt_reserve[10])});
    return point;
}
} // namespace defi_risk::aave
