/// @file
/// @brief FR-EXEC-02/03. Котировки Pendle и выбор пула sUSDe/USDC на блоке исполнения.
#include "morpho_reader.hpp"
#include "morpho_abi.hpp"
#include <array>

namespace defi_risk {
namespace {
using namespace morpho;
const std::string router="0x263833d47ea3fa4a30f269323aba6a107f9eb14c";
const std::string curve="0x9c7809c813bcc67e288c56d5ce5e0225996bfcd2";
const std::string uni3="0x4e0f19d310c31be732bae1a53b465087fdbdeab8";
const std::string uni2="0x2289f64e11a3c6a3e23d5f0c705bb0bb7661278a";
const std::string bal="0xb819feef8f0fcdc268afe14162983a69f6bf179e";
const std::string pool_id=bal+"000000000000000000000689";
const std::array stable{curve,uni3,uni2,bal};
const UInt256 unit(1000000), trillion(1000000000000);
const std::map<std::string,std::string> yield_tokens{
    {current_market,"0x44be6a203783175561a5606c00cf2d4a4a95bf1f"},
    {early_market,"0xe36c6c271779c080ba2e68e1e68410291a1b3f7a"},
    {july_market,"0xb7e51d15161c49c823f3951d579ded61cd27272b"}};
using Reserves=std::pair<UInt256,UInt256>;
std::map<std::string,Reserves> reserves(Pinned& p,bool deployed_only) {
    std::vector<Call> requests;
    std::vector<std::string> pools;
    for(const auto& pool:stable){
        if(deployed_only && p.code(pool)=="0x") continue;
        pools.push_back(pool);
        if(pool==curve){
            requests.push_back({curve,"4903b0d1",{"0"}});
            requests.push_back({curve,"4903b0d1",{"1"}});
        } else if(pool==uni3){
            requests.push_back({usdc,"70a08231",{uni3}});requests.push_back({susde,"70a08231",{uni3}});
        } else if(pool==uni2) requests.push_back({uni2,"0902f1ac",{},3});
        else requests.push_back({"0xba12222222228d8ba445958a75a0704d566bf2c8","f94d4668",{pool_id},11});
    }
    const auto data=p.calls(requests);
    std::map<std::string,Reserves> result;
    std::size_t i=0;
    for(const auto& pool:pools){
        const auto& first=data.at(i++);
        if(pool==curve || pool==uni3) result[pool]={first[0],data.at(i++)[0]};
        else if(pool==uni2) result[pool]={first[1],first[0]};
        else {
            require(first[0]==96 && first[1]==224 && first[3]==3 && first[7]==3 &&
                    address(first[4])==susde && address(first[5])==usdc && address(first[6])==bal,
                    "Другой состав пула Balancer");
            result[pool]={first[9],first[8]};
        }
    }
    return result;
}
std::pair<std::string,Reserves> stable_pool(Pinned& p){
    if(p.cache_.contains("pool")) return {p.cache_.at("pool"),{UInt256(p.cache_.at("reserve_usdc")),UInt256(p.cache_.at("reserve_base"))}};
    std::map<std::string,Reserves> amounts;
    try {amounts=reserves(p,false);} catch(const std::exception&){amounts=reserves(p,true);}
    std::string winner;
    for(const auto& [pool,amount]:amounts){
        if(amount.first==0 || amount.second==0) continue;
        if(std::ranges::all_of(amounts,[&](const auto& entry){return amount.first>=entry.second.first && amount.second>=entry.second.second;})){
            require(winner.empty(),"Неоднозначный выбор пула");
            winner=pool;
        }
    }
    require(!winner.empty(),"Нет пула, лидирующего по обоим резервам");
    auto result=amounts.at(winner);
    p.cache_["pool"]=winner;p.cache_["reserve_usdc"]=result.first.str();p.cache_["reserve_base"]=result.second.str();
    return {winner,result};
}
Words dex(Pinned& p,const std::string& market,const std::string& leg,const UInt256& amount) {
    auto a=amount.str();
    if(leg=="pt_to_base") return p.call({router,"31562d05",{market,a,susde},5});
    if(leg=="base_to_pt") return p.call({router,"26e44ccf",{market,susde,a},5});
    if(leg=="redeem_pt") return {p.one(router,"09fa708a",{yield_tokens.at(market),a,susde})};
    const bool selling=leg=="base_to_usdc";
    require(selling || leg=="usdc_to_base","Неизвестное направление котировки");
    const auto [pool,r]=stable_pool(p);
    const auto& src=selling?susde:usdc;
    const auto& dst=selling?usdc:susde;
    if(pool==bal) return {p.one("0xe39b5e3b6d74016b2f6a9673d7d7493b6df549d5","e969f6b3",
        {"160","0","0","0","0",pool_id,"0",src,dst,a,"192","0"})};
    if(pool==curve) return {p.one(curve,"5e0d443f",{selling?"1":"0",selling?"0":"1",a})};
    if(pool==uni3) return p.call({"0x61ffe014ba17989e743c5f6cb21bf9697530b21e","c6a5026a",{src,dst,a,"500","0"},4});
    return {p.one("0x7a250d5630b4cf539739df2c5dacb4c659f2488d","054d50d4",
                  {a,(selling?r.second:r.first).str(),(selling?r.first:r.second).str()})};
}
UInt256 difference(UInt256 a,UInt256 b){return a>b?a-b:UInt256{};}
UInt256 ceil_div(UInt256 a,UInt256 b){return a/b+UInt256(a%b!=0);}
Reserves included(Pinned& p,const std::string& market,const std::string& leg,UInt256 amount,const Words& answer){
    if(leg=="redeem_pt") return {};
    const auto [pool,r]=stable_pool(p);
    const auto out=answer[0];
    const bool purchase=leg=="usdc_to_base", sale=leg=="base_to_usdc", buying=leg=="base_to_pt";
    if(pool==uni2){
        if(purchase || sale){
            auto gross=sale?amount*r.first/r.second:amount;
            auto received=sale?out:out*r.first/r.second;
            auto fee=gross*3/1000;
            return {fee,difference(gross,fee+received)};
        }
        const auto sample=dex(p,market,leg,trillion);
        auto fee=answer[2];
        auto impact=buying?difference(amount,fee+out*(sample[1]-sample[2])/sample[0])
            :difference(amount*(sample[0]+sample[2])/trillion,out+fee);
        return {fee*r.first/r.second,impact*r.first/r.second};
    }
    require(pool==bal,"Для пула отсутствует проверенное разложение затрат");
    auto rate=p.one(bal,"55c67628");
    auto base=dex(p,market,"base_to_usdc",wad)[0];
    if(purchase){
        auto sample=dex(p,market,leg,unit)[0];
        return {ceil_div(amount*rate,wad),difference(amount*sample,out*unit)/sample};
    }
    if(sale) return {ceil_div(amount*rate,wad)*base/wad,difference(amount*base,out*wad)/wad};
    auto sample=dex(p,market,leg,wad)[0];
    const auto impact=difference(amount*sample,out*wad);
    return {answer[2]*base/wad,impact*base/(buying?sample:wad)/wad};
}
std::string oracle_out(Pinned& p,const std::string& leg,UInt256 amount,UInt256 pt) {
    if(leg=="redeem_pt") return "-";
    auto oracle=address(p.one("0x2f39d218133afab8f2b819b1066c7e434ad94e9e","fca513a8"));
    auto prices=p.calls({{oracle,"b3596f07",{susde}},{oracle,"b3596f07",{usdc}}});
    auto n=prices[0][0],d=prices[1][0]*trillion;
    require(n!=0 && d!=0 && pt!=0,"Оракул не вернул обе цены");
    if(leg=="usdc_to_base") return (amount*d/n).str();
    if(leg=="base_to_usdc") return (amount*n/d).str();
    if(leg=="pt_to_base") return (amount*pt*(d/trillion)/(wad*unit* n)).str();
    return (amount*n*(wad*unit)/((d/trillion)*pt)).str();
}
}
std::vector<std::string> MorphoReader::quote_market(const BlockRef& block,const std::string& market,
    const std::string& leg,const std::string& raw,const UInt256& pt,bool costs){
    using namespace morpho;
    Pinned p(rpc_,values_,cached_hash_,block.hash);
    require(yield_tokens.contains(market),"Неизвестный рынок котировок Pendle");
    UInt256 amount(raw);
    require(amount!=0,"Нулевой объём котировки");
    std::string oracle="-";
    try {oracle=oracle_out(p,leg,amount,pt);} catch(const std::exception&){}
    try {
        if(leg=="redeem_pt") require(UInt256(block.timestamp)>=p.one(market,"e184c9be"),"Срок PT ещё не наступил");
        const auto answer=dex(p,market,leg,amount);
        Row result{"QUOTE",answer[0].str(),oracle,"0"};
        if(costs){auto [fee,impact]=included(p,market,leg,amount,answer);result.push_back(fee.str());result.push_back(impact.str());}
        return result;
    } catch(const std::exception&){
        bool absent=false;
        try {
            if(leg=="base_to_usdc" || leg=="usdc_to_base")
                absent=std::ranges::all_of(stable,[&](const auto& pool){return p.code(pool)=="0x";});
            else if(leg!="redeem_pt") absent=p.code(market)=="0x";
        } catch(const std::exception&){}
        return {"QUOTE","-",absent?oracle:"-",absent?"1":"0"};
    }
}
std::vector<std::string> MorphoReader::quote(const BlockRef& b,const Row& observation,
        const std::string& leg,const std::string& amount){
    if(!yield_tokens.contains(observation.at(26))) return {"QUOTE","-","-","0"};
    return quote_market(b,observation[26],leg,amount,UInt256(observation.at(16)),
                        observation[26]==current_market || (observation[30]!="-" && observation[15]!="unknown"));
}
std::vector<std::optional<UInt256>> MorphoReader::sale_batch(const BlockRef& block,const std::string& market,
                                                             const std::vector<UInt256>& amounts){
    using namespace morpho;
    require(yield_tokens.contains(market),"Неизвестный рынок Pendle для продажи");
    Pinned p(rpc_,values_,cached_hash_,block.hash);
    auto [pool,r]=stable_pool(p);
    // Эти два маршрута имеют проверенное разложение расходов для обычной котировки.
    if(pool!=uni2 && pool!=bal)return std::vector<std::optional<UInt256>>(amounts.size());
    const std::string uni_router="0x7a250d5630b4cf539739df2c5dacb4c659f2488d";
    bool local=false;
    if(pool==uni2){
        if(!p.cache_.contains("v2_formula")){
            try{p.cache_["v2_formula"]=p.digest(uni_router)=="ccef50da4af021b09ada39d78db5d281fffff81a57969c7028bccc1f50d37854"?"1":"0";}
            catch(const std::exception&){p.cache_["v2_formula"]="0";}
        }
        local=p.cache_.at("v2_formula")=="1";
    }
    std::vector<std::optional<UInt256>> output(amounts.size());
    std::vector<Call> first;
    std::vector<std::size_t> indices;
    for(std::size_t i=0;i<amounts.size();++i){
        if(amounts[i]==0){output[i]=0;continue;}
        first.push_back({router,"31562d05",{market,amounts[i].str(),susde},5});
        indices.push_back(i);
    }
    auto batch_calls=[&](const std::vector<Call>& legs){
        std::vector<std::optional<UInt256>> net;
        try{
            for(auto& row:p.calls(legs))net.push_back(row.at(0));
        }catch(const std::exception&){
            net.clear();
            for(auto& leg:legs){
                try{net.push_back(p.call(leg)[0]);}
                catch(const std::exception&){net.push_back({});}
            }
        }
        return net;
    };
    auto base=batch_calls(first);
    std::vector<Call> second;
    std::vector<std::size_t> destinations;
    for(std::size_t i=0;i<base.size();++i){
        if(!base[i] || *base[i]==0)continue;
        auto amount=*base[i];
        if(local){
            // UniswapV2Library.getAmountOut: комиссия 3/1000 включена до деления вниз.
            auto after=amount*997;
            auto value=after*r.first/(r.second*1000+after);
            if(!p.cache_.contains("v2_verified")){
                require(p.one(uni_router,"054d50d4",{amount.str(),r.second.str(),r.first.str()})==value,
                        "Результат getAmountOut расходится с известным runtime");
                p.cache_["v2_verified"]="1";
            }
            output[indices[i]]=value;continue;
        }
        if(pool==uni2)second.push_back({uni_router,"054d50d4",{amount.str(),r.second.str(),r.first.str()}});
        else if(pool==uni3)second.push_back({"0x61ffe014ba17989e743c5f6cb21bf9697530b21e","c6a5026a",
                                            {susde,usdc,amount.str(),"500","0"},4});
        else if(pool==curve)second.push_back({curve,"5e0d443f",{"1","0",amount.str()}});
        else second.push_back({"0xe39b5e3b6d74016b2f6a9673d7d7493b6df549d5","e969f6b3",
                {"160","0","0","0","0",pool_id,"0",susde,usdc,amount.str(),"192","0"}});
        destinations.push_back(indices[i]);
    }
    auto usdc_out=batch_calls(second);
    for(std::size_t i=0;i<usdc_out.size();++i)output[destinations[i]]=usdc_out[i];
    return output;
}
}
