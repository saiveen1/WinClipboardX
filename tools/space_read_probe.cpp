// Real corpus, read-only input. No body, row ID or compressed block is serialized.
#include "app/AppPaths.h"
#include "app/DataRootLocator.h"
#include "storage/HistoryRepository.h"
#include "space_read_candidate.h"
#include "space_read_parallel.h"
#include "space_read_trigrams.h"
#include <nlohmann/json.hpp>
#include <chrono>
#include <iostream>
#include <unordered_map>

namespace {
using namespace winclipboardx;
using namespace space_read;
using Json = nlohmann::json;
using Clock = std::chrono::steady_clock;
using V = std::wstring_view;
void check(bool x) { if (!x) throw std::runtime_error("probe invariant"); }
struct Row { std::wstring text; Packed packed; };
struct Query { const char* label; const wchar_t* text; std::vector<size_t> hits; };
volatile size_t consumed = 0;
size_t witness(const std::wstring& s) { return s.size() + (s.empty() ? 0 : s[s.size()/2]); }
double cpuMs() {
    FILETIME start,end,kernel,user;check(GetProcessTimes(GetCurrentProcess(),&start,&end,&kernel,&user)!=0);
    auto ticks=[](FILETIME t){return (uint64_t(t.dwHighDateTime)<<32)|t.dwLowDateTime;};
    return double(ticks(kernel)+ticks(user))/10000.;
}

template<class F> void compare(const char* name, F&& work) {
    // Per round emit only elapsed time. Checks and tracing are outside the timed loop.
    for (int pair=0; pair<4; ++pair) {
        Json row{{"op",name},{"pair",pair+1}};
        for (int side=0; side<2; ++side) {
            const bool compressed = (pair%2) != side;
            const double cpuStart=cpuMs();
            for (int repeat=0; repeat<3; ++repeat) {
                const auto start=Clock::now(); consumed=work(compressed);
                const double ms=std::chrono::duration<double,std::milli>(Clock::now()-start).count();
                row[compressed?"B":"A"].push_back(ms);
            }
            row[compressed?"cpuB":"cpuA"]=cpuMs()-cpuStart;
        }
        std::cout << row.dump() << std::endl;
    }
}

#include "space_read_prefix_trial.h"

int run() {
    Codec codec; selfTest(codec); parallelSelfTest(codec);
    std::vector<Row> rows;
    std::vector<Query> qs{{"entry",L"\u5165\u53e3",{}},{"ascii",L"connect",{}},{"prefix",L"con",{}},{"missing",L"qzx7918",{}},{"short",L"\u53e3",{}}};
    std::vector<size_t> page;
    size_t history=0,raw=0,stored=0,filters=0,payload=0,blocks=0,compressedBlocks=0,longest=0;
    {
        auto root=DataRootLocator::ResolveActiveDataDirectory(AppPaths::BootstrapPath(),AppPaths::DefaultDataDirectory());
        check(!root.empty()); auto db=Database::OpenForInspection(AppPaths::DatabasePathForTest(root));
        auto until=Clock::now()+std::chrono::seconds(60);
        db->SetCancellationCheck([&]{return Clock::now()>until;});
        {auto ro=db->Prepare(L"PRAGMA query_only");check(ro.Step()&&ro.ColumnInt(0)==1);}
        auto snapshot=db->Prepare(L"SELECT 1 FROM main.sqlite_master LIMIT 1");check(snapshot.Step());
        {auto enc=db->Prepare(L"PRAGMA main.encoding");check(enc.Step()&&enc.ColumnText(0)==L"UTF-16le");}
        std::unordered_map<long long,size_t> ids;
        for (int group=0;group<2;++group) {
            const std::wstring table=group?L"favorites":L"history_items";
            const auto from=L" FROM "+table+L" WHERE item_kind='text' AND typeof(text_content)='text'";
            auto totals=db->Prepare(L"SELECT count(*),coalesce(sum(length(CAST(text_content AS BLOB))),0)"+from);check(totals.Step());
            const auto bytes=totals.ColumnInt64(1);check(bytes>=0 && bytes+raw<=256ull*1024*1024 && totals.ColumnInt(0)<=100000);
            auto q=db->Prepare(L"SELECT rowid,text_content"+from+L" ORDER BY rowid"); auto old=rows.size(),oldBytes=raw;
            while(q.Step()) { if(!group) ids.emplace(q.ColumnInt64(0),rows.size()); auto text=q.ColumnText(1);raw+=2*text.size();rows.push_back({std::move(text),{}}); }
            check(rows.size()-old==static_cast<size_t>(totals.ColumnInt(0)) && raw-oldBytes==static_cast<size_t>(bytes));
            if(!group) history=rows.size();
        }
        check(history && history==ids.size());
        for(auto& q:qs) {
            auto stmt=db->Prepare(L"SELECT id FROM history_items WHERE item_kind='text' AND typeof(text_content)='text' AND instr(lower(text_content),?1)>0 ORDER BY id");
            stmt.Bind(1,std::wstring(q.text));while(stmt.Step())q.hits.push_back(ids.at(stmt.ColumnInt64(0)));
        }
        auto first=HistoryRepository(*db).ListPage(0,50,qs[0].text,{},512);check(first.size()==50);
        for(const auto& r:first) page.push_back(ids.at(r.id));
        std::cout<<"{\"phase\":\"loaded\"}"<<std::endl;
    for(size_t i=0;i<rows.size();++i) {
        auto& r=rows[i]; r.packed=Packed::make(codec,r.text);check(r.packed.full(codec)==r.text);
        check(r.packed.prefix(codec,512)==r.text.substr(0,512));
        stored+=r.packed.storedBytes(); filters+=r.packed.filterBytes(); payload+=r.packed.payloadBytes();blocks+=r.packed.blocks.size();
        for(auto& b:r.packed.blocks)compressedBlocks+=b.compressed;
        if(i<history && r.text.size()>rows[longest].text.size())longest=i;
    }
        prefixTrial(*db,codec,rows,history,ids);
    }
    std::cout << Json{{"phase","source_closed"},{"history",history},{"favorites",rows.size()-history},{"raw",raw}}.dump() << std::endl;
    std::cout<<Json{{"phase","encoded"},{"stored",stored},{"filters",filters},{"payload",payload},{"blocks",blocks},{"compressed_blocks",compressedBlocks}}.dump()<<std::endl;
    for(auto& q:qs) {
        V needle(q.text);size_t p=0,decoded=0;
        for(size_t i=0;i<history;++i){bool sql=p<q.hits.size()&&q.hits[p]==i;size_t n=0;check(Packed::matches(rows[i].text,needle)==sql && rows[i].packed.contains(codec,needle,n)==sql);decoded+=n;p+=sql;}
        check(p==q.hits.size());std::cout<<Json{{"phase","verified_query"},{"op",q.label},{"hits",p},{"decoded_blocks",decoded}}.dump()<<std::endl;
        compare(q.label,[&](bool b){size_t count=0,n=0;for(size_t i=0;i<history;++i) count+= b?rows[i].packed.contains(codec,needle,n):Packed::matches(rows[i].text,needle);return count;});
    }
    compare("page50",[&](bool b){std::vector<std::wstring> out;out.reserve(page.size());for(auto i:page) out.push_back(b?rows[i].packed.prefix(codec,512):rows[i].text.substr(0,512));size_t n=0;for(auto& s:out)n+=witness(s);return n;});
    compare("long",[&](bool b){auto value=b?rows[longest].packed.full(codec):std::wstring(rows[longest].text);return witness(value);});
    const auto& big=rows[longest];
    constexpr size_t visible=2048;
    check(big.packed.prefix(codec,visible)==big.text.substr(0,visible));
    check(parallelFull(big.packed,4)==big.text);
    std::cout<<Json{{"phase","long_verified"},{"units",big.text.size()},{"blocks",big.packed.blocks.size()},{"lanes",4}}.dump()<<std::endl;
    compare("long_first",[&](bool b){auto value=b?big.packed.prefix(codec,visible):big.text.substr(0,visible);return witness(value);});
    compare("long_parallel4",[&](bool b){auto value=b?parallelFull(big.packed,4):std::wstring(big.text);return witness(value);});
    std::cout<<"space_read_verified=1"<<std::endl;return 0;
}
}
int main() {try{return run();}catch(...){std::cerr<<"space_read_failed=1\n";return 1;}}
