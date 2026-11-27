// P37 retained-reference research only. No file, SQL error text, row key or body is logged.
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <zlib.h>
#include "space_native_probe.h"
#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <variant>
#include <vector>
#include <optional>

namespace {
static_assert(sizeof(wchar_t) == 2, "Windows native UTF-16 required");
enum Error { argument=1, location=2, engine=3, database=4, codec=5, mismatch=6, selection=7, presentation=8, unexpected=9 };
void need(bool yes, Error error) { if (!yes) throw error; }
using Clock = std::chrono::steady_clock;
using Path = std::filesystem::path;
using Byte = unsigned char;
using Blob = std::vector<Byte>;
using Text = std::wstring;
using Body = std::shared_ptr<const Text>;
using Key = long long;
using Cell = std::variant<std::monostate, Key, double, Text, Blob>;
using Rows = std::vector<std::vector<Cell>>;
struct Db; struct Stmt; struct Ctx; struct Val;
using Destroy = void (*)(void*);
using Scalar = void (*)(Ctx*, int, Val**);
constexpr int row=100, done=101, integer=1, real=2, text=3, blob=4, null=5;
Destroy transient() { return reinterpret_cast<Destroy>(-1); }

// Exact subset of the SQLite C ABI used here. No import library or search-path fallback.
#define SQLITE_API(X) \
 X(int, open_v2, (const char*, Db**, int, const char*)) \
 X(int, close, (Db*)) \
 X(int, db_readonly, (Db*, const char*)) \
 X(int, prepare_v2, (Db*, const char*, int, Stmt**, const char**)) \
 X(int, stmt_readonly, (Stmt*)) \
 X(int, finalize, (Stmt*)) \
 X(int, step, (Stmt*)) \
 X(int, bind_parameter_count, (Stmt*)) \
 X(int, bind_text16, (Stmt*, int, const void*, int, Destroy)) \
 X(int, bind_int64, (Stmt*, int, Key)) \
 X(int, column_count, (Stmt*)) \
 X(int, column_type, (Stmt*, int)) \
 X(Key, column_int64, (Stmt*, int)) \
 X(double, column_double, (Stmt*, int)) \
 X(const void*, column_text16, (Stmt*, int)) \
 X(int, column_bytes16, (Stmt*, int)) \
 X(const void*, column_blob, (Stmt*, int)) \
 X(int, column_bytes, (Stmt*, int)) \
 X(int, create_function_v2, (Db*, const char*, int, int, void*, Scalar, Scalar, void (*)(Ctx*), Destroy)) \
 X(int, value_type, (Val*)) \
 X(const void*, value_blob, (Val*)) \
 X(int, value_bytes, (Val*)) \
 X(void, result_text16, (Ctx*, const void*, int, Destroy)) \
 X(void, result_error, (Ctx*, const char*, int)) \
 X(void, result_int, (Ctx*, int))
struct Api {
    HMODULE module{};
#define MEMBER(ret, name, sig) ret (*name) sig {};
    SQLITE_API(MEMBER)
#undef MEMBER
    void load() {
        wchar_t dir[MAX_PATH]; auto n = GetSystemDirectoryW(dir, MAX_PATH);
        need(n && n < MAX_PATH, engine);
        module = LoadLibraryExW((Text(dir,n) + L"\\winsqlite3.dll").c_str(), nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        need(module != nullptr, engine);
#define LOAD(ret, name, sig) name = reinterpret_cast<decltype(name)>(GetProcAddress(module, "sqlite3_" #name)); need(name != nullptr, engine);
        SQLITE_API(LOAD)
#undef LOAD
    }
};
#undef SQLITE_API
Api api;
struct Finalize { void operator()(Stmt* s) const { api.finalize(s); } };
using Statement = std::unique_ptr<Stmt, Finalize>;
void ok(int rc) { need(rc == 0, database); }
Statement prepare(Db* db, const std::string& sql, bool ro = true) {
    Stmt* raw{}; const char* tail{};
    int rc = api.prepare_v2(db, sql.c_str(), static_cast<int>(sql.size()), &raw, &tail);
    Statement s(raw); ok(rc);
    need(raw && tail == sql.data()+sql.size() && (!ro || api.stmt_readonly(raw)), database);
    return s;
}
void finish(Stmt* s) { need(api.step(s) == done, database); }
void one(Stmt* s) { need(api.step(s) == row, database); }
Text bounded(const wchar_t* p, size_t max) {
    need(p != nullptr, argument); size_t n=0;
    while (n <= max && p[n]) ++n;
    need(n <= max, argument); return Text(p,n);
}
std::string utf8(const Text& s) {
    if (s.empty()) return {};
    const int len = static_cast<int>(s.size());
    int n = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, s.data(), len, nullptr, 0, nullptr, nullptr);
    need(n>0, argument); std::string out(n,'\0');
    need(WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, s.data(), len, out.data(), n, nullptr, nullptr)==n, argument);
    return out;
}
Path env(const wchar_t* key) {
    DWORD n = GetEnvironmentVariableW(key,nullptr,0); need(n>1 && n<=32768, location);
    Text buf(n,L'\0'); need(GetEnvironmentVariableW(key, buf.data(),n)==n-1,location);
    buf.pop_back(); return Path(buf);
}
bool same(const Path& a, const Path& b) {
    return CompareStringOrdinal(a.c_str(),-1,b.c_str(),-1,TRUE)==CSTR_EQUAL;
}
void check_directory(Path p) {
    const auto root=p.root_path(); const Text drive=p.root_name().native();
    need(p.is_absolute() && drive.size()==2 && drive[1]==L':' &&
         ((drive[0]>=L'A' && drive[0]<=L'Z') || (drive[0]>=L'a' && drive[0]<=L'z')),location);
    const auto kind=GetDriveTypeW(root.c_str()); need(kind==DRIVE_FIXED || kind==DRIVE_RAMDISK,location);
    while (true) {
        auto attr=GetFileAttributesW(p.c_str());
        need(attr!=INVALID_FILE_ATTRIBUTES && (attr&FILE_ATTRIBUTE_DIRECTORY) && !(attr&FILE_ATTRIBUTE_REPARSE_POINT),location);
        if (p==root) break;
        auto name=p.filename().native();
        need(!name.empty() && name.back()!=L'.' && name.back()!=L' ' && name.find(L':')==Text::npos,location);
        p=p.parent_path();
    }
}
Path session_path(const wchar_t* input) {
    Path work(bounded(input,32767)); work.make_preferred(); check_directory(work);
    auto root=env(L"PI_SCRATCH_DIR"); root.make_preferred();
    need(same(work.parent_path(),root),location);
    for (auto key:{L"TMP",L"TEMP",L"SQLITE_TMPDIR"}) {
        auto temp=env(key); temp.make_preferred(); need(same(work,temp),location);
    }
    const Text prefix=L"reference-measure-", name=work.filename().native();
    need(name.size()==prefix.size()+36 && name.compare(0,prefix.size(),prefix)==0,location);
    for (size_t i=0;i<36;++i) {
        wchar_t c=name[prefix.size()+i];
        need((i==8||i==13||i==18||i==23) ? c==L'-' : ((c>=L'0'&&c<=L'9')||(c>=L'a'&&c<=L'f')),location);
    }
    return work;
}
std::string uri(const Path& p) {
    const char hex[]="0123456789ABCDEF"; std::string out="file:///";
    for (unsigned char c: utf8(p.generic_wstring())) {
        if ((c>='a'&&c<='z')||(c>='A'&&c<='Z')||(c>='0'&&c<='9')||std::strchr("/-:_.~",c)) out+=char(c);
        else { out+='%'; out+=hex[c>>4]; out+=hex[c&15]; }
    }
    return out+"?mode=ro&immutable=1";
}
struct File {
    Db* db{}; HANDLE lock=INVALID_HANDLE_VALUE;
    ~File() { if (db) api.close(db); if(lock!=INVALID_HANDLE_VALUE) CloseHandle(lock); }
    void open(const Path& path) {
        // Hold a read-only, non-delete-sharing handle for the lifetime of the immutable connection.
        lock=CreateFileW(path.c_str(),GENERIC_READ,FILE_SHARE_READ,nullptr,OPEN_EXISTING,FILE_FLAG_OPEN_REPARSE_POINT,nullptr);
        BY_HANDLE_FILE_INFORMATION info{};
        need(lock!=INVALID_HANDLE_VALUE && GetFileType(lock)==FILE_TYPE_DISK && GetFileInformationByHandle(lock,&info)
             && info.nNumberOfLinks==1 && !(info.dwFileAttributes&(FILE_ATTRIBUTE_DIRECTORY|FILE_ATTRIBUTE_REPARSE_POINT)),location);
        ok(api.open_v2(uri(path).c_str(),&db,0x00000001|0x00000040,nullptr)); // READONLY | URI
        need(api.db_readonly(db,"main")==1,database);
        for(auto pragma:{"PRAGMA temp_store=MEMORY","PRAGMA query_only=ON"}) finish(prepare(db,pragma,false).get());
        for(auto check:{std::pair{"PRAGMA query_only",1},std::pair{"PRAGMA temp_store",2}}) {
            auto s=prepare(db,check.first); one(s.get()); need(api.column_int64(s.get(),0)==check.second,database); finish(s.get());
        }
    }
};

