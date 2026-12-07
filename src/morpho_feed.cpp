/// @file
/// @brief FR-DATA-07. Чтение OCR2 ConfigSet и периода обновления медианы.
#include "morpho_feed.hpp"
#include "morpho_abi.hpp"
#include <limits>
#include <variant>
namespace defi_risk {
namespace {
using namespace morpho;
std::uint64_t varint(std::string_view& data){
    std::uint64_t result=0;
    for(unsigned shift=0;shift<64;shift+=7){
        require(!data.empty(),"Оборван varint в конфигурации Chainlink");
        auto byte=static_cast<unsigned char>(data.front());data.remove_prefix(1);
        require(shift!=63 || byte<=1,"Переполнение varint");
        result|=static_cast<std::uint64_t>(byte&127)<<shift;
        if(byte<128) return result;
    }
    throw std::invalid_argument("Переполнение varint");
}
using Field=std::variant<std::uint64_t,std::string_view>;
Field field(std::string_view data,unsigned target,unsigned expected){
    std::optional<Field> found;
    while(!data.empty()){
        auto tag=varint(data); auto wire=tag%8;
        Field value;
        if(wire==0) value=varint(data);
        else {
            require(wire==2,"Неизвестный тип поля OCR2");
            auto size=varint(data);require(size<=data.size(),"Оборвано поле OCR2");
            value=data.substr(0,size);data.remove_prefix(size);
        }
        if(tag/8==target){require(!found && expected==wire,"Неоднозначная конфигурация OCR2"); found=value;}
    }
    require(found.has_value(),"Отсутствует параметр OCR2");return *found;
}
std::size_t offset(std::string_view raw,std::size_t start){
    require(start<=raw.size() && raw.size()-start>=64,"Неполный ответ ConfigSet");
    return std::stoull(number(raw.substr(start,64)).str());
}
}
bool chainlink_stale_round(EthereumRpc& rpc,const BlockRef& block,const std::string& feed,
                           std::optional<std::uint64_t> updated,std::string aggregator){
    using namespace morpho;
    std::map<std::string,std::string> cache;std::string hash;
    Pinned p(rpc,cache,hash,block.hash);
    if(!updated) updated=std::stoull(p.call({feed,"feaf968c",{},5})[3].str());
    require(*updated>0 && block.timestamp>=0 && *updated<=static_cast<std::uint64_t>(block.timestamp),"Некорректное время раунда Chainlink");
    if(aggregator.empty()) aggregator=address(p.one(feed,"245a7bfc"));
    auto config=p.call({aggregator,"81ff7048",{},3});
    auto height=tag(std::stoull(config[1].str()));
    const std::string topic="0x1591690b8638f5fb2dbec82ac741805ac5da8b45dc5263f4875b0496fdce4e05";
    JsonDocument logs(rpc.request("eth_getLogs","[{\"address\":"+json_string(aggregator)+",\"fromBlock\":"+json_string(height)+
        ",\"toBlock\":"+json_string(height)+",\"topics\":["+json_string(topic)+"]}]"));
    std::optional<std::uint64_t> period;
    for(std::size_t i=0,n=logs.size("$");i<n;++i){
        JsonDocument row(logs.value("$["+std::to_string(i)+"]"));
        require(hex(row.text("$.address"),20)==aggregator && quantity(row.text("$.blockNumber"))==quantity(height) &&
            (!row.contains("$.removed") || row.value("$.removed")=="false") && row.size("$.topics")==1 &&
            row.text("$.topics[0]")==topic,"Событие ConfigSet относится к другому источнику");
        const auto data=row.text("$.data");
        if(data.size()<578 || !data.starts_with("0x")) continue;
        auto raw=std::string_view(data).substr(2);
        if(number(raw.substr(64,64))!=config[2]) continue;
        require(!period,"Несколько подходящих ConfigSet");
        auto start=offset(raw,512);
        require(start>=288 && start%32==0 && start<=raw.size()/2,"Неверное смещение offchainConfig");
        auto size=offset(raw,start*2);
        require(size<=(raw.size()-start*2-64)/2,"Неполный offchainConfig");
        auto buffer=bytes("0x"+std::string(raw.substr(start*2+64,size*2)));
        auto plugin=std::get<std::string_view>(field(buffer,10,2));
        period=std::get<std::uint64_t>(field(plugin,5,0));
    }
    require(period && *period>0,"Не найден однозначный период Chainlink");
    return UInt256(static_cast<std::uint64_t>(block.timestamp)-*updated)*1000000000>UInt256(*period);
}
}
