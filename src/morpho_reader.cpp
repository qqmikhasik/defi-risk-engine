/// @file
/// @brief FR-POS-01/05, FR-RISK-01/02/03/13/16. Снимок позиции и полных входов оракула.
#include "morpho_reader.hpp"
#include "morpho_abi.hpp"
#include "morpho_feed.hpp"
#include <iomanip>
#include <sstream>
namespace defi_risk {
namespace {
using namespace morpho;
constexpr auto root_hash="9ffa898fbb7a84bc0753120c6020f933c6ef49e013adc259957a7bb68f159a57";
const std::string root="0x7281b7d67725a4fa37819915b2accb6438b7c3cc",
    primary="0x65ab0b4b8b741a30bd193c3909f9c9d85056a0a2",backup="0x37d542df8c1ec0a32867f2046696e41dc4748104",
    linear="0x9f1b325d13bb04ecb9fa53dfc48363ec69186bd7",base_feed="0xa569d910839ae8865da8f8e70fffb0cba869f961",
    quote_feed="0xc3866d726c204c0836e0677a31973c649888973d",current_pt="0x425c0ba61271e6b7a538a4c34a77ed825a81017c",
    current_sy="0xbf98480425a29197e5d99d003017f63a1e595d02",current_yt="0x44be6a203783175561a5606c00cf2d4a4a95bf1f",
    irm="0x870ac11d48b15db9a138cf899d20f13f79ba00bc",eth_feed="0x5f4ec3df9cbd43714fe2740f5e3616155c5b8419",
    usdc_feed="0x8fffffd4afb6115b954bd326cbe7b4ba576818f6";
constexpr auto gas_hash="0x0241bc08752ac730ba88009fe81aea9b3f1f14bd4a37cdca93f440aa61f76abc";
constexpr auto gas_tx="0x2c8dacd99129738f820f25fc41fcc5ca20cc5b927d73e1798723bbad6c5fe097";
constexpr auto year=365*86400;
UInt256 round_price(const Words& row,const BlockRef& b){
    require(row[1]!=0 && row[1]<number("8000000000000000000000000000000000000000000000000000000000000000") &&
            row[3]>0 && row[3]<=UInt256(b.timestamp),"Некорректный раунд оракула");
    return row[1];
}
void gas(Pinned& p,Row& row,const BlockRef& b,bool historic){
    if(b.number<22516665) return;
    auto result=p.calls({{eth_feed,"feaf968c",{},5},{usdc_feed,"feaf968c",{},5},
                         {eth_feed,"313ce567"},{usdc_feed,"313ce567"}});
    require(result[2][0]==8 && result[3][0]==8,"Неизвестный масштаб цены газа");
    if(historic) require(result[0][4]>=result[0][0] && result[1][4]>=result[1][0],"Незавершённый раунд цены газа");
    JsonDocument full(p.cache_.contains("gas_block")?p.cache_.at("gas_block"):p.rpc.request(p.gas_method,"["+json_string(b.hash)+",true]"));
    require(hex(full.text("$.hash"),32)==b.hash,"Другой блок для оценки газа");
    auto prices=full.texts("$.transactions","$.gasPrice");
    if(prices.empty()) return;
    std::uint64_t price{};
    if(historic && b.number==22516665){
        require(b.hash==gas_hash,"Неизвестный хеш блока образца газа");
        auto hashes=full.texts("$.transactions","$.hash");
        auto tx=std::find(hashes.begin(),hashes.end(),gas_tx);
        require(tx!=hashes.end(),"Нет транзакции образца газа");
        price=quantity(prices.at(tx-hashes.begin()));
    }else{
        std::vector<std::uint64_t> values;
        for(const auto& each:prices) values.push_back(quantity(each));
        std::nth_element(values.begin(),values.begin()+values.size()/2,values.end());
        price=values[values.size()/2];
    }
    auto n=UInt256(990824)*price*round_price(result[0],b)*1000000,d=wad*round_price(result[1],b);
    row[30]=(n/d+UInt256(n%d!=0)).str();row[31]=row[32]="0";row[33]=row[30];
}
struct Indices{UInt256 current,stored;bool cached;};
Indices indices(Pinned& p,const BlockRef& b,const std::string& sy,const std::string& yt){
    auto data=p.calls({{sy,"3ba0b9a9"},{yt,"d2a3584e"},{yt,"516399df"},{yt,"60e0a9e1"}});
    require(data[2][0]<=1 && data[0][0]!=0 && data[1][0]!=0,"Некорректный индекс Pendle");
    return {data[0][0],data[1][0],data[2][0]==1 && data[3][0]==b.number};
}
void redemption(Pinned& p,Row& row,const Indices& idx,const std::string& sy){
    auto redeem=p.one(sy,"cbe52ae3",{susde,wad.str()});
    require(redeem==wad,"Неизвестный коэффициент SY/sUSDe");
    row[34]=redeem.str();row[35]=(idx.cached?idx.stored:std::max(idx.current,idx.stored)).str();
}
std::vector<Call> linear_calls(){
    return {{root,"bd8f238e"},{root,"836efd31"},{root,"2289445e"},{root,"362a07ae"},
        {root,"ad891006"},{root,"ccc1b9cd"},{root,"498e8b6e"},{root,"f9e34447"},{root,"d83ed440"},
        {linear,"598e5451"},{linear,"204f83f9"},{linear,"d94073d4"},{linear,"feaf968c",{},5},
        {base_feed,"feaf968c",{},5},{quote_feed,"feaf968c",{},5},{current_market,"2c8ce6bc",{},3},{current_market,"e184c9be"},
        {current_sy,"3ba0b9a9"},{current_yt,"d2a3584e"},{current_yt,"516399df"},{current_yt,"60e0a9e1"},
        {current_sy,"cbe52ae3",{susde,wad.str()}},{current_market,"794052f3",{"0"},9},
        {eth_feed,"feaf968c",{},5},{usdc_feed,"feaf968c",{},5},{eth_feed,"313ce567"},{usdc_feed,"313ce567"}};
}
void prepare_linear(Pinned& p,const BlockRef& b,const std::string& mid,const std::string& user){
    // Идентификатор рынка и адрес оракула уже прочитаны у Morpho.
    // Цена газа, код компонентов, позиции и параметры фидов независимы на данном хеше.
    auto calls=linear_calls();
    calls.insert(calls.end(),{{morpho::morpho,"5c60e39a",{mid},6},{morpho::morpho,"93c52062",{mid,user},3},{root,"a035b1fe"}});
    std::vector<std::pair<std::string,std::string>> requests;
    for(const auto& c:calls) requests.emplace_back("eth_call",p.call_key(c));
    for(const auto& a:Row{root,"0x9b4655239e91dc9e1f7599bb88fba41b4542de5b",primary,backup,linear,irm})
        requests.emplace_back("eth_getCode","["+json_string(a)+","+p.pin+"]");
    requests.emplace_back(p.gas_method,"["+json_string(b.hash)+",true]");
    const auto out=::defi_risk::morpho::batch(p.rpc,requests);
    for(std::size_t i=0;i+1<out.size();++i)p.cache_[requests[i].second]=JsonDocument(out[i]).text("$");
    p.cache_["gas_block"]=out.back();
}
void current_linear(Pinned& p,Row& row,const BlockRef& b,const std::string& model){
    require(row[13]==usdc && row[14]==current_pt && row[41]==root && model==irm,"Неизвестный состав рынка MetaOracle");
    p.fetch_code({"0x9b4655239e91dc9e1f7599bb88fba41b4542de5b",primary,backup,linear,irm});
    for(const auto& [target,sha]:std::map<std::string,std::string>{
        {"0x9b4655239e91dc9e1f7599bb88fba41b4542de5b","d5b92a0b106843eef7726366e29eea307782ad533c12910cab32105c965c5e17"},
        {primary,"fe1a718fc20abec1b1e3dc25247022de657a7559a8ab39302a954fec05db9528"},
        {backup,"ffbedb8999e00d8dae66afeaffb6ebca40d7b52c2bc88669eee54d765f947eaf"},
        {linear,"bb4f637676809a73afa14b3096a21bda1b35d0970155d24000d14590dc99b0fe"},
        {irm,"bf55155ac66f5485cbebe3a3739b3928aef70955256a22fed95802541e72d7ea"}})
        require(p.digest(target)==sha,"Неизвестная версия контракта MetaOracle "+target);
    auto r=p.calls(linear_calls());
    const bool first=r[2][0]==r[0][0];
    require(address(r[0][0])==primary && address(r[1][0])==backup && (first || r[2][0]==r[1][0]) &&
        address(r[11][0])==current_pt && address(r[15][0])==current_sy && address(r[15][1])==current_pt &&
        address(r[15][2])==current_yt && r[10][0]==r[16][0],"Несогласованные контракты рынка");
    auto now=UInt256(b.timestamp), expiry=r[10][0], discount=r[9][0];
    auto discounted=wad-(expiry>now?expiry-now:UInt256{})*discount/year;
    auto base=round_price(r[13],b),quote=round_price(r[14],b),factor=UInt256(10000000000ULL)*base;
    require(r[12][1]==discounted && r[3][0]==discounted*1000000 && r[4][0]==discounted*factor/quote &&
        UInt256(row[16])==(first?r[3][0]:r[4][0]),"Цена MetaOracle расходится с действующей формулой");
    row[15]="linear";row[24]=expiry.str();row[26]=current_market;row[37]=(first?r[6][0]:r[8][0]).str();
    row[36]="0.000000253678335868";row[38]=(first?wad*1000000:wad*factor/quote).str();row[39]=discount.str();
    auto end=first?r[5][0]:r[7][0];
    if(end!=0 || !first){
        row.resize(first?50:52,"-");
        if(end!=0){row[48]=(first?r[4][0]:r[3][0]).str();row[49]=end.str();}
        if(!first){row[50]=factor.str();row[51]=quote.str();}
    }
    if((!first || r[5][0]!=0) && chainlink_stale_round(p.rpc,b,base_feed,std::stoull(r[13][3].str()))) row[6]="stale_oracle_feed";
    redemption(p,row,indices(p,b,current_sy,current_yt),current_sy);
    gas(p,row,b,false);
}
void twap(Pinned& p,Row& row,const BlockRef& b,const std::string& variant,bool paper,UInt256 liquidity){
    const auto oracle=row[41];
    std::string anchor=oracle,other,feed;
    if(variant=="meta_pendle_twap"){
        auto sources=p.calls({{oracle,"bd8f238e"},{oracle,"836efd31"}});
        anchor=address(sources[0][0]);other=address(sources[1][0]);
        require(p.digest(anchor)=="bc389728c9e034e9c950a76b6fdb535627d0a7df829597c62e186991cd57eea7","Неизвестный источник MetaOracle "+anchor);
        require(p.digest(other)=="ab1e66b26acdc0d2813d086debc8a04b4e4f05dc074c057f7d32dd56f5c2947d","Неизвестный источник MetaOracle "+other);
    }
    auto base=address(p.one(anchor,"f50a4718"));
    feed=base;p.cache_["watch_feed"]=base;
    if(variant=="ojo_pt_feed"){
        require(p.digest(base)=="77af73f06ef283696a0eacf8691276af25bbf800b66f6668a89ef3d53cefc0c3" &&
            p.digest("0x5aab95e3c6f9ba0ccfa0a17c2c7235633c7c6585")=="df3b4bf3a5402f0358a74bb0cc9c4a5516d297c6726ffc48f795ec435c502d77","Неизвестный фид Ojo");
        feed=address(p.one(base,"d84bd024"));
    }
    const std::string expected=variant=="meta_pendle_twap"?"70bddaad7480ad8361725c6c7cb4f85678cc7ca6eb46eda0c3fc32173340981f":
        variant=="ojo_pt_feed"?"82f62b3baa0eaa6b2d008859cb048f4b151a70318cc1dfca9790555803dba131":"1eb15aae9b1b4f3885ae81ed410c23f04d678cf1dbabadf3d7736f6304206795";
    require(p.digest(feed)==expected,"Неподдерживаемый компонент оракула "+feed);
    auto f=p.calls({{feed,"80f55605"},{feed,"26d89545"},{feed,"0aa33a24"},{feed,"feaf968c",{},5},{anchor,"ce4b5bbe"}});
    const auto market=address(f[0][0]);const auto window=f[1][0]; const auto scale=f[4][0];
    require(window>0 && f[2][0]==1,"Неизвестный вид TWAP");
    auto d=p.calls({{market,"2c8ce6bc",{},3},{market,"e184c9be"},{market,"883bdbfd",{"32","2",window.str(),"0"},4}});
    require(address(d[0][1])==row[14] && d[2][0]==32 && d[2][1]==2 && d[2][3]>=d[2][2],"Неизвестный залог или неверные накопленные ставки");
    auto sy=address(d[0][0]),yt=address(d[0][2]);
    auto idx=indices(p,b,sy,yt);
    row[15]=variant;row[24]=d[1][0].str();row[25]=window.str();row[26]=market;row[27]=f[3][3].str();
    row[42]=d[2][2].str();row[43]=d[2][3].str();row[44]=idx.current.str();row[45]=idx.stored.str();row[46]=idx.cached?"1":"0";row[47]=scale.str();
    auto price=f[3][1];
    if(variant=="meta_pendle_twap"){
        require(address(p.one(other,"f50a4718"))==feed,"Разные фиды TWAP в MetaOracle");
        const auto a=address(p.one(other,"dc53858c")), q=address(p.one(other,"56095e11"));
        auto r=p.calls({{a,"feaf968c",{},5},{q,"feaf968c",{},5},{other,"ce4b5bbe"},{oracle,"362a07ae"},
            {oracle,"ad891006"},{oracle,"2289445e"},{oracle,"ccc1b9cd"}});
        auto numerator=r[2][0]*round_price(r[0],b),denominator=round_price(r[1],b);
        auto active=address(r[5][0]);
        require(r[3][0]==scale*price && r[4][0]==numerator*price/denominator &&
            (active==anchor || active==other) && UInt256(row[16])==(active==anchor?r[3][0]:r[4][0]),"Неверные цены MetaOracle");
        row.resize(53,"-");row[48]=r[4][0].str();row[50]=numerator.str();row[51]=denominator.str();row[52]=active==anchor?"primary":"backup";
        if(r[6][0]>0) row[49]=r[6][0].str();
        if((active==other || r[6][0]>0) && (chainlink_stale_round(p.rpc,b,a,std::stoull(r[0][3].str())) ||
                chainlink_stale_round(p.rpc,b,q,std::stoull(r[1][3].str())))) row[6]="stale_oracle_feed";
    } else if(variant=="ojo_pt_feed"){
        auto adapter=address(p.one(base,"41299f94"));
        require(p.digest(adapter)=="b7a8a3dbd413d23e488c3fd8ba9c3d0fc06c3f5068997b27003f9e4bd958f638","Неизвестный адаптер Ojo");
        auto inner=address(p.one(adapter,"ea56d3db"));
        require(p.digest(inner)=="b5703c036ff592635a2d0089f73a34fd9618a81b84dcdeadd44df706ba6e1340","Неизвестный линейный оракул Ojo");
        auto r=p.calls({{inner,"204f83f9"},{inner,"d94073d4"},{adapter,"feaf968c",{},5},{base,"72b14462"},{inner,"598e5451"},{base,"7215b0bf"}});
        require(r[0][0]==d[1][0] && address(r[1][0])==row[14] && r[5][0]==86400 &&
             address(r[3][0])==(price<=r[2][1]?feed:adapter),"Несогласованные компоненты Ojo");
        row.resize(56,"-");row[50]=price.str();row[51]=r[2][1].str();row[52]=f[3][3].str();
        row[53]=r[2][3].str();row[54]=r[4][0].str();row[55]=price<=r[2][1]?"twap":"linear";
    } else require(scale*price==UInt256(row[16]),"Цена Morpho расходится с фидом TWAP");
    if((market==july_market || market==early_market) && b.number>=22516665){
        try { redemption(p,row,idx,sy);gas(p,row,b,true); }
        catch(const std::exception&){ if(paper)throw; }
        if(paper && row[30]!="-"){row.push_back("morpho-gas-22516665-v1");row.push_back(liquidity.str());}
    }
}
}
std::vector<std::string> MorphoReader::observe(const BlockRef& b,const std::string& market_id,const std::string& account,bool paper){
    using namespace morpho;
    const auto mid=hex(market_id,32),user=hex(account,20);
    Pinned p(rpc_,values_,cached_hash_,b.hash);
    if(archived_gas_) p.gas_method="dre_gasBlock";
    auto params=p.call({morpho::morpho,"2c3c9157",{mid},5});
    auto loan=address(params[0]),token=address(params[1]),oracle=address(params[2]),model=address(params[3]);
    require(loan!=zero && token!=zero && oracle!=zero,"Рынок "+mid+" не найден на блоке "+std::to_string(b.number));
    if(oracle==root && mid=="0x00f01e6f516adca8e48311fcbb9e86417ea8b8067d2c584dabb9d10edb220c5d") prepare_linear(p,b,mid,user);
    auto results=p.calls({{morpho::morpho,"5c60e39a",{mid},6},{morpho::morpho,"93c52062",{mid,user},3},{oracle,"a035b1fe"}});
    auto state=results[0],pos=results[1]; UInt256 rate;
    if(model!=zero){
        Row args;for(const auto& value:params) args.push_back(value.str());for(const auto& value:state) args.push_back(value.str());
        rate=p.one(model,"8c00bf6b",args);
    }
    Row row(48,"-");row[0]="EVENT";row[1]="start";row[2]=std::to_string(b.number);
    row[3]=b.hash;row[4]=b.parent_hash;row[5]=std::to_string(b.timestamp);row[6]="none";row[13]=loan;row[14]=token;
    row[15]="unknown";row[16]=results[2][0].str();row[17]=pos[2].str();row[18]=pos[1].str();row[19]=state[2].str();
    row[20]=state[3].str();row[21]=state[4].str();row[22]=rate.str();row[23]=params[4].str();row[28]=mid;row[41]=oracle;
    const auto sha=p.digest(oracle);
    if(sha==root_hash && mid=="0x00f01e6f516adca8e48311fcbb9e86417ea8b8067d2c584dabb9d10edb220c5d") current_linear(p,row,b,model);
    else if(sha==root_hash || sha=="035ac54a5a1dff503069ae83bfdef6e064be8d2354ebcde9ba6f28a4622c130f" ||
            sha=="d8f938bc77cef82ceef2ddca973c1e650479463c4296274f9f914dee56387001"){
        const auto kind=sha==root_hash?"meta_pendle_twap":sha.starts_with("d8f9")?"ojo_pt_feed":"pendle_pt_to_asset_twap";
        twap(p,row,b,kind,paper,state[0]-state[2]);
    }
    if(row[26]!="-") {
        try{row[29]=p.call({row[26],"794052f3",{"0"},9})[8].str();}
        catch(const std::exception&){}
    }
    feed_=values_.contains("watch_feed")?values_.at("watch_feed"):"";
    return row;
}
}