struct Input { const Byte* p; int n; };
constexpr size_t max_bytes=1'000'000'000; // SQLite's normal maximum value length; fail, never truncate.
using Time = Clock::time_point;
double ms(Time start,Time end) { return std::chrono::duration<double,std::milli>(end-start).count(); }
// Compile two kernels: no inner clock reads (or capacity bookkeeping) in the clean kernel.
template<bool profile> struct Phases {
    double* m;
    template<class F> void run(int index,F f) const {
        if constexpr(profile) { auto t=Clock::now(); f(); m[index]+=ms(t,Clock::now()); }
        else f();
    }
    template<class F> void output(Text& out,F f) const {
        if constexpr(profile) { auto cap=out.capacity(); run(2,f); m[5]+=out.capacity()>cap; }
        else f();
    }
};
size_t raw_size(unsigned long long n) { need(n<=max_bytes && !(n%2),codec); return static_cast<size_t>(n); }

// Stable public libzstd C ABI only; opaque contexts never cross the exported probe ABI.
struct DCtx; struct CCtx;
struct ZIn { const void* src; size_t size,pos; };
struct ZOut { void* dst; size_t size,pos; };
#define ZSTD_API(X) \
 X(unsigned long long,getFrameContentSize,(const void*,size_t)) \
 X(size_t,findFrameCompressedSize,(const void*,size_t)) \
 X(unsigned,isError,(size_t)) \
 X(size_t,decompress,(void*,size_t,const void*,size_t)) \
 X(DCtx*,createDStream,()) X(size_t,freeDStream,(DCtx*)) X(size_t,initDStream,(DCtx*)) \
 X(size_t,decompressStream,(DCtx*,ZOut*,ZIn*)) \
 X(CCtx*,createCCtx,()) X(size_t,freeCCtx,(CCtx*)) X(size_t,CCtx_setParameter,(CCtx*,int,int)) \
 X(size_t,compressBound,(size_t)) X(size_t,compress2,(CCtx*,void*,size_t,const void*,size_t))
