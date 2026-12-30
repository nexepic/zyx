/**
 * @file test_ExperimentalCompactJoin.cpp
 * @brief Isolated opt-in bounded non-equality Join/Filter regression.
 * @copyright Copyright (c) 2026 Nexepic
 * @license Apache-2.0
 */
#include <gtest/gtest.h>
#include <boost/uuid/uuid_generators.hpp>
#include <boost/uuid/uuid_io.hpp>
#if defined(ZYX_ENABLE_STORAGE_TEST_HOOKS)
#include <bit>
#include <cstdlib>
#include <filesystem>
#include <limits>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <vector>
#include "zyx/zyx.hpp"
#include "graph/debug/PerfTrace.hpp"
#include <chrono>
#include <thread>
#include <memory>
#include "graph/core/Database.hpp"
#include "graph/query/api/QueryEngine.hpp"
#include "graph/query/QueryContext.hpp"
#include "graph/query/QueryGuard.hpp"
#include "graph/query/execution/ResourceCoordinator.hpp"
#include "graph/storage/LogicalGraphRead.hpp"
namespace {
void compactRequire(bool x,const std::string&m){if(!x)throw std::runtime_error(m);}
class CompactFlag {
    const bool present=std::getenv("ZYX_A976_JOIN")!=nullptr;
    const std::string previous=present?std::getenv("ZYX_A976_JOIN"):"";
public:
    void set(const char *v){
#ifdef _WIN32
        if(_putenv_s("ZYX_A976_JOIN",v?v:"")!=0)throw std::runtime_error("environment");
#else
        if((v?setenv("ZYX_A976_JOIN",v,1):unsetenv("ZYX_A976_JOIN"))!=0)throw std::runtime_error("environment");
#endif
    }
    ~CompactFlag() noexcept{try{set(present?previous.c_str():nullptr);}catch(...){}}
};
struct CompactObservation {
    int64_t route=0,pairs=0,groups=0,skip=0;
    static void receive(void *p,std::string_view k,int64_t v,bool duration) noexcept {
        if(duration)return;auto &s=*static_cast<CompactObservation*>(p);
        if(k=="a975.route")s.route+=v;else if(k=="a975.pairs")s.pairs+=v;else if(k=="a975.groups")s.groups+=v;else if(k=="a976.skip_unused_cache_windows")s.skip+=v;
    }
};
using Rows=std::vector<std::vector<zyx::Value>>;
struct CompactPublicResult{Rows rows;CompactObservation trace;};
CompactPublicResult compactQuery(zyx::Database &db,const std::string &q,size_t width,const char *flag){
    CompactFlag scoped;scoped.set(flag);CompactPublicResult out;
    graph::debug::PerfTrace::ScopedObserver observer(&out.trace,CompactObservation::receive);
    auto r=db.execute(q);compactRequire(r.isSuccess(),r.getError());
    while(r.hasNext()){r.next();std::vector<zyx::Value> row;for(size_t i=0;i<width;++i)row.push_back(r.get(i));out.rows.push_back(std::move(row));}
    return out;
}
bool compactSame(const zyx::Value&a,const zyx::Value&b){
    if(auto p=std::get_if<double>(&a)){auto q=std::get_if<double>(&b);return q&&std::bit_cast<uint64_t>(*p)==std::bit_cast<uint64_t>(*q);}
    return a==b;
}
void compactVerify(const Rows&a,const Rows&b){
    compactRequire(a.size()==b.size(),"row count");
    for(size_t i=0;i<a.size();++i){compactRequire(a[i].size()==b[i].size(),"row width");for(size_t j=0;j<a[i].size();++j)compactRequire(compactSame(a[i][j],b[i][j]),"typed identity/order");}
}
void compactFill(zyx::Database &db,const std::string &label,const std::vector<zyx::Value>&values){
    auto tx=db.beginTransaction();std::vector<std::unordered_map<std::string,zyx::Value>> v;
    for(size_t i=0;i<values.size();++i){std::unordered_map<std::string,zyx::Value> row{{"id",int64_t(i)}};if(!std::holds_alternative<std::monostate>(values[i]))row.emplace("k",values[i]);v.push_back(std::move(row));}
    compactRequire(tx.createNodes(label,v).size()==v.size(),"seed");tx.commit();
}
void compactMixedCase(const std::filesystem::path &path){
    compactRequire(!std::filesystem::exists(path),"fresh");zyx::Database db(path.string());db.open();
    std::vector<zyx::Value> keys{std::monostate{},int64_t{0},0.0,-0.0,int64_t{1},int64_t{1},1.0,true,false,std::string("1"),std::string(""),int64_t{9007199254740992LL},int64_t{9007199254740993LL},9007199254740992.0,std::string(5300,'x'),std::string(5300,'y'),int64_t{-1},-1.0,std::numeric_limits<double>::quiet_NaN(),std::numeric_limits<double>::infinity(),-std::numeric_limits<double>::infinity(),std::numeric_limits<double>::infinity()};
    const auto original=keys;keys.insert(keys.end(),original.begin(),original.end());
    compactFill(db,"A",keys);compactFill(db,"B",keys);db.save();db.close();db.open();
    for(const std::string p:{"a.k<b.k","b.k>a.k"}){
        const std::string prefix="MATCH (a:A) MATCH (b:B) WHERE "+p;
        auto c=compactQuery(db,prefix+" RETURN COUNT(*) AS c",1,"1");
        compactRequire(c.trace.route==1&&c.trace.pairs==1936&&c.trace.groups==8&&c.trace.skip==4,"active count path");
        compactVerify(c.rows,{{int64_t{796}}});
        auto control=compactQuery(db,prefix+" RETURN COUNT(*) AS c",1,"0");compactVerify(c.rows,control.rows);compactRequire(control.trace.route==0,"flag zero");
        for(const std::string order:{""," ORDER BY x,y"}){
            const std::string q=prefix+" RETURN a.id AS x,b.id AS y,a.k AS ak,b.k AS bk"+order;
            auto normal=compactQuery(db,q,4,nullptr),actual=compactQuery(db,q,4,"1");
            compactRequire(actual.trace.route==1&&actual.trace.pairs==1936&&actual.trace.skip==0&&actual.rows.size()==796,"active demanded keys");
            compactVerify(normal.rows,actual.rows);
        }
    }
    auto excluded=compactQuery(db,"MATCH (a:A) MATCH (b:B) WHERE a.k<b.k AND a.id>=0 RETURN COUNT(*) AS c",1,"1");
    compactRequire(excluded.trace.route==0,"negative predicate");compactVerify(excluded.rows,{{int64_t{796}}});
    db.close();
}
void compactEmptyCase(const std::filesystem::path &path){
    compactRequire(!std::filesystem::exists(path),"fresh");zyx::Database db(path.string());db.open();
    std::vector<zyx::Value> keys;for(int64_t i=0;i<64;++i)keys.emplace_back(i);
    compactFill(db,"A",keys);compactFill(db,"B",keys);
    for(const std::string label:{"A","B"}){
        auto r=db.execute("MATCH (n:"+label+") DELETE n");compactRequire(r.isSuccess(),r.getError());
        auto c=compactQuery(db,"MATCH (a:A) MATCH (b:B) WHERE a.k<b.k RETURN COUNT(*) AS c",1,"1");
        compactVerify(c.rows,{{int64_t{0}}});compactRequire(!c.trace.route&&!c.trace.groups&&!c.trace.pairs,"empty read");
        if(label=="A")compactFill(db,"A",keys);
    }
    db.close();
}
void compactWideCase(const std::filesystem::path &path){
    compactRequire(!std::filesystem::exists(path),"fresh");
    {zyx::Database seed(path.string());seed.open();std::vector<zyx::Value>a,b;for(size_t i=0;i<64;++i){a.emplace_back(std::string(5300,'a')+std::to_string(i));b.emplace_back(std::string(5300,'b')+std::to_string(i));}compactFill(seed,"A",a);compactFill(seed,"B",b);seed.save();seed.close();}
    CompactFlag flag;flag.set("1");graph::Database db(path.string());db.open();
    auto read=std::dynamic_pointer_cast<graph::storage::LogicalGraphReadBackend>(db.getStorageBackend());compactRequire(bool(read),"native");
    using namespace graph::query;using namespace graph::query::execution::detail;
    auto domain=read->queryResourceDomain();compactRequire(bool(domain),"domain");
    LogicalReadExecutionOptions options;options.bounds.maximum_materialized_bytes=64U*1024U*1024U;
    QueryEngine engine(read,db.getLogicalGraphWriteBackend(),options);
    auto account=std::make_shared<ResourceAccount>(domain,ResourceClass::RCK_QUERY,4U*1024U*1024U);
    QueryContext ctx;ctx.resource_account=account;CompactObservation t;
    {graph::debug::PerfTrace::ScopedObserver observe(&t,CompactObservation::receive);
     auto result=engine.execute("MATCH (a:A) MATCH (b:B) WHERE a.k>b.k RETURN COUNT(*) AS c",ctx);
     const auto &rows=result.getRows();compactRequire(rows.size()==1&&std::get<int64_t>(rows[0].at("c").asPrimitive().getVariant())==0,"wide count");}
    compactRequire(t.route==1&&t.pairs==4096&&t.groups==16&&account->used()==0,"wide grouped/account");
    db.close();
}
void compactBoundsCase(const std::filesystem::path &path){
    compactRequire(!std::filesystem::exists(path),"fresh");
    {zyx::Database seed(path.string());seed.open();std::vector<zyx::Value>a,b;for(int64_t i=0;i<128;++i){a.emplace_back(i);b.emplace_back(i+128);}compactFill(seed,"A",a);compactFill(seed,"B",b);seed.save();seed.close();}
    CompactFlag flag;flag.set("1");graph::Database db(path.string());db.open();
    auto read=std::dynamic_pointer_cast<graph::storage::LogicalGraphReadBackend>(db.getStorageBackend());compactRequire(bool(read),"native");
    using namespace graph::query;using namespace graph::query::execution::detail;
    auto domain=read->queryResourceDomain();LogicalReadExecutionOptions options;options.bounds.maximum_materialized_bytes=64U*1024U*1024U;
    const std::string q="MATCH (a:A) MATCH (b:B) WHERE a.k>b.k RETURN COUNT(*) AS c";
    QueryEngine engine(read,db.getLogicalGraphWriteBackend(),options);
    auto verify=[&](QueryResult result,int64_t expected){const auto &rows=result.getRows();compactRequire(rows.size()==1&&std::get<int64_t>(rows[0].at("c").asPrimitive().getVariant())==expected,"count");};
    auto acct=std::make_shared<ResourceAccount>(domain,ResourceClass::RCK_QUERY,4U*1024U*1024U);QueryContext ctx;ctx.resource_account=acct;
    for(size_t cap:{127U,128U}){auto opts=options;opts.bounds.maximum_rows=cap;QueryEngine limited(read,db.getLogicalGraphWriteBackend(),opts);CompactObservation t;
        graph::debug::PerfTrace::ScopedObserver observe(&t,CompactObservation::receive);
        if(cap==127){bool refused=false;try{auto result=limited.execute(q,ctx);(void)result;}catch(const std::exception &){refused=true;}compactRequire(refused&&!t.route&&!t.groups,"right bound");}
        else{verify(limited.execute(q,ctx),0);compactRequire(t.route==1&&t.pairs==16384,"exact row bound route");}
        compactRequire(acct->used()==0,"bound refund");
    }
    QueryGuard guard(1,0);std::this_thread::sleep_for(std::chrono::milliseconds(4));QueryContext expired;expired.guard=&guard;expired.resource_account=acct;
    bool timed=false;try{auto result=engine.execute(q,expired);(void)result;}catch(const QueryTimeoutException&){timed=true;}
    compactRequire(timed&&acct->used()==0,"timeout/refund");verify(engine.execute(q,ctx),0);
    auto old=db.beginReadOnlyTransaction();verify(old.execute(engine,q),0);
    static_cast<void>(engine.execute("MATCH (b:B) WHERE b.id=0 SET b.k=-123"));
    verify(old.execute(engine,q),0);old.commit();verify(engine.execute(q,ctx),128);
    auto fresh=db.beginReadOnlyTransaction();verify(fresh.execute(engine,q),128);fresh.commit();compactRequire(acct->used()==0,"refund");db.close();
}
} // namespace
namespace {
class CompactTemporaryDatabase {
public:
    const std::filesystem::path path =
        std::filesystem::temp_directory_path() /
        ("zyx_compact_join_" + boost::uuids::to_string(boost::uuids::random_generator()()) + ".zyx");
    ~CompactTemporaryDatabase(){
        std::error_code ec;std::filesystem::remove(path,ec);
    }
};
}
TEST(ExperimentalCompactJoinTest, PreservesMixedKeysNaturalOrderAndExactResidual) {
    CompactTemporaryDatabase db;
    EXPECT_NO_THROW(compactMixedCase(db.path));
}
TEST(ExperimentalCompactJoinTest, EmptyInputsDoNotAuthenticateKeys) {
    CompactTemporaryDatabase db;
    EXPECT_NO_THROW(compactEmptyCase(db.path));
}
TEST(ExperimentalCompactJoinTest, WideKeysUseActualBoundedDualGroupSupply) {
    CompactTemporaryDatabase db;
    EXPECT_NO_THROW(compactWideCase(db.path));
}
TEST(ExperimentalCompactJoinTest, PreservesHardRowBoundRefundDeadlineAndSnapshot) {
    CompactTemporaryDatabase db;
    EXPECT_NO_THROW(compactBoundsCase(db.path));
}
#endif
