/// @file
/// @brief FR-DATA-01/04. Слова ABI и прикреплённые к хешу чтения контрактов.
#pragma once
#include "ethereum_rpc.hpp"
#include "protocol_uint.hpp"
#include "morpho_stream.hpp"
#include "run_backtest.hpp"
#include <algorithm>
#include <charconv>
#include <map>
#include <vector>

namespace defi_risk::morpho {
/// Слова ответа контракта, декодированные как uint256.
using Words = std::vector<UInt256>;
/// Поля запроса или ответа в порядке протокола записи.
using Row = std::vector<std::string>;
/// Единица ставки с 18 десятичными знаками.
inline const UInt256 wad("1000000000000000000");
/// Адрес Morpho Blue в Ethereum mainnet.
inline const std::string morpho = "0xbbbbbbbbbb9cc5e90e3b3af64bdaf62c37eeffcb";
/// Нулевой адрес для запроса без пользовательской позиции.
inline const std::string zero = "0x" + std::string(40, '0');
/// Контракт заёмного актива USDC.
inline const std::string usdc = "0xa0b86991c6218b36c1d19d4a2e9eb0ce3606eb48";
/// Контракт базового токена sUSDe.
inline const std::string susde = "0x9d39a5de30e57443bff2a8307a4256c8797a3497";
/// Рынок Pendle для февральского выпуска PT-sUSDe 2027 года.
inline const std::string current_market = "0x643c3a3ba7af0151ad7e1ab5873a32aa197fd0a2";
/// Рынок Pendle для июльского выпуска PT-sUSDe 2025 года.
inline const std::string july_market = "0x4339ffe2b7592dc783ed13cce310531ab366deac";
/// Рынок Pendle для февральского выпуска PT-sUSDe 2026 года.
inline const std::string early_market = "0xed81f8ba2941c3979de2265c295748a6b6956567";
/// Первая тема события Pendle UpdateImpliedRate.
inline const std::string rate_event = "0x5c0e21d57bb4cf91d8fe238d6f92e2685a695371b19209afcce6217b478f83e1";

/// Отклоняет неподтверждённое или некорректное значение с пояснением.
inline void require(bool ok, const std::string& message) {
    if (!ok) throw std::invalid_argument(message);
}
/// Возвращает значение одной шестнадцатеричной цифры.
inline unsigned nibble(char c) {
    if(c>='0' && c<='9') return static_cast<unsigned>(c-'0');
    if(c>='A' && c<='F') return static_cast<unsigned>(c-'A'+10);
    if(c>='a' && c<='f') return static_cast<unsigned>(c-'a'+10);
    throw std::invalid_argument("Недопустимая цифра ABI");
}
/// Проверяет длину Ethereum DATA и нормализует регистр.
inline std::string hex(std::string value, std::size_t bytes) {
    require(value.size()==2+2*bytes && value.starts_with("0x"),"Неверная длина адреса или хеша Ethereum");
    for(std::size_t i=2;i<value.size();++i) value[i]="0123456789abcdef"[nibble(value[i])];
    return value;
}
/// Декодирует шестнадцатеричные цифры без префикса в uint256.
inline UInt256 number(std::string_view digits) {
    UInt256 result;
    for(char c:digits) result=result*16+nibble(c);
    return result;
}
/// Декодирует целое Ethereum JSON-RPC в пределах uint64.
inline std::uint64_t quantity(std::string_view hex) {
    std::uint64_t result{};
    require(hex.starts_with("0x") && hex.size()>2, "Нет целого Ethereum");
    auto [end,ec]=std::from_chars(hex.data()+2,hex.data()+hex.size(),result,16);
    require(ec==std::errc{} && end==hex.data()+hex.size(), "Число Ethereum вне диапазона");
    return result;
}
/// Кодирует высоту блока в формате Ethereum QUANTITY.
inline std::string tag(std::uint64_t v) {
    char buf[16]; auto end=std::to_chars(buf,buf+16,v,16).ptr;
    return "0x"+std::string(buf,end);
}
/// Кодирует десятичное или шестнадцатеричное целое как 32-байтовое слово ABI.
inline std::string word(std::string_view value) {
    if(value.starts_with("0x")) {
        value.remove_prefix(2);
        require(value.size()<=64,"Слишком длинное слово ABI");
        for(const auto c:value) nibble(c);
        return std::string(64-value.size(),'0')+std::string(value);
    }
    // Десятичные суммы в минимальных единицах преобразуем без округления.
    std::string result(64,'0');
    require(!value.empty(), "Пустой аргумент ABI");
    for(char digit:value) {
        require(digit>='0' && digit<='9',"Недопустимый аргумент ABI");
        unsigned carry=digit-'0';
        for(auto i=result.rbegin();i!=result.rend();++i){
            const auto n=nibble(*i)*10+carry;
            *i="0123456789abcdef"[n%16]; carry=n/16;
        }
        require(carry==0,"Аргумент ABI превышает uint256");
    }
    return result;
}
/// Проверяет нулевое старшее дополнение и возвращает 20-байтовый адрес.
inline std::string address(const UInt256& n) {
    const auto w=word(n.str());
    require(w.substr(0,24)==std::string(24,'0'),"Адрес Ethereum вне диапазона");
    return "0x"+w.substr(24);
}
/// Читает ответы в порядке запросов и дробит пакет при ограничениях узла.
inline std::vector<std::string> batch(EthereumRpc& rpc,const std::vector<std::pair<std::string,std::string>>& requests) {
    if(stop_requested())throw MorphoStopped{};
    if(requests.empty())return {};
    if(requests.size()==1)return {rpc.request(requests.front().first,requests.front().second)};
    try {return rpc.batch(requests);}
    catch(const std::exception&){
        if(stop_requested())throw MorphoStopped{};
        // Ряд узлов ограничивает размер пакета или обслуживает только одиночные запросы.
        std::size_t step=requests.size()>6?6:1;
        std::vector<std::string> result;
        for(std::size_t i=0;i<requests.size();i+=step){
            std::vector<std::pair<std::string,std::string>> part(requests.begin()+i,requests.begin()+std::min(i+step,requests.size()));
            auto rows=batch(rpc,part);result.insert(result.end(),rows.begin(),rows.end());
        }
        return result;
    }
}
/// Проверяет точную длину и декодирует статический ABI-ответ.
inline Words decode(const std::string& raw,std::size_t count) {
    require(raw.size()==2+64*count && raw.starts_with("0x"),"Размер ответа контракта не совпадает с ABI");
    Words result;
    for(std::size_t i=0;i<count;++i) result.push_back(number(std::string_view(raw).substr(2+i*64,64)));
    return result;
}
/// Преобразует Ethereum DATA в байты для расчёта хеша кода.
inline std::string bytes(std::string_view raw) {
    require(raw.starts_with("0x") && raw.size()%2==0,"Повреждённый байткод");
    std::string result;
    for(std::size_t i=2;i<raw.size();i+=2) result.push_back(static_cast<char>(16*nibble(raw[i])+nibble(raw[i+1])));
    return result;
}
/// Один вызов read-only метода контракта со статическими аргументами и ответом.
struct Call {
    std::string to;  ///< Контракт, чей код вызывается.
    std::string selector;  ///< Четыре байта селектора без префикса.
    Row args{};  ///< Аргументы в порядке сигнатуры контракта.
    std::size_t count{1};  ///< Ожидаемое число слов результата.
};
/// Группирует чтения в состоянии одного подтверждённого блока EIP-1898.
class Pinned {
public:
    /// Очищает кеш, если чтения переключились на другой хеш.
    Pinned(EthereumRpc& client, std::map<std::string,std::string>& cache, std::string& active_hash,
           const std::string& hash) : rpc(client), cache_(cache), pin("{\"blockHash\":"+json_string(hex(hash,32))+",\"requireCanonical\":true}") {
        if(hash!=active_hash){cache_.clear();active_hash=hash;}
    }
    /// Кодирует адрес, calldata и привязку к каноническому хешу.
    std::string call_key(const Call& c) const {
            auto data="0x"+c.selector;
            for(const auto& a:c.args) data+=word(a);
            return "[{\"to\":"+json_string(c.to)+",\"data\":"+json_string(data)+"},"+pin+"]";
    }
    /// Возвращает слова ответа одного вызова.
    Words call(Call c) { return calls({std::move(c)}).front(); }
    /// Читает результат из одного слова ABI.
    UInt256 one(const std::string& to,const std::string& selector,Row args={}) {
        return call({to,selector,std::move(args)})[0];
    }
    /// Выполняет отсутствующие в кеше вызовы и восстанавливает порядок результатов.
    std::vector<Words> calls(const std::vector<Call>& calls) {
        Row keys;
        std::vector<std::pair<std::string,std::string>> missing;
        for(const auto& c:calls){
            auto key=call_key(c);
            if(!cache_.contains(key)) missing.emplace_back("eth_call",key);
            keys.push_back(std::move(key));
        }
        const auto replies=::defi_risk::morpho::batch(rpc,missing);
        for(std::size_t n=0;n<missing.size();++n) cache_[missing[n].second]=JsonDocument(replies.at(n)).text("$");
        std::vector<Words> result;
        for(std::size_t i=0;i<keys.size();++i) result.push_back(decode(cache_.at(keys[i]),calls[i].count));
        return result;
    }
    /// Возвращает байткод контракта на выбранном блоке.
    std::string code(const std::string& target) {
        auto key="["+json_string(target)+","+pin+"]";
        if(!cache_.contains(key)) cache_[key]=JsonDocument(rpc.request("eth_getCode",key)).text("$");
        return cache_.at(key);
    }
    /// Загружает одним пакетом недостающий код нескольких контрактов.
    void fetch_code(const Row& contracts){
        std::vector<std::pair<std::string,std::string>> requests;
        for(const auto& target:contracts){
            auto key="["+json_string(target)+","+pin+"]";
            if(!cache_.contains(key))requests.emplace_back("eth_getCode",key);
        }
        auto replies=::defi_risk::morpho::batch(rpc,requests);
        for(std::size_t i=0;i<requests.size();++i) cache_[requests[i].second]=JsonDocument(replies[i]).text("$");
    }
    /// Вычисляет SHA-256 байткода, полученного на выбранном блоке.
    std::string digest(const std::string& target){return sha256_hex(bytes(code(target)));}
    /// Метод для исторического или сетевого чтения цен газа транзакций блока.
    const char* gas_method{"eth_getBlockByHash"};
    /// Источник ответов Ethereum JSON-RPC.
    EthereumRpc& rpc;
    /// Ответы по параметрам вызовов текущего блока.
    std::map<std::string,std::string>& cache_;
    /// Селектор EIP-1898 с обязательной проверкой каноничности.
    const std::string pin;
};
}