struct Zstd {
    HMODULE module{};
#define ZMEM(ret,name,sig) ret (__cdecl *name) sig {};
    ZSTD_API(ZMEM)
#undef ZMEM
    ~Zstd() { if(module) FreeLibrary(module); }
    void load() {
        HMODULE probe{}; need(GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS|GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
            reinterpret_cast<LPCWSTR>(&api),&probe)!=0,engine);
        Text buf(32768,L'\0'); auto n=GetModuleFileNameW(probe,buf.data(),static_cast<DWORD>(buf.size()));
        need(n && n<buf.size(),engine); buf.resize(n);
        Path dll=Path(buf).parent_path()/L"libzstd.dll"; need(dll.is_absolute(),engine);
        module=LoadLibraryExW(dll.c_str(),nullptr,LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR|LOAD_LIBRARY_SEARCH_SYSTEM32);
        need(module!=nullptr,engine);
#define ZLOAD(ret,name,sig) name=reinterpret_cast<decltype(name)>(GetProcAddress(module,"ZSTD_" #name)); need(name!=nullptr,engine);
        ZSTD_API(ZLOAD)
#undef ZLOAD
    }
    size_t checked(size_t rc) const { need(!isError(rc),codec); return rc; }
    size_t frame(Input in) const {
        // Require standard (non-skippable) magic and content-checksum flag. Ban extra frames/trailers.
        need(in.n>=5 && in.p && !std::memcmp(in.p,"\x28\xb5\x2f\xfd",4) && (in.p[4]&4),codec);
        auto n=raw_size(getFrameContentSize(in.p,in.n)); // rejects unknown/error sentinels before allocation
        need(checked(findFrameCompressedSize(in.p,in.n))==static_cast<size_t>(in.n),codec); return n;
    }
};
#undef ZSTD_API
struct Inflater {
    z_stream z{};
    explicit Inflater(Input in) {
        need(in.n>0 && in.p,codec); need(inflateInit(&z)==Z_OK,codec);
        z.next_in=const_cast<Byte*>(in.p); z.avail_in=static_cast<uInt>(in.n);
    }
    ~Inflater() { inflateEnd(&z); }
    bool read(void* out, uInt cap, size_t& produced) {
        z.next_out=static_cast<Byte*>(out); z.avail_out=cap;
        int rc=inflate(&z,Z_NO_FLUSH); produced=cap-z.avail_out;
        need(rc==Z_STREAM_END || (rc==Z_OK && produced==cap),codec);
        if (rc==Z_STREAM_END) need(z.avail_in==0,codec); // Reject concatenated streams / trailing bytes.
        return rc==Z_STREAM_END;
    }
};
Text cut_prefix(const wchar_t* units,size_t n,bool eof) {
        need(!(n%2),codec); size_t len=n/2, chars=0, cut=0;
        for (size_t i=0;i<len;) {
            auto c=units[i++];
            if (c>=0xd800 && c<=0xdbff) {
                if (i==len && !eof) break; // A high surrogate can straddle the 2048-byte boundary.
                need(i<len && units[i]>=0xdc00 && units[i]<=0xdfff,codec); ++i;
            } else need(!(c>=0xdc00 && c<=0xdfff),codec);
            if (++chars<=512) cut=i;
        }
        need(chars>=512 || eof,codec); return Text(units,cut);
}
template<bool profile> Text chunks(Inflater& stream,Phases<profile> phases) {
    // P37 full output: 32 KiB scratch, append only bytes actually produced. No size oracle.
    std::array<wchar_t,16384> units; Text out;
    for (;;) {
        bool eof; size_t n; phases.run(3,[&]{eof=stream.read(units.data(),sizeof units,n);});
        need(!(n%2) && out.size()*2+n<=max_bytes,codec);
        phases.output(out,[&]{out.append(units.data(),n/2);}); if(eof) return out;
    }
}
Text decode(Input in, bool prefix) {
    Inflater stream(in);
    if(!prefix) return chunks(stream,Phases<false>{});
    std::array<wchar_t,1024> units; size_t n; bool eof=stream.read(units.data(),sizeof units,n);
    return cut_prefix(units.data(),n,eof);
}
template<bool profile> Text zfull(const Zstd& z,Input in,Phases<profile> phases) {
    size_t n; phases.run(3,[&]{n=z.frame(in);});
    Text out; phases.output(out,[&]{out.resize(n/2);});
    phases.run(3,[&]{need(z.checked(z.decompress(out.data(),n,in.p,in.n))==n,codec);});
    return out;
}
Text zprefix(const Zstd& z,Input in) {
    size_t size=z.frame(in); std::array<wchar_t,1024> units;
    std::unique_ptr<DCtx,decltype(z.freeDStream)> stream(z.createDStream(),z.freeDStream);
    need(bool(stream),codec); z.checked(z.initDStream(stream.get()));
    ZIn src{in.p,static_cast<size_t>(in.n),0}; ZOut dst{units.data(),std::min(size,sizeof units),0};
    for (;;) {
        auto last=src.pos, prev=dst.pos; size_t left=z.checked(z.decompressStream(stream.get(),&dst,&src));
        if(!left) { need(src.pos==src.size && dst.pos==size,codec); return cut_prefix(units.data(),dst.pos,true); }
        // Large previews stop here. They validate the frame envelope, NOT the unchecked suffix's checksum.
        if(size>sizeof units && dst.pos==dst.size) return cut_prefix(units.data(),dst.pos,false);
        need(src.pos>last || dst.pos>prev,codec);
    }
}
template<bool profile> Text zlib_body(Input in,int arm,Key declared,Phases<profile> phases) {
    std::optional<Inflater> stream; phases.run(3,[&]{stream.emplace(in);});
    if(arm==1) return chunks(*stream,phases);
    Text out; size_t pos=0, target=arm==2?raw_size(declared):32768;
    for (;;) {
        phases.output(out,[&]{out.resize(target/2);});
        bool eof; size_t n; Byte spill{}; // at the size limit, allow a trailer, never another output byte
        const bool atLimit=pos==target;
        phases.run(3,[&]{eof=stream->read(atLimit?static_cast<void*>(&spill):static_cast<void*>(out.data()+pos/2),
            atLimit?1:static_cast<uInt>(target-pos),n);});
        need(!(n%2) && (!atLimit || !n),codec); pos+=n;
        if(eof) { need(arm!=2 || pos==target,codec); if(pos!=target) phases.output(out,[&]{out.resize(pos/2);}); return out; }
        need(!atLimit && pos==target,codec);
        if(arm==4) target=std::min(max_bytes,2*target);
    }
}
using Slots = std::vector<int>;
using Mask = std::vector<std::pair<int,int>>;
Slots parse_slots(const Text& csv) {
    Slots slots; size_t i=0;
    while(i<csv.size()) {
        size_t start=i; int v=0;
        while(i<csv.size() && csv[i]>=L'0' && csv[i]<=L'9') {
            v=v*10+(csv[i++]-L'0'); need(i-start<=3 && v<512,argument);
        }
        need(i>start && slots.size()<512,argument); slots.push_back(v);
        if(i==csv.size()) break;
        need(csv[i++]==L',' && i<csv.size(),argument);
    }
    return slots;
}
Mask make_mask(const Slots& slots) {
    std::array<int,64> bits{}; Mask m;
    for(int s:slots) bits[s/8]|=1<<(s%8);
    for(int i=0;i<64;++i) if(bits[i]) m.emplace_back(i,bits[i]);
    return m;
}
bool possible(Input in,bool missing,const Mask& m) {
    if(missing) return true;
    need(in.n>=0 && in.n%64==0 && (in.p || !in.n),codec);
    if(m.empty()) return true;
    for(int off=0;off<in.n;off+=64) {
        if(std::all_of(m.begin(),m.end(),[&](auto bit){return (in.p[off+bit.first]&bit.second)==bit.second;})) return true;
    }
    return false;
}
struct Session { File a,i,c,m,z,s,e; Zstd zstd; Mask active; std::array<Key,3> keys{}; std::array<Key,3> sizes{}; std::array<bool,3> ids_checked{}; };
// Only used by the count-only, fixed ASCII literal experiment (never wildcard patterns).
struct Literal {
    Text word; std::array<size_t,128> shift{};
    void set(const Text& w) {
        need(!w.empty() && w.size()<=64,argument); word=w; shift.fill(w.size());
        for(size_t i=0;i<w.size();++i) {
            need(w[i]>=L'a' && w[i]<=L'z',argument);
            if(i+1<w.size()) shift[w[i]]=w.size()-1-i;
        }
    }
    static wchar_t fold(wchar_t c) { return c>=L'A' && c<=L'Z' ? c+32 : c; }
    bool contains(const Text& t) const {
        const size_t n=std::min(t.size(),t.find(wchar_t(0))), m=word.size();
        for(size_t end=m;end<=n;) {
            size_t k=m; while(k && fold(t[end-m+k-1])==word[k-1]) --k;
            if(!k) return true;
            const auto c=fold(t[end-1]); end+=c<128?shift[c]:m;
        }
        return false;
    }
};
Literal active_literal;
std::unique_ptr<Session> session;
Input blob_value(Val* v) {
    need(api.value_type(v)==blob,codec); auto p=static_cast<const Byte*>(api.value_blob(v));
    return {p,api.value_bytes(v)};
}
template<bool prefix,bool use_zstd=false> void decode_udf(Ctx* ctx,int argc,Val** argv) noexcept {
    try {
        need(argc==1,codec); auto in=blob_value(argv[0]); Text out;
        if constexpr(use_zstd) {
            need(session && session->zstd.module,codec);
            if constexpr(prefix) out=zprefix(session->zstd,in); else out=zfull(session->zstd,in,Phases<false>{});
        } else out=decode(in,prefix);
        // result_text16 consumes a leading BOM; preserve a literal initial FEFF/FFFE as data.
        if(!out.empty() && (out.front()==0xfeff || out.front()==0xfffe)) out.insert(out.begin(),wchar_t(0xfeff));
        api.result_text16(ctx,out.c_str(),static_cast<int>(out.size()*2),transient());
    } catch(...) { api.result_error(ctx,"P37 codec",-1); }
}
void mask_udf(Ctx* ctx,int argc,Val** argv) noexcept {
    try {
        need(argc==1 && session,codec); bool missing=api.value_type(argv[0])==null;
        Input in=missing?Input{}:blob_value(argv[0]); api.result_int(ctx,possible(in,missing,session->active));
    } catch(...) { api.result_error(ctx,"P37 mask",-1); }
}
void contains_udf(Ctx* ctx,int argc,Val** argv) noexcept {
    try {
        need(argc==1 && session && !active_literal.word.empty(),codec);
        auto body=zfull(session->zstd,blob_value(argv[0]),Phases<false>{});
        api.result_int(ctx,active_literal.contains(body));
    } catch(...) { api.result_error(ctx,"P41 predicate",-1); }
}
void register_functions(Db* db,bool z=false) {
    const std::pair<const char*,Scalar> functions[]={{"long_possible",mask_udf},
        {"inflate_text",z?decode_udf<false,true>:decode_udf<false>},{"prefix_text",z?decode_udf<true,true>:decode_udf<true>}};
    for(auto f:functions)
        ok(api.create_function_v2(db,f.first,1,1|0x800,nullptr,f.second,nullptr,nullptr,nullptr)); // UTF8 | DETERMINISTIC
}
Text column_text(Stmt* s,int col) {
    const void* p=api.column_text16(s,col); int bytes=api.column_bytes16(s,col);
    need(p && bytes>=0 && !(bytes%2),database);
    Text out(static_cast<size_t>(bytes)/2,L'\0'); if(bytes) std::memcpy(out.data(),p,bytes); return out;
}
Input column_blob(Stmt* s,int col) {
    auto p=static_cast<const Byte*>(api.column_blob(s,col)); int n=api.column_bytes(s,col);
    need(n>=0 && (p || n==0),database); return {p,n};
}
Cell cell(Stmt* s,int col) {
    switch(api.column_type(s,col)) {
        case null: return std::monostate{};
        case integer: return api.column_int64(s,col);
        case real: return api.column_double(s,col);
        case text: return column_text(s,col);
        case blob: { auto in=column_blob(s,col); return in.n ? Blob(in.p,in.p+in.n) : Blob{}; }
        default: throw database;
    }
}
void select_bodies(Session& state) {
    // The P32 format stores CAST(text_content AS BLOB) in its original UTF-16LE encoding.
    // Do not order by length(text_content): SQLite stops counting there at the first embedded NUL.
    for(auto db:{state.a.db,state.i.db,state.c.db,state.m.db,state.z.db,state.s.db,state.e.db}) {
        if(!db) continue;
        auto s=prepare(db,"PRAGMA encoding"); one(s.get()); need(column_text(s.get(),0)==L"UTF-16le",selection); finish(s.get());
    }
    auto sizes=prepare(state.a.db,"SELECT id,length(CAST(text_content AS BLOB)) AS n FROM history_items "
        "WHERE item_kind='text' AND typeof(text_content)='text' AND length(CAST(text_content AS BLOB))>262144 ORDER BY n,id");
    std::vector<std::pair<Key,Key>> eligible;
    int rc; while((rc=api.step(sizes.get()))==row) {
        auto key=api.column_int64(sizes.get(),0), n=api.column_int64(sizes.get(),1);
        auto compressed=prepare(state.c.db,"SELECT typeof(text_z)='blob' AND text_content IS NULL FROM history_items WHERE id=?");
        ok(api.bind_int64(compressed.get(),1,key)); one(compressed.get());
        if(api.column_int64(compressed.get(),0)) eligible.emplace_back(key,n);
        finish(compressed.get());
    }
    need(rc==done,database); need(eligible.size()>=3,selection);
    size_t j=0; for(size_t k:{size_t(0),eligible.size()/2,eligible.size()-1}) {
        state.keys[j]=eligible[k].first; state.sizes[j++]=eligible[k].second;
    }
}

