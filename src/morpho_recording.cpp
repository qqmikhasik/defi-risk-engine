/// @file
/// @brief FR-MODE-04/08. Атомарный префикс и совместимость с форматом paper-stream-v1.
#include "morpho_recording.hpp"
#include <fcntl.h>
#include <unistd.h>
#include <sys/stat.h>
#include <memory>

/// @cond SYSTEM_ABI
extern "C" {
struct evp_md_ctx_st;
struct evp_md_st;
evp_md_ctx_st* EVP_MD_CTX_new();
void EVP_MD_CTX_free(evp_md_ctx_st*);
const evp_md_st* EVP_sha256();
int EVP_DigestInit_ex(evp_md_ctx_st*,const evp_md_st*,void*);
int EVP_DigestUpdate(evp_md_ctx_st*,const void*,std::size_t);
int EVP_DigestFinal_ex(evp_md_ctx_st*,unsigned char*,unsigned*);
struct sqlite3_stmt;
int sqlite3_open_v2(const char*,sqlite3**,int,const char*);
int sqlite3_close(sqlite3*);
int sqlite3_prepare_v2(sqlite3*,const char*,int,sqlite3_stmt**,const char**);
int sqlite3_bind_text(sqlite3_stmt*,int,const char*,int,void(*)(void*));
int sqlite3_step(sqlite3_stmt*);
const unsigned char* sqlite3_column_text(sqlite3_stmt*,int);
int sqlite3_finalize(sqlite3_stmt*);
const char* sqlite3_errmsg(sqlite3*);
}
/// @endcond
namespace defi_risk {
namespace {
using namespace morpho;
std::string array(const Row& row,bool encode){
    std::string result="[";
    for(const auto& s:row){if(result.size()>1)result+=",";result+=encode?json_string(s):s;}
    return result+"]";
}
Row sql(sqlite3* db,const char* command,Row args={}){
    sqlite3_stmt* raw=nullptr;
    require(sqlite3_prepare_v2(db,command,-1,&raw,nullptr)==0,"Ошибка SQL в сетевой точке");
    std::unique_ptr<sqlite3_stmt,decltype(&sqlite3_finalize)> stmt(raw,sqlite3_finalize);
    for(std::size_t i=0;i<args.size();++i) require(sqlite3_bind_text(raw,i+1,args[i].data(),args[i].size(),nullptr)==0,"Ошибка параметра SQL");
    Row values;
    int rc{};
    while((rc=sqlite3_step(raw))==100){
        const auto* data=sqlite3_column_text(raw,0);values.emplace_back(data?reinterpret_cast<const char*>(data):"");
    }
    require(rc==101,sqlite3_errmsg(db));
    return values;
}
std::string read_file(const std::filesystem::path& p){
    std::ifstream f(p,std::ios::binary);require(bool(f),"Не удалось открыть запись доставки");
    return {std::istreambuf_iterator<char>(f),std::istreambuf_iterator<char>()};
}
std::string wire_field(const JsonDocument& json,const std::string& path){
    if(!json.contains(path))return "-";
    auto value=json.value(path);
    if(value=="null")return "-";
    if(value.starts_with('"'))return json.text(path);
    if(value=="true")return "1";
    if(value=="false")return "0";
    return value;
}
Row legacy_event(const JsonDocument& item) {
    // Курсор Python сохранял ещё не выданный хвост блока в структурированном виде.
    const std::string o="$.observation.";
    Row row(48,"-");
    row[0]="EVENT";row[1]=item.text("$.kind");
    row[2]=wire_field(item,"$.header.number");row[3]=item.text("$.header.hash");row[4]=item.text("$.header.parent");
    row[5]=wire_field(item,"$.header.timestamp");row[6]=item.text("$.issue");
    row[7]=wire_field(item,"$.ancestor");if(row[7].empty())row[7]="-";
    row[8]=wire_field(item,"$.index");row[9]=wire_field(item,"$.parent_timestamp");
    row[10]=wire_field(item,"$.log.address");row[12]=wire_field(item,"$.log.data");
    if(item.contains("$.log.topics")){
        auto topics=item.texts("$.log.topics","$");
        if(!topics.empty()){
            row[11]=topics.front();for(std::size_t i=1;i<topics.size();++i)row[11]+=","+topics[i];
            if(topics.size()==2 && hex(topics.front(),32)==rate_event)row[40]=decode(row[12],1)[0].str();
        }
    }
    const Row names{"loan_token","collateral_token","oracle_type","oracle_price","collateral","borrow_shares",
        "total_borrow_assets","total_borrow_shares","last_update","borrow_rate_wad","lltv_wad","expiry",
        "twap_seconds","pendle_market","feed_updated_at","market_id","log_implied_rate_wad","gas_usdc",
        "protocol_fee_usdc","slippage_usdc","rebalance_cost_usdc","redemption_num","redemption_den",
        "stress_rate","switch_seconds","base_price","discount_wad"};
    for(std::size_t i=0;i<names.size();++i)row[13+i]=wire_field(item,o+names[i]);
    const Row twap{"oracle","twap_cumulative_before","twap_cumulative_now","twap_sy_index",
        "twap_py_index","twap_index_cached","twap_scale"};
    for(std::size_t i=0;i<twap.size();++i)row[41+i]=wire_field(item,o+twap[i]);
    if(wire_field(item,o+"switch_at")!="-" || row[15]=="ojo_pt_feed" || row[15]=="meta_pendle_twap" ||
            wire_field(item,o+"linear_numerator")!="-"){
        row.push_back(wire_field(item,o+"reserve_price"));
        row.push_back(wire_field(item,o+"switch_at"));
    }
    if(wire_field(item,o+"linear_numerator")!="-"){
        row.push_back(wire_field(item,o+"linear_numerator"));row.push_back(wire_field(item,o+"linear_denominator"));
    }
    if(row[15]=="meta_pendle_twap"){
        row.push_back(wire_field(item,o+"meta_backup_numerator"));row.push_back(wire_field(item,o+"meta_backup_denominator"));
        row.push_back(wire_field(item,o+"meta_active")==wire_field(item,o+"meta_primary")?"primary":"backup");
    } else if(row[15]=="ojo_pt_feed"){
        for(const auto& key:Row{"hybrid_twap","hybrid_linear","hybrid_twap_at","hybrid_linear_at","hybrid_discount","hybrid_active"})
            row.push_back(wire_field(item,o+key));
    }
    if(row[1]=="end_block" && row[6]=="none" && wire_field(item,o+"stale_oracle_feed")=="1")row[6]="stale_oracle_feed";
    return row;
}
std::string prefix_header(unsigned schema){return "{\"schema\":"+std::to_string(schema)+"}\n";}
}
/// @cond INTERNAL
struct MorphoRecording::Digest {
    std::unique_ptr<evp_md_ctx_st,decltype(&EVP_MD_CTX_free)> context{EVP_MD_CTX_new(),EVP_MD_CTX_free};
    Digest(){require(context && EVP_DigestInit_ex(context.get(),EVP_sha256(),nullptr)==1,"Не удалось начать SHA-256 записи");}
    void update(std::string_view bytes){
        require(EVP_DigestUpdate(context.get(),bytes.data(),bytes.size())==1,"Не удалось обновить SHA-256 записи");
    }
    std::string finish(){
        unsigned char bytes[32];unsigned count{};
        require(EVP_DigestFinal_ex(context.get(),bytes,&count)==1 && count==32,"Не удалось завершить SHA-256 записи");
        std::string hash;
        for(auto byte:bytes){hash+="0123456789abcdef"[byte>>4];hash+="0123456789abcdef"[byte&15];}
        return hash;
    }
};
/// @endcond
MorphoRecording::MorphoRecording(std::filesystem::path path,bool playing,const std::filesystem::path& journal,int lease)
    :replay(playing),checkpoint(!playing && lease>=0),path_(std::move(path)),lease_(lease),checkpoint_path_(journal.string()+".source.sqlite"){
    if(replay){
        auto bytes=read_file(path_);
        std::vector<std::pair<std::size_t,std::string>> lines;
        for(std::size_t pos=0;pos<bytes.size();){
            auto e=bytes.find('\n',pos);if(e==std::string::npos)e=bytes.size();
            lines.emplace_back(pos,bytes.substr(pos,e-pos));pos=e+1;
        }
        require(lines.size()>=3,"Неподдерживаемая схема записи сети");
        JsonDocument header(lines.front().second);
        const auto format=header.value("$.schema");
        require(format=="1" || format=="2","Неподдерживаемая схема записи сети");
        schema=format=="2"?2:1;
        const auto plain="{\"schema\":"+format+"}";
        const auto with_source="{\"schema\":1,\"source\":\"synthetic-paper-fixture-v1\"}";
        const auto reverse="{\"source\":\"synthetic-paper-fixture-v1\",\"schema\":1}";
        auto meta=header.value("$");
        require(meta==plain || meta==with_source || meta==reverse,"Неподдерживаемая схема записи сети");
        version=header.contains("$.source")?header.text("$.source"):(schema==2?"paper-stream-v2":"paper-stream-v1");
        require((schema==2 && !header.contains("$.source")) || (schema==1 && (version=="paper-stream-v1" || version=="synthetic-paper-fixture-v1")),"Неизвестный источник записи сети");
        digest=sha256_hex(std::string_view(bytes).substr(0,lines.back().first));
        require(JsonDocument(lines.back().second).value("$")=="{\"sha256\":"+json_string(digest)+"}","SHA-256 записи сети не совпадает с её содержимым");
        for(std::size_t i=1;i+1<lines.size();++i)frames_.push_back(std::move(lines[i].second));
        return;
    }
    if(!checkpoint)return;
    struct stat st{};require(fstat(lease,&st)==0,"Не удалось проверить файл источника");
    try{
        require(sqlite3_open_v2((journal.string()+".source.sqlite").c_str(),&db_,2,nullptr)==0,"Ошибка открытия SQLite");
        sql(db_,"PRAGMA trusted_schema=OFF");
        if(st.st_size==0){
            sql(db_,"BEGIN IMMEDIATE");sql(db_,"PRAGMA application_id=1146242354");
            sql(db_,"CREATE TABLE meta(key TEXT PRIMARY KEY,value TEXT NOT NULL)");
            sql(db_,"CREATE TABLE batches(id INTEGER PRIMARY KEY,frames TEXT NOT NULL)");
            sql(db_,"COMMIT");
        }else require(sql(db_,"PRAGMA application_id")==Row{"1146242354"},"Чужой файл на месте сетевой точки восстановления");
        for(const auto& batch:sql(db_,"SELECT frames FROM batches ORDER BY id")){
            JsonDocument data(batch);const auto count=data.size("$");sizes_.push_back(count);
            for(std::size_t i=0;i<count;++i){
                JsonDocument frame(data.value("$["+std::to_string(i)+"]"));
                auto encoded="["+array(frame.texts("$[0]","$"),true)+","+array(frame.texts("$[1]","$"),true)+"]";
                frames_.push_back(encoded);prefix_.push_back(encoded);
            }
        }
        restoring=!sizes_.empty();accepted_=restoring;
        if(restoring){
            auto format=sql(db_,"SELECT value FROM meta WHERE key='delivery_schema'");
            require(format.empty() || format==Row{"2"},"Неизвестный формат сетевой точки");
            schema=format.empty()?1:2;
        }
        const auto queue_frames=sql(db_,"SELECT value FROM meta WHERE key='pending_v2'");
        if(restoring && queue_frames.empty()){
            for(const auto& cursor:sql(db_,"SELECT value FROM meta WHERE key='cursor'")){
                JsonDocument data(cursor);
                for(std::size_t i=0,n=data.size("$.queue");i<n;++i)
                    saved_queue.push_back(legacy_event(JsonDocument(data.value("$.queue["+std::to_string(i)+"]"))));
            }
        }
        for(const auto& queue:queue_frames){
            JsonDocument data(queue);
            for(std::size_t i=0,n=data.size("$");i<n;++i)saved_queue.push_back(data.texts("$["+std::to_string(i)+"]","$"));
        }
    }catch(...){if(db_)sqlite3_close(db_);db_=nullptr;throw;}
}
MorphoRecording::~MorphoRecording(){
    if(output_fd_>=0)close(output_fd_);
    if(!db_)return;
    sqlite3_close(db_);
    // Пустая точка после отказа при INIT не связывает следующий запуск с протоколом.
    struct stat held{},named{};
    if(!accepted_ && fstat(lease_,&held)==0 && lstat(checkpoint_path_.c_str(),&named)==0 &&
       held.st_dev==named.st_dev && held.st_ino==named.st_ino) unlink(checkpoint_path_.c_str());
}
void MorphoRecording::identify(const Row& req){
    if(!checkpoint)return;
    std::string path=path_.empty()?"null":json_string(std::filesystem::weakly_canonical(path_).string());
    auto value="["+array({req.at(1),req.at(2),req.at(3)},true)+",null,"+path+"]";
    if(restoring){
        auto old=sql(db_,"SELECT json(value) FROM meta WHERE key='identity'");
        require(old==Row{value},"Рынок, счёт или путь записи отличаются от незавершённого прогона");
        if(!path_.empty())open_output();
    }else{
        if(!path_.empty())require(!std::filesystem::exists(std::filesystem::symlink_status(path_)),"Путь записи доставки уже занят");
        sql(db_,"INSERT OR REPLACE INTO meta VALUES('identity',?)",{value});
        sql(db_,"INSERT OR REPLACE INTO meta VALUES('delivery_schema','2')");
    }
}
void MorphoRecording::append(std::string_view bytes){
    for(std::size_t pos=0;pos<bytes.size();){
        auto n=write(output_fd_,bytes.data()+pos,bytes.size()-pos);
        if(n<0 && errno==EINTR)continue;
        require(n>0,"Ошибка записи доставки");pos+=static_cast<std::size_t>(n);
    }
    if(digest_)digest_->update(bytes);
}
void MorphoRecording::open_output(){
    if(path_.empty() || output_fd_>=0)return;
    const auto header=prefix_header(schema);
    digest_=std::make_unique<Digest>();
    if(!restoring){
        output_fd_=open(path_.c_str(),O_CREAT|O_EXCL|O_WRONLY|O_NOFOLLOW|O_CLOEXEC,0600);
        require(output_fd_>=0,"Путь записи доставки уже занят");append(header);return;
    }
    auto tmp=path_.string()+".recover-XXXXXX";
    output_fd_=mkstemp(tmp.data());require(output_fd_>=0,"Не удалось создать восстановленную запись");
    try{
        append(header);
        for(const auto& frame:prefix_)append(frame+"\n");
        require(fsync(output_fd_)==0,"Не удалось подтвердить содержимое записи");
        if(std::filesystem::exists(std::filesystem::symlink_status(path_))){
            require(std::filesystem::is_regular_file(std::filesystem::symlink_status(path_)),"Для восстановления требуется обычный файл доставки");
            std::ifstream previous(path_,std::ios::binary),rebuilt(tmp,std::ios::binary);
            require(previous && rebuilt,"Не удалось проверить сохранённую запись");
            using It=std::istreambuf_iterator<char>;
            if(!std::equal(It(previous),It(),It(rebuilt),It()))require(link(path_.c_str(),(tmp+".damaged").c_str())==0,
                    "Не удалось сохранить прежнюю запись");
        }
        require(rename(tmp.c_str(),path_.c_str())==0,"Не удалось заменить запись");
        prefix_.clear();
    }catch(...){close(output_fd_);output_fd_=-1;unlink(tmp.c_str());throw;}
}
MorphoRecording::Row MorphoRecording::recorded(const Row& req){
    if(replay && frames_.empty() && req==Row{"NEXT"})return {"EOF"};
    require(!frames_.empty() && (replay || (!sizes_.empty() && sizes_.front()>0)),"Запрос за границей подтверждённого события");
    JsonDocument frame(frames_.front());
    require(frame.texts("$[0]","$")==req,"Порядок запросов расходится с записью. Проверьте настройки прогона");
    auto response=frame.texts("$[1]","$");frames_.pop_front();if(restoring)--sizes_.front();return response;
}
void MorphoRecording::stage(const Row& req,const Row& reply){if(checkpoint)staged_.push_back("["+array(req,true)+","+array(reply,true)+"]");}
void MorphoRecording::accept(const std::deque<Row>& pending){
    if(replay || !checkpoint)return;
    if(restoring){
        require(sizes_.front()==0,"Повтор пропустил запросы подтверждённого события");sizes_.pop_front();restoring=!sizes_.empty();return;
    }
    Row queue;for(const auto& row:pending)queue.push_back(array(row,true));
    sql(db_,"BEGIN IMMEDIATE");
    try{
        sql(db_,"INSERT INTO batches(frames) VALUES (?)",{array(staged_,false)});
        sql(db_,"INSERT OR REPLACE INTO meta VALUES('pending_v2',?)",{array(queue,false)});
        sql(db_,"COMMIT");
    }catch(...){sql(db_,"ROLLBACK");throw;}
    accepted_=true;open_output();
    if(output_fd_>=0)for(const auto& line:staged_)append(line+"\n");
    staged_.clear();
}
void MorphoRecording::finish(){
    if(output_fd_>=0){
        auto hash=digest_->finish();digest_.reset();
        append("{\"sha256\":"+json_string(hash)+"}\n");
        require(fsync(output_fd_)==0,"Не удалось завершить запись доставки");
        auto fd=output_fd_;output_fd_=-1;require(close(fd)==0,"Не удалось закрыть запись доставки");
    }
}
}
