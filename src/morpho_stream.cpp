/// @file
/// @brief FR-MODE-02/03/04/08, FR-DATA-01/02/07/08. Каноническая ветвь и доставка событий.
#include "morpho_stream.hpp"
#include "morpho_reader.hpp"
#include "morpho_recording.hpp"
#include "run_backtest.hpp"
#include <chrono>
#include <iostream>
#include <set>
#include <thread>
namespace defi_risk {
namespace {
using namespace morpho;
BlockRef get_header(EthereumRpc& rpc,std::string number){
    JsonDocument j(rpc.request("eth_getBlockByNumber","["+json_string(number)+",false]"));
    auto height=quantity(j.text("$.number"));
    require(number=="latest" || quantity(number)==height,"Заголовок другой высоты");
    return {height,hex(j.text("$.hash"),32),hex(j.text("$.parentHash"),32),
            static_cast<std::int64_t>(quantity(j.text("$.timestamp")))};
}
BlockRef coordinates(const Row& row){return {std::stoull(row.at(2)),row.at(3),row.at(4),std::stoll(row.at(5))};}
Row event(const BlockRef& b,const std::string& kind,const std::string& issue="none"){
    Row r(48,"-");r[0]="EVENT";r[1]=kind;r[2]=std::to_string(b.number);r[3]=b.hash;
    r[4]=b.parent_hash;r[5]=std::to_string(b.timestamp);r[6]=issue;
    return r;
}
void trim(Row& row){if(row.size()>2 && row[row.size()-2]=="morpho-gas-22516665-v1")row.resize(row.size()-2);}
std::string join(const Row& r,const char* separator){
    std::string result;for(const auto& s:r){if(!result.empty())result+=separator;result+=s;}return result;
}
}
/// @cond INTERNAL
struct MorphoStream::State {
    State(const std::filesystem::path& recording,bool replay,const std::filesystem::path& journal,int lease,const MorphoRange* history)
        :record(recording,replay,journal,lease),range(history){}
    MorphoRecording record;
    const MorphoRange* range{};
    std::vector<std::unique_ptr<EthereumRpc>> owned;
    std::vector<EthereumRpc*> nodes;
    std::vector<std::unique_ptr<MorphoReader>> readers;
    std::size_t node{};
    std::string market,account,paused;
    bool paper{},first_history{},unknown_ancestor{},initial_live{};
    std::deque<BlockRef> backlog;
    std::map<std::uint64_t,BlockRef> accepted;
    std::map<std::string,Row> observations;
    std::map<Row,Row> quotes;
    std::deque<Row> queue;
    std::map<std::string,std::set<std::uint64_t>> delivered;
    void inspect(const Row& row){
        if(row.empty() || row[0]!="EVENT")return;
        auto b=coordinates(row);const auto& kind=row[1];
        if(kind=="log"){delivered[b.hash].insert(std::stoull(row[8]));return;}
        if(kind=="interrupted"){paused=row[6];return;}
        if(kind=="reorg"){
            paused="reorganization";unknown_ancestor=row[7]=="-";
            if(!unknown_ancestor){
                auto it=std::find_if(accepted.begin(),accepted.end(),[&](const auto& entry){return entry.second.hash==row[7];});
                require(it!=accepted.end(),"Предок реорганизации отсутствует");
                accepted.erase(std::next(it),accepted.end());
            }
            return;
        }
        if(kind=="recovered")paused.clear();
        if(row[13]!="-"){
            // Архив диапазона хранит все принятые состояния. Предыдущие котировки
            // при необходимости читаются от текущего блока назад по хешам родителей.
            if(range && !observations.contains(b.hash)){
                observations.clear();
                accepted.clear();
                quotes.clear();
            }
            observations[b.hash]=row;accepted[b.number]=b;
            delivered.erase(b.hash);
        }
    }
    void setup(const Row& req){
        paper=req.at(1)!="live";market=hex(req.at(2),32);account=paper?zero:hex(req.at(3),20);
        record.identify(req);
        if(range)nodes.push_back(range->rpc);
        else for(std::size_t i=4;i<req.size();++i){
            owned.push_back(std::make_unique<EthereumRpc>(req[i]));nodes.push_back(owned.back().get());
        }
        for(auto* rpc:nodes)readers.push_back(std::make_unique<MorphoReader>(*rpc,range!=nullptr));
    }
    Row init(){
        std::string failure="Нет доступного начального снимка выбранного рынка Ethereum";
        for(std::size_t i=0;i<nodes.size();++i){
            try{
                if(quantity(JsonDocument(nodes[i]->request("eth_chainId","[]")).text("$"))!=1)continue;
                auto head=get_header(*nodes[i],range?tag(range->first):"latest");
                auto row=readers[i]->observe(head,market,account,paper);
                first_history=range!=nullptr;initial_live=!range && !paper;node=i;return row;
            }catch(const std::exception& e){failure=e.what();}
        }
        throw std::invalid_argument(failure);
    }
    std::deque<Row> block_events(const BlockRef& head){
        const auto old=accepted.rbegin()->second;
        require(head.number==old.number+1 && head.parent_hash==old.hash,"Нарушена связь блоков");
        auto obs=readers[node]->observe(head,market,account,paper);
        trim(obs);
        Row addresses{morpho::morpho,obs.at(41)};
        if(obs[26]!="-")addresses.push_back(obs[26]);
        const auto feed=readers[node]->watched_feed();
        if(!feed.empty())addresses.push_back(feed);
        Row wrapped;for(const auto& a:addresses)wrapped.push_back(json_string(a));
        JsonDocument logs(nodes[node]->request("eth_getLogs","[{\"blockHash\":"+json_string(head.hash)+",\"address\":["+join(wrapped,",")+"]}]"));
        std::map<std::uint64_t,std::string> unique;
        std::vector<std::pair<std::uint64_t,Row>> output;
        for(std::size_t i=0,n=logs.size("$");i<n;++i){
            auto raw=logs.value("$["+std::to_string(i)+"]");JsonDocument l(raw);
            auto addr=hex(l.text("$.address"),20);
            require(hex(l.text("$.blockHash"),32)==head.hash && quantity(l.text("$.blockNumber"))==head.number &&
                (!l.contains("$.removed") || l.value("$.removed")=="false") &&
                std::find(addresses.begin(),addresses.end(),addr)!=addresses.end(),"Лог относится к другой ветви или контракту");
            auto topics=l.texts("$.topics","$");for(auto& t:topics)t=hex(t,32);
            if(addr==morpho::morpho && (topics.size()<2 || std::find(topics.begin()+1,topics.end(),market)==topics.end()))continue;
            auto index=quantity(l.text("$.logIndex"));
            auto [it,fresh]=unique.emplace(index,raw);require(fresh || raw==it->second,"Два значения одного лога");
            if(!fresh || delivered[head.hash].contains(index))continue;
            auto row=event(head,"log");row[8]=std::to_string(index);row[10]=addr;
            row[11]=topics.empty()?"-":join(topics,",");row[12]=l.text("$.data");
            if(topics.size()==2 && topics[0]==rate_event)row[40]=decode(row[12],1)[0].str();
            output.emplace_back(index,std::move(row));
        }
        if(range)std::sort(output.begin(),output.end(),[](const auto& a,const auto& b){return a.first<b.first;});
        std::deque<Row> rows;for(auto& [index,row]:output) rows.push_back(std::move(row));
        obs[1]="end_block";obs[9]=std::to_string(old.timestamp);
        rows.push_back(std::move(obs));return rows;
    }
    Row interrupt(const std::string& issue){
        if(paused==issue)return {};
        return event(accepted.rbegin()->second,"interrupted",issue);
    }
    void prepare_backlog(const BlockRef& from,const BlockRef& head){
        auto end=std::min(from.number+12,head.number);
        std::vector<std::pair<std::string,std::string>> requests;
        for(auto number=from.number+1;number<=end && number<head.number;++number)
            requests.emplace_back("eth_getBlockByNumber","["+json_string(tag(number))+",false]");
        std::deque<BlockRef> blocks;
        for(auto& raw:batch(*nodes[node],requests)){
            JsonDocument json(raw);
            blocks.push_back({quantity(json.text("$.number")),hex(json.text("$.hash"),32),hex(json.text("$.parentHash"),32),
                              static_cast<std::int64_t>(quantity(json.text("$.timestamp")))});
        }
        if(end==head.number)blocks.push_back(head);
        auto previous=from;
        for(const auto& block:blocks){
            require(block.number==previous.number+1 && block.parent_hash==previous.hash,"Каноническая ветвь сменилась во время догрузки");
            previous=block;
        }
        backlog=std::move(blocks);
    }
    Row poll(){
        auto old=accepted.rbegin()->second;
        if(range){
            if(first_history){
                // Позиция открыта по состоянию конца этого блока. Все его логи уже учтены.
                first_history=false;
                auto row=observations.at(old.hash);
                trim(row);
                row[1]="end_block";
                return row;
            }
            if(old.number>=range->last)return {"EOF"};
            queue=block_events(get_header(*nodes[node],tag(old.number+1)));
            return {};
        }
        if(unknown_ancestor)return {};
        if(!backlog.empty()){
            try{
                queue=block_events(backlog.front());
                backlog.pop_front();
                return {};
            }catch(const std::exception&){backlog.clear();}
        }
        std::map<std::size_t,BlockRef> heads;
        for(std::size_t i=0;i<nodes.size();++i){
            try{
                if(i!=node && quantity(JsonDocument(nodes[i]->request("eth_chainId","[]")).text("$"))!=1)continue;
                heads[i]=get_header(*nodes[i],"latest");
            }catch(const std::exception&){}
        }
        if(heads.empty())return interrupt("disconnected");
        const auto highest=std::max_element(heads.begin(),heads.end(),[](const auto& a,const auto& b){return a.second.number<b.second.number;});
        const auto& head=highest->second;
        if(std::any_of(heads.begin(),heads.end(),[&](const auto& x){return x.second.number==head.number && x.second.hash!=head.hash;}))
            return interrupt("node_disagreement");
        if(head.number<old.number)return interrupt("lagging_node");
        if(!heads.contains(node) || heads.at(node).number<head.number){
            auto issue=heads.contains(node)?"lagging_node":"disconnected";
            node=highest->first;if(paused.empty())return interrupt(issue);
        }
        try{
            auto parent_ok=head.number==old.number?head.hash==old.hash:head.number==old.number+1?head.parent_hash==old.hash:
                get_header(*nodes[node],tag(old.number)).hash==old.hash;
            if(!parent_ok){
                auto row=event(head,"reorg","reorganization");
                for(auto it=accepted.rbegin();it!=accepted.rend();++it){
                    if(it->first<=head.number && get_header(*nodes[node],tag(it->first)).hash==it->second.hash){
                        row[7]=it->second.hash;break;
                    }
                }
                return row;
            }
            if(head.number>old.number+1){
                initial_live=false;
                if(paused.empty())return interrupt("stale_data");
                prepare_backlog(old,head);
                queue=block_events(backlog.front());backlog.pop_front();
                return {};
            }
            if(head.number>old.number){
                initial_live=false;
                auto next=head.number==old.number+1?head:get_header(*nodes[node],tag(old.number+1));
                queue=block_events(next);
            }else if(initial_live && paused.empty()){
                // Первое решение опирается на заново подтверждённую текущую вершину.
                initial_live=false;
                auto row=observations.at(old.hash);trim(row);row[1]="end_block";return row;
            }else if(!paused.empty()){
                auto row=observations.at(old.hash);trim(row);row[1]="recovered";row[6]="none";return row;
            }
        }catch(const std::exception& e){
            // Рабочие заголовки не гарантируют доступность состояния EIP-1898 на том же узле.
            // Пробуем другой узел лишь после совпадения канонической вершины.
            for(std::size_t offset=1;offset<nodes.size();++offset){
                auto other=(node+offset)%nodes.size();
                if(heads.contains(other) && heads.at(other)==head){node=other;break;}
            }
            if(paused.empty() && !stop_requested())std::cerr<<"Источник Morpho: "<<e.what()<<"\n";
            return interrupt("disconnected");
        }
        return {};
    }
    Row next(){
        while(!stop_requested()){
            if(!queue.empty()){auto row=std::move(queue.front());queue.pop_front();return row;}
            auto row=poll();if(!row.empty())return row;
            if(queue.empty() && !range)for(int i=0;i<10 && !stop_requested();++i)std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
        throw MorphoStopped{};
    }
    BlockRef historical_parent(const BlockRef& child){
        if(stop_requested())throw MorphoStopped{};
        auto parent=get_header(*range->rpc,tag(child.number-1));
        require(parent.hash==child.parent_hash,"Хеш родителя в архиве не совпадает с принятой ветвью");
        return parent;
    }
    Row historical_quote(MorphoReader& reader,const BlockRef& block,const Row& req){
        auto snapshot=reader.observe(block,market,account,paper);
        return reader.quote(block,snapshot,req.at(2),req.at(3));
    }
    Row quote(const Row& req){
        if(quotes.contains(req))return quotes.at(req);
        if(!observations.contains(req[1])){
            if(range && !accepted.empty()){
                auto block=accepted.rbegin()->second;
                while(block.number>range->first){
                    block=historical_parent(block);
                    if(block.hash==req[1]){
                        MorphoReader reader(*range->rpc,true);
                        return historical_quote(reader,block,req);
                    }
                }
            }
            return {"QUOTE","-","-","0"};
        }
        const auto& row=observations.at(req[1]);
        const auto block=coordinates(row);
        auto result=readers[node]->quote(block,row,req.at(2),req.at(3));
        for(std::size_t offset=1;result[1]=="-" && result[3]=="0" && offset<nodes.size();++offset){
            auto other=(node+offset)%nodes.size();
            try{
                if(mainnet_node(other))
                    result=readers[other]->quote(block,row,req.at(2),req.at(3));
            }catch(const std::exception&){}
        }
        if(result.at(1)!="-" || result.at(3)=="1")quotes[req]=result;
        return result;
    }
    bool mainnet_node(std::size_t next) const{
        return next==node || quantity(JsonDocument(nodes[next]->request("eth_chainId","[]")).text("$"))==1;
    }
    Row sale(const Row& request){
        const auto& snapshot=observations.at(request.at(1));
        const auto block=coordinates(snapshot);
        Row result(request.size()-1,"-");
        result[0]="SALE_BATCH";
        for(std::size_t offset=0;offset<nodes.size();++offset){
            if(stop_requested())throw MorphoStopped{};
            std::vector<std::size_t> indices;
            std::vector<UInt256> amounts;
            for(std::size_t i=1;i<result.size();++i){
                if(result[i]!="-")continue;
                indices.push_back(i);
                amounts.emplace_back(request[i+1]);
            }
            if(amounts.empty())break;
            const auto next=(node+offset)%nodes.size();
            try{
                if(!mainnet_node(next))continue;
                // Каждый ответ относится к тому же каноническому хешу. Уже полученные
                // объёмы сохраняются, у резервного узла запрашиваем только пропуски.
                auto net=readers[next]->sale_batch(block,snapshot.at(26),amounts);
                require(net.size()==indices.size(),"Нарушена размерность пакетной котировки");
                for(std::size_t i=0;i<net.size();++i)
                    if(net[i])result[indices[i]]=net[i]->str();
            }catch(const std::exception&){}
        }
        return result;
    }
    Row rate_history(const Row& request){
        const auto& row=observations.at(request.at(1));
        std::string failure;
        for(std::size_t offset=0;offset<nodes.size();++offset){
            if(stop_requested())throw MorphoStopped{};
            const auto next=(node+offset)%nodes.size();
            try{
                if(mainnet_node(next))return readers[next]->history(coordinates(row),row.at(26),std::stoi(request.at(2)));
            }catch(const std::exception& e){failure=e.what();}
        }
        if(!failure.empty())std::cerr<<"История Pendle: "<<failure<<"\n";
        return {"HISTORY","-"};
    }
    Row prior(const Row& req){
        if(!observations.contains(req[1]))return {"PRIOR","-"};
        auto current=coordinates(observations.at(req[1]));
        auto proven=[&](const BlockRef& b,const Row& value)->Row{
            if(value.at(1)=="-" || value.at(2)=="-" || UInt256(value[2])==0)return {};
            return {"PRIOR",std::to_string(b.number),b.hash,b.parent_hash,std::to_string(b.timestamp),value[1],value[2]};
        };
        if(range){
            MorphoReader reader(*range->rpc,true);
            while(current.number>range->first){
                current=historical_parent(current);
                auto result=proven(current,historical_quote(reader,current,req));
                if(!result.empty())return result;
            }
            return {"PRIOR","-"};
        }
        for(auto it=accepted.lower_bound(current.number);it!=accepted.begin();){
            const auto& b=(--it)->second;
            auto result=quote({"QUOTE",b.hash,req.at(2),req.at(3)});
            auto candidate=proven(b,result);
            if(!candidate.empty())return candidate;
        }
        return {"PRIOR","-"};
    }
};
/// @endcond
MorphoStream::MorphoStream(const std::filesystem::path& recording,bool replay,const std::filesystem::path& journal,
                           int lease,const MorphoRange* history):state_(std::make_unique<State>(recording,replay,journal,lease,history)){}
MorphoStream::~MorphoStream()=default;
std::vector<std::string> MorphoStream::request(const Row& req,bool stoppable){
    auto& s=*state_;if(stoppable && stop_requested())throw MorphoStopped{};
    if(req==Row{"META"}){
        if(s.range)return {"META",s.range->version,s.range->digest,"native-sale-batch"};
        if(s.record.checkpoint && s.record.schema==2)return {"META","-","-","checkpoint","native-sale-batch"};
        if(s.record.checkpoint)return {"META","-","-","checkpoint"};
        if(s.record.replay && s.record.schema==2)return {"META",s.record.version,s.record.digest,"native-sale-batch"};
        return {"META",s.record.version,s.record.digest};
    }
    if(req==Row{"ACCEPT"}){
        bool last=s.record.restoring;s.record.accept(s.queue);
        if(last && !s.record.restoring)s.queue=std::move(s.record.saved_queue);
        return {"ACCEPTED"};
    }
    const bool init=req.at(0)=="INIT";auto key=init?Row{"INIT"}:req;
    if(init && !s.record.replay)s.setup(req);
    Row result;
    if(s.record.replay || s.record.restoring)result=s.record.recorded(key);
    else{
        if(init)result=s.init();
        else if(req[0]=="NEXT")result=s.next();
        else if(req[0]=="QUOTE")result=s.quote(req);
        else if(req[0]=="SALE_BATCH")result=s.sale(req);
        else if(req[0]=="PRIOR")result=s.prior(req);
        else if(req[0]=="HISTORY")result=s.rate_history(req);
        else throw std::invalid_argument("Неизвестный запрос к источнику");
        if(stoppable && stop_requested())throw MorphoStopped{};
        s.record.stage(key,result);
    }
    s.inspect(result);
    if(key[0]=="QUOTE" && result.size()>=4 && result[1]!="-")s.quotes[key]=result;
    return result;
}
void MorphoStream::finish(){state_->record.finish();}
}