// Admit only the exact P32 SQL shape from space_index_disk_trial.sql/args. SELECT/readonly
// alone would also admit calls to arbitrary scalar functions and table-valued PRAGMAs.
std::string bitmap_test(const Slots& slots) {
    std::vector<std::pair<int,int>> nibbles;
    for(int s:slots) {
        int nib=s/4;
        auto it=std::find_if(nibbles.begin(),nibbles.end(),[&](auto p){return p.first==nib;});
        if(it==nibbles.end()) nibbles.emplace_back(nib,1<<(s%4)); else it->second|=1<<(s%4);
    }
    std::string t;
    for(auto [n,m]:nibbles) {
        if(!t.empty()) t+=" AND ";
        t+="((instr('0123456789ABCDEF',substr(hex(substr(bits,"+std::to_string(n/2+1)+",1)),"+
            std::to_string(n%2?1:2)+",1))-1)&"+std::to_string(m)+")="+std::to_string(m);
    }
    return t;
}
std::string expected_sql(int arm,int op,const Text& word,const Slots& slots) {
    bool oracle=arm==-1, packed=arm>0;
    const std::string frame=(arm==2 || arm==4)?"CASE WHEN length(text_z)=0 THEN (SELECT frame FROM p40_bodies WHERE doc=history_items.id) ELSE text_z END":
        arm==3?"CASE WHEN typeof(text_z)='integer' THEN text_content ELSE text_z END":"text_z";
    const std::string unpack="CASE WHEN text_z IS NULL THEN text_content ELSE ";
    std::string body=packed?unpack+"inflate_text("+frame+") END":"text_content";
    std::string literal="COALESCE("+body+",'') LIKE ?";
    if(arm==4) literal="CASE WHEN text_z IS NULL THEN COALESCE(text_content,'') LIKE ? ELSE z_contains("+frame+") END";
    if(!oracle && !slots.empty()) {
        if(word.size()>3) literal="CASE WHEN long_possible((SELECT masks FROM trial_long_blocks WHERE doc=history_items.id)) THEN "+literal+" ELSE 0 END";
        std::string pos="id IN (SELECT doc FROM trial_bitmap WHERE "+bitmap_test(slots)+")", neg="id NOT IN (SELECT doc FROM trial_bitmap)";
        literal=word.size()==3 ? "("+pos+" OR ("+neg+" AND "+literal+"))" : "(("+pos+" OR "+neg+") AND "+literal+")";
    }
    std::string projection="SELECT count(*)";
    if(op==1) {
        if(packed) body=unpack+"prefix_text("+frame+") END";
        projection="SELECT id,item_kind,image_rel_path,thumb_rel_path,source_app,dedup_key,search_terms,"
            "is_pinned,paste_count,order_rank,created_at,updated_at,imported_legacy_id,imported_legacy_uuid,substr(COALESCE("+body+",''),1,512)";
    }
    return projection+" FROM history_items WHERE (item_kind='text' AND (id IN "
        "(SELECT rowid FROM history_fts WHERE history_fts MATCH ?) OR "+literal+")) OR image_rel_path LIKE ? OR thumb_rel_path LIKE ?"+
        (op==1?" ORDER BY is_pinned DESC,order_rank DESC,updated_at DESC,id DESC LIMIT 50":"");
}
Rows query(Db* db,const std::string& sql,const std::array<Text,2>& args,int op,Time& end) {
    auto s=prepare(db,sql); auto st=s.get(); need(api.bind_parameter_count(st)==4,database);
    for(int k=1;k<=4;++k) {
        const auto& arg=args[k==1?0:1]; ok(api.bind_text16(st,k,arg.data(),static_cast<int>(arg.size()*2),nullptr));
    }
    int cols=api.column_count(st); need(cols==(op==0?1:15),database);
    Rows rows; int rc;
    while((rc=api.step(st))==row) {
        need(rows.size()<(op==0?1u:50u),database);
        auto& r=rows.emplace_back(); r.reserve(cols); for(int k=0;k<cols;++k) r.push_back(cell(st,k));
    }
    end=Clock::now(); need(rc==done,database); return rows;
}
void verify_literal_ids(Db* db,const std::string& stmt,const std::string& oracle,const std::array<Text,2>& args) {
    auto ids=[&](Db* conn,const std::string& count) {
        const std::string prefix="SELECT count(*)";
        need(count.compare(0,prefix.size(),prefix)==0,argument);
        auto s=prepare(conn,"SELECT id"+count.substr(prefix.size())+" ORDER BY id");
        for(int k=1;k<=4;++k) {const auto& arg=args[k==1?0:1];ok(api.bind_text16(s.get(),k,arg.data(),static_cast<int>(2*arg.size()),nullptr));}
        return s;
    };
    auto actual=ids(db,stmt), expected=ids(session->a.db,oracle);
    for(;;){auto a=api.step(actual.get()),b=api.step(expected.get());need(a==b,mismatch);
        if(a==done) break;
        need(a==row && api.column_int64(actual.get(),0)==api.column_int64(expected.get(),0),mismatch);
    }
}
void checked_query(Db* db,int layout,int op,const wchar_t* sql,const wchar_t* oracle_sql,
        const wchar_t* word,const wchar_t* required_slots,Time& start,Time& end,Key& count) {
    auto w=bounded(word,64); need(w==L"connect" || w==L"function" || w==L"return",argument);
    auto slots=parse_slots(bounded(required_slots,2048)); session->active=make_mask(slots);
    auto stmt=utf8(bounded(sql,32768)), oracle=utf8(bounded(oracle_sql,32768));
    need(stmt==expected_sql(layout,op,w,slots) && oracle==expected_sql(-1,op,w,{}),argument);
    if(layout==4) active_literal.set(w);
    std::array<Text,2> args={w+L"*",L"%"+w+L"%"}; Time ignored;
    if(layout==4) {
        const int index=w==L"connect"?0:w==L"function"?1:2;
        if(!session->ids_checked[index]) { verify_literal_ids(db,stmt,oracle,args); session->ids_checked[index]=true; }
    }
    start=Clock::now(); auto result=query(db,stmt,args,op,end);
    auto expected=query(session->a.db,oracle,args,op,ignored); need(result==expected,mismatch);
    if(op==0) { need(result.size()==1 && std::holds_alternative<Key>(result[0][0]),mismatch); count=std::get<Key>(result[0][0]); }
    else count=static_cast<Key>(result.size());
}
Body get_body(Db* db,bool packed,Key key,Time& end) {
    auto s=prepare(db,packed ? "SELECT text_z FROM history_items WHERE id=? AND text_content IS NULL" :
                               "SELECT text_content FROM history_items WHERE id=?");
    auto st=s.get(); ok(api.bind_int64(st,1,key)); one(st);
    need(api.column_type(st,0)==(packed?blob:text),selection);
    auto result=std::make_shared<const Text>(packed?decode(column_blob(st,0),false):column_text(st,0));
    finish(st); end=Clock::now(); return result;
}
template<bool profile> Key measure_body(Db* db,const char* sql,int arm,int ordinal,double* m) {
    const Key key=session->keys[ordinal]; Phases<profile> phases{m}; Statement s; Input in{}; Key declared=0;
    auto start=Clock::now();
    phases.run(1,[&]{
        s=prepare(db,sql); ok(api.bind_int64(s.get(),1,key)); one(s.get());
        need(api.column_type(s.get(),0)==(arm==0?text:blob),selection);
        if(arm==0) {
            auto p=static_cast<const Byte*>(api.column_text16(s.get(),0)); int n=api.column_bytes16(s.get(),0);
            need(p && n>=0,database); raw_size(n); in={p,n};
        } else in=column_blob(s.get(),0);
        if(arm==2) { need(api.column_type(s.get(),1)==integer,codec); declared=api.column_int64(s.get(),1); }
    });
    Text out;
    if(arm==0) phases.output(out,[&]{out.resize(in.n/2); if(in.n) std::memcpy(out.data(),in.p,in.n);});
    else if(arm==3) out=zfull(session->zstd,in,phases);
    else out=zlib_body(in,arm,declared,phases);
    // Same ownership and timing endpoints as P37, including stepping to DONE (not finalization).
    auto body=std::make_shared<const Text>(std::move(out)); finish(s.get());
    m[0]=ms(start,Clock::now());
    if constexpr(profile) m[4]=m[0]-m[1]-m[2]-m[3];
    s.reset(); Time ignored; Key n=static_cast<Key>(body->size())*2;
    need(n==session->sizes[ordinal] && *body==*get_body(session->a.db,false,key,ignored),mismatch);
    return n;
}
void body_sample(Db* db,const char* sql,int codec_arm,int ordinal,int profile,double* metrics,Key* units) {
    need(metrics && units && ordinal>=0 && ordinal<3 && (profile==0 || profile==1),argument);
    std::array<double,6> data{}; *units=0; std::fill_n(metrics,6,0.0);
    *units=profile?measure_body<true>(db,sql,codec_arm,ordinal,data.data()):
                   measure_body<false>(db,sql,codec_arm,ordinal,data.data());
    std::copy(data.begin(),data.end(),metrics);
}
constexpr auto original_body_sql="SELECT text_content FROM history_items WHERE id=?";
constexpr auto inline_body_sql="SELECT text_z FROM history_items WHERE id=? AND text_content IS NULL";
void close_all() {
    session.reset(); if(api.module) FreeLibrary(api.module); api={};
}
template<class F> int guarded(F fn) noexcept {
    try { fn(); return 0; } catch(Error e) { return static_cast<int>(e); } catch(...) { return unexpected; }
}
enum class Files { p37, p38, p40 };
int open_session(const wchar_t* work,Files files) {
    if(session) return argument;
    int rc=guarded([&]{
        auto dir=session_path(work); api.load(); auto next=std::make_unique<Session>();
        next->a.open(dir/L"A.db"); next->i.open(dir/L"I.db"); next->c.open(dir/L"C.db");
        if(files==Files::p38) next->m.open(dir/L"M.db");
        if(files!=Files::p37) {
            next->z.open(dir/L"Z.db"); next->zstd.load(); register_functions(next->z.db,true);
        }
        if(files==Files::p40) {
            next->s.open(dir/L"S.db"); next->e.open(dir/L"E.db");
            register_functions(next->s.db,true); register_functions(next->e.db,true);
            ok(api.create_function_v2(next->s.db,"z_contains",1,1,nullptr,contains_udf,nullptr,nullptr,nullptr));
        }
        register_functions(next->i.db); register_functions(next->c.db); select_bodies(*next);
        session=std::move(next);
    });
    if(rc) close_all();
    return rc;
}
} // namespace

extern "C" int __cdecl p37_open(const wchar_t* work) { return open_session(work,Files::p37); }
extern "C" int __cdecl p38_open(const wchar_t* work) { return open_session(work,Files::p38); }
extern "C" int __cdecl p40_open(const wchar_t* work) { return open_session(work,Files::p40); }
extern "C" void __cdecl p37_close() { close_all(); }
extern "C" int __cdecl p37_sample(int arm,int op,const wchar_t* sql,const wchar_t* oracle_sql,
    const wchar_t* word,const wchar_t* required_slots,int ordinal,double* read_ms,double* present_ms,long long* units) {
    return guarded([&]{
        need(session && read_ms && present_ms && units && (arm==0 || arm==1) && op>=0 && op<=3,argument);
        *read_ms=*present_ms=0; *units=0; Db* db=arm?session->c.db:session->i.db;
        Time start,end,ignored; double ui=0; Key count;
        if(op<2) {
            need(ordinal==0,argument); checked_query(db,arm!=0,op,sql,oracle_sql,word,required_slots,start,end,count);
        } else {
            need(sql && !*sql && oracle_sql && !*oracle_sql && word && !*word && required_slots && !*required_slots,argument);
            need(ordinal>=0 && ordinal<3,argument); Key key=session->keys[ordinal];
            start=Clock::now(); auto body=get_body(db,arm==1,key,end);
            count=static_cast<Key>(body->size())*2; need(count==session->sizes[ordinal],mismatch);
            if(op==3) {
                try { ui=p37_present(body); } catch(...) { throw presentation; }
                need(std::isfinite(ui) && ui>=0,presentation);
            }
            need(*body==*get_body(session->a.db,false,key,ignored),mismatch);
        }
        *read_ms=std::chrono::duration<double,std::milli>(end-start).count(); *present_ms=ui; *units=count;
    });
}

extern "C" int __cdecl p38_body(int arm,int ordinal,int profile,double* metrics,Key* units) {
    return guarded([&]{
        need(session && session->m.db && arm>=0 && arm<=4,argument);
        Db* db=arm==0?session->i.db:arm==2?session->m.db:arm==3?session->z.db:session->c.db;
        const char* sql=arm==0?original_body_sql:arm==2?
            "SELECT text_z,text_raw_bytes FROM history_items WHERE id=? AND text_content IS NULL":inline_body_sql;
        body_sample(db,sql,arm,ordinal,profile,metrics,units);
    });
}
extern "C" int __cdecl p39_query(int arm,int op,const wchar_t* sql,const wchar_t* oracle,const wchar_t* word,
        const wchar_t* slots,double* elapsed,Key* units) {
    return guarded([&]{
        need(session && session->m.db && elapsed && units && (arm==0 || arm==1 || arm==3) && (op==0 || op==1),argument);
        *elapsed=0; *units=0; Time start,end;
        checked_query(arm==3?session->z.db:arm==1?session->c.db:session->i.db,arm!=0,op,sql,oracle,word,slots,start,end,*units);
        *elapsed=ms(start,end);
    });
}

extern "C" int __cdecl p40_body(int arm,int ordinal,int profile,double* metrics,Key* units) {
    return guarded([&]{
        need(session && session->e.db && arm>=0 && arm<4,argument);
        Db* db[]={session->i.db,session->z.db,session->s.db,session->e.db};
        const char* sql[]={original_body_sql,inline_body_sql,"SELECT frame FROM p40_bodies WHERE doc=?",
            "SELECT text_content FROM history_items WHERE id=? AND typeof(text_z)='integer'"};
        body_sample(db[arm],sql[arm],arm==0?0:3,ordinal,profile,metrics,units);
    });
}
extern "C" int __cdecl p40_query(int arm,int op,const wchar_t* sql,const wchar_t* oracle,const wchar_t* word,
        const wchar_t* slots,double* elapsed,Key* units) {
    return guarded([&]{
        need(session && session->e.db && elapsed && units && arm>=0 && arm<=4 && (op==0 || (op==1 && arm!=4)),argument);
        Db* db[]={session->i.db,session->z.db,session->s.db,session->e.db,session->s.db};
        *elapsed=0; *units=0; Time start,end;
        checked_query(db[arm],arm,op,sql,oracle,word,slots,start,end,*units);
        *elapsed=ms(start,end);
    });
}

extern "C" int __cdecl p37_selftest() {
    return guarded([]{
        Literal term;term.set(L"connect");
        need(term.contains(L"xxCoNnEcT") && !term.contains(Text(L"xx\0connect",10)) && !term.contains(L"con-nect"),codec);
        term.set(L"kind");need(!term.contains(L"\u212aIND") && term.contains(L"KIND"),codec);
        auto packed=[](const Text& t) {
            uLong n=compressBound(static_cast<uLong>(2*t.size())); Blob out(n);
            need(compress2(out.data(),&n,reinterpret_cast<const Byte*>(t.data()),static_cast<uLong>(2*t.size()),6)==Z_OK,codec);
            out.resize(n); return out;
        };
        auto input=[](const Blob& b){return Input{b.data(),static_cast<int>(b.size())};};
        auto rejects=[&](const Blob& b,bool prefix){try {decode(input(b),prefix);} catch(Error e) {return e==codec;} return false;};
        Text shortText(L"x\0\U0001f680z",5); auto b=packed(shortText);
        need(decode(input(b),false)==shortText && decode(input(b),true)==shortText,codec);
        auto extra=b; extra.insert(extra.end(),b.begin(),b.end());
        need(rejects(extra,false) && rejects(extra,true),codec);
        b.pop_back(); need(rejects(b,false) && rejects(b,true),codec);
        Text longText; for(int i=0;i<511;++i) longText+=L"\U0001f680";
        longText+=L"x"; auto first=longText; longText+=L"\U0001f680"; longText.append(40000,L'y'); b=packed(longText);
        need(decode(input(b),true)==first && decode(input(b),false)==longText,codec);
        b=packed(Text(1,wchar_t(0xd800))); need(rejects(b,true),codec);
        Mask m=make_mask(parse_slots(L"0,2,511")); std::array<Byte,128> masks{};
        masks[0]=5; masks[127]=128; Input data{masks.data(),128};
        need(possible({},true,m) && !possible({},false,m) && possible({},false,{}) && !possible(data,false,m),codec);
        masks[64]=5; need(possible(data,false,m),codec);
        need(guarded([&]{possible({masks.data(),127},false,m);})==codec && guarded([]{parse_slots(L"512");})==argument,codec);
    });
}

extern "C" int __cdecl p38_selftest() {
    return guarded([]{
        need(p37_selftest()==0,codec); Zstd z; z.load();
        std::unique_ptr<CCtx,decltype(z.freeCCtx)> ctx(z.createCCtx(),z.freeCCtx); need(bool(ctx),codec);
        auto frame=[&](const void* p,size_t n,bool checksum=true,bool sized=true){
            z.checked(z.CCtx_setParameter(ctx.get(),201,checksum)); // ZSTD_c_checksumFlag
            z.checked(z.CCtx_setParameter(ctx.get(),200,sized)); // ZSTD_c_contentSizeFlag
            Blob b(z.compressBound(n)); b.resize(z.checked(z.compress2(ctx.get(),b.data(),b.size(),p,n))); return b;
        };
        auto input=[](const Blob& b){return Input{b.data(),static_cast<int>(b.size())};};
        auto clean=Phases<false>{};
        auto full=[&](const Blob& b){return zfull(z,input(b),clean);};
        auto prefix=[&](const Blob& b){return zprefix(z,input(b));};
        auto rejects=[](auto f){need(guarded(f)==codec,codec);};
        Text s(L"x\0\U0001f680z",5), first;
        for(int i=0;i<511;++i) first+=L"\U0001f680";
        first+=L"x"; Text large=first+L"\U0001f680"+Text(150000,L'y');
        for(const Text* t:std::array<const Text*,3>{&s,&first,&large}) {
            size_t n=t->size()*2; auto b=frame(t->data(),n);
            need(full(b)==*t && prefix(b)==(t==&large?first:*t),codec);
            uLong len=compressBound(static_cast<uLong>(n)); Blob p(len);
            need(compress2(p.data(),&len,reinterpret_cast<const Byte*>(t->data()),static_cast<uLong>(n),6)==Z_OK,codec); p.resize(len);
            auto unpack=[&](int arm,Key declared){return zlib_body(input(p),arm,declared,clean);};
            for(int arm:{1,2,4}) need(unpack(arm,n)==*t,codec);
            for(Key wrong:{Key(n-2),Key(n+2),Key(n+1),Key(-2),Key(max_bytes+2)}) rejects([&]{unpack(2,wrong);});
            p.back()^=1; for(int arm:{1,2,4}) rejects([&]{unpack(arm,n);});
            p.pop_back(); for(int arm:{1,2,4}) rejects([&]{unpack(arm,n);});
        }
        auto reject_frame=[&](const Blob& b){rejects([&]{full(b);}); rejects([&]{prefix(b);});};
        auto n=s.size()*2; auto b=frame(s.data(),n);
        auto extra=b; extra.insert(extra.end(),b.begin(),b.end()); reject_frame(extra);
        auto wrong=b; need(wrong.size()>6 && (wrong[4]&0xe3)==0x20,codec); // short single-segment frame, one-byte FCS
        wrong[5]+=2; reject_frame(wrong);
        wrong=b; wrong.back()^=1; reject_frame(wrong);
        b.pop_back(); reject_frame(b); reject_frame(Blob{0x28,0xb5});
        reject_frame(frame(s.data(),n,false)); reject_frame(frame(s.data(),n,true,false)); reject_frame(frame(s.data(),n-1));
        auto empty=frame(s.data(),0); need(full(empty).empty() && prefix(empty).empty(),codec);
        rejects([]{raw_size(0xffffffffffffffffULL);}); rejects([]{raw_size(max_bytes+2);});
    });
}
