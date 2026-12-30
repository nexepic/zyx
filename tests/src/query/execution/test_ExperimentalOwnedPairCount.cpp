/**
 * @file test_ExperimentalOwnedPairCount.cpp
 * @brief Opt-in original-order owning two-property COUNT verification.
 * @copyright Copyright (c) 2026 Nexepic
 * @license Apache-2.0
 */
#include <gtest/gtest.h>
#include <boost/uuid/uuid_generators.hpp>
#include <boost/uuid/uuid_io.hpp>
#if defined(ZYX_ENABLE_STORAGE_TEST_HOOKS)
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <limits>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <thread>
#include <unordered_map>
#include <vector>
#include "zyx/zyx.hpp"
#include "graph/core/Database.hpp"
#include "graph/debug/PerfTrace.hpp"
#include "graph/query/api/QueryEngine.hpp"
#include "graph/query/QueryContext.hpp"
#include "graph/query/QueryGuard.hpp"
#include "graph/query/execution/ResourceCoordinator.hpp"
#include "graph/storage/LogicalGraphRead.hpp"

namespace {
constexpr const char *PAIR_FLAG="ZYX_EXPERIMENTAL_OWNED_PAIR_COUNT_ENABLED";
void pairRequire(bool condition,const std::string &message) {
    if(!condition)throw std::runtime_error(message);
}
class PairFlag final {
    const bool present=std::getenv(PAIR_FLAG)!=nullptr;
    const std::string previous=present?std::getenv(PAIR_FLAG):"";
public:
    explicit PairFlag(const char *value){set(value);}
    void set(const char *value){
#ifdef _WIN32
        if(_putenv_s(PAIR_FLAG,value?value:"")!=0)throw std::runtime_error("pair flag");
#else
        if((value?setenv(PAIR_FLAG,value,1):unsetenv(PAIR_FLAG))!=0)throw std::runtime_error("pair flag");
#endif
    }
    ~PairFlag() noexcept{try{set(present?previous.c_str():nullptr);}catch(...){}}
};
class PairTempDb final {
public:
    const std::filesystem::path path=std::filesystem::temp_directory_path()/
        ("zyx_owned_pair_"+boost::uuids::to_string(boost::uuids::random_generator()())+".zyx");
    ~PairTempDb(){std::error_code ec;std::filesystem::remove(path,ec);}
};
struct PairObservation {
    int64_t route=0,batches=0,cells=0;
    static void receive(void *ptr,std::string_view key,int64_t value,bool duration) noexcept {
        if(duration)return;
        auto &o=*static_cast<PairObservation*>(ptr);
        if(key=="logical_plan.aggregate.owned_pair.route")o.route+=value;
        else if(key=="logical_plan.aggregate.owned_pair.batches")o.batches+=value;
        else if(key=="logical_plan.aggregate.owned_pair.cells")o.cells+=value;
    }
};
using Row=std::unordered_map<std::string,zyx::Value>;
void pairSeed(const std::filesystem::path &path,const std::vector<Row> &rows){
    pairRequire(!std::filesystem::exists(path),"fresh database required");
    zyx::Database db(path.string());db.open();db.setThreadPoolSize(1);
    auto tx=db.beginTransaction();
    pairRequire(tx.createNodes("Pair",rows).size()==rows.size(),"seed rows");
    tx.commit();db.save();db.close();
}
int64_t pairCount(zyx::Database &db,const std::string &query){
    auto r=db.execute(query);pairRequire(r.isSuccess(),r.getError());pairRequire(r.hasNext(),"missing row");r.next();
    const auto count=std::get<int64_t>(r.get(0));pairRequire(!r.hasNext(),"extra result");return count;
}
using namespace graph::query;
using namespace graph::query::execution::detail;
int64_t pairNativeCount(QueryResult result){
    const auto &rows=result.getRows();
    pairRequire(rows.size()==1,"count row");
    return std::get<int64_t>(rows[0].at("c").asPrimitive().getVariant());
}
std::shared_ptr<graph::storage::LogicalGraphReadBackend> pairRead(graph::Database &db){
    auto read=std::dynamic_pointer_cast<graph::storage::LogicalGraphReadBackend>(db.getStorageBackend());
    pairRequire(bool(read)&&bool(read->queryResourceDomain()),"native resource domain");
    return read;
}
const std::string HALF="MATCH (n:Pair) WHERE n.a<n.b RETURN COUNT(*) AS c";
const std::string ALL="MATCH (n:Pair) WHERE n.a<n.c RETURN COUNT(*) AS c";
std::vector<Row> pairIntRows(int64_t n){
    std::vector<Row> rows;
    for(int64_t i=0;i<n;++i)rows.push_back({{"id",i},{"a",i},{"b",n-i},{"c",n+i}});
    return rows;
}
}
TEST(ExperimentalOwnedPairCountTest, MixedKeysMatchSixComparisonsAndActivate) {
    PairTempDb temp; const std::vector<zyx::Value> keys{
        std::monostate{},int64_t{0},0.0,-0.0,int64_t{1},int64_t{1},1.0,true,false,
        std::string("1"),std::string(""),int64_t{9007199254740992LL},int64_t{9007199254740993LL},
        9007199254740992.0,std::string(5300,'x'),std::string(5300,'y'),int64_t{-1},-1.0,
        std::numeric_limits<double>::quiet_NaN(),std::numeric_limits<double>::infinity(),
        -std::numeric_limits<double>::infinity(),std::numeric_limits<double>::infinity()};
    std::vector<Row> rows;
    for(const auto &a:keys)for(const auto &b:keys){
        Row row{{"id",int64_t(rows.size())}};
        if(!std::holds_alternative<std::monostate>(a))row.emplace("a",a);
        if(!std::holds_alternative<std::monostate>(b))row.emplace("b",b);
        rows.push_back(std::move(row));
    }
    pairSeed(temp.path,rows);zyx::Database db(temp.path.string());db.open();db.setThreadPoolSize(1);
    PairFlag flag("0");
    for(const std::string op:{"=","<>","<","<=",">",">="}){
        SCOPED_TRACE(op);
        const std::string query="MATCH (n:Pair) WHERE n.a"+op+"n.b RETURN COUNT(*) AS c";
        PairObservation off,on;int64_t expected;
        flag.set("0");{graph::debug::PerfTrace::ScopedObserver ob(&off,PairObservation::receive);expected=pairCount(db,query);}
        EXPECT_EQ(off.route,0);
        flag.set("1");{graph::debug::PerfTrace::ScopedObserver ob(&on,PairObservation::receive);EXPECT_EQ(pairCount(db,query),expected);}
        EXPECT_EQ(on.route,1);EXPECT_EQ(on.batches,1);EXPECT_EQ(on.cells,968);
    }
    db.close();
}
TEST(ExperimentalOwnedPairCountTest, LongTextRetainsOriginalSuccessfulResourceCaps) {
    PairTempDb temp;std::vector<Row> rows;
    for(int64_t i=0;i<512;++i){
        const auto id=std::to_string(i);
        rows.push_back({{"id",i},{"a",std::string(12288-id.size(),'a')+id},
                                 {"b",std::string(12288-id.size(),'b')+id}});
    }
    pairSeed(temp.path,rows);graph::Database db(temp.path.string());db.open();db.setThreadPoolSize(1);
    auto read=pairRead(db);auto domain=read->queryResourceDomain();
    LogicalReadExecutionOptions options;options.bounds.maximum_materialized_bytes=64U*1024U*1024U;
    QueryEngine engine(read,db.getLogicalGraphWriteBackend(),options);
    PairFlag flag("0");
    for(size_t cap:{16U*1024U*1024U,24U*1024U*1024U,32U*1024U*1024U}){
        for(const char *f:{"0","1"}){
            SCOPED_TRACE(cap);
            SCOPED_TRACE(f);
            flag.set(f);
            auto account=std::make_shared<ResourceAccount>(domain,ResourceClass::RCK_QUERY,cap);
            QueryContext ctx;ctx.resource_account=account;PairObservation trace;
            {graph::debug::PerfTrace::ScopedObserver ob(&trace,PairObservation::receive);
             EXPECT_EQ(pairNativeCount(engine.execute(HALF,ctx)),512);}
            EXPECT_EQ(account->used(),0U);EXPECT_EQ(trace.route,*f=='1'?1:0);
            if(*f=='1'){EXPECT_EQ(trace.batches,1);EXPECT_EQ(trace.cells,1024);}
        }
    }
    db.close();
}
TEST(ExperimentalOwnedPairCountTest, ExactRowBoundDeadlineAndSnapshotRemain) {
    PairTempDb temp;pairSeed(temp.path,pairIntRows(1024));graph::Database db(temp.path.string());db.open();db.setThreadPoolSize(1);
    auto read=pairRead(db);auto domain=read->queryResourceDomain();
    LogicalReadExecutionOptions options;options.bounds.maximum_materialized_bytes=64U*1024U*1024U;
    QueryEngine engine(read,db.getLogicalGraphWriteBackend(),options);
    auto acct=std::make_shared<ResourceAccount>(domain,ResourceClass::RCK_QUERY,16U*1024U*1024U);
    QueryContext ctx;ctx.resource_account=acct;PairFlag flag("0");
    for(const char *f:{"0","1"}){
        flag.set(f);SCOPED_TRACE(f);
        for(size_t cap:{1023U,1024U,1025U}){
            auto limited=options;limited.bounds.maximum_rows=cap;
            QueryEngine q(read,db.getLogicalGraphWriteBackend(),limited);PairObservation trace;
            {graph::debug::PerfTrace::ScopedObserver ob(&trace,PairObservation::receive);
             if(cap==1023U) {
                 try{static_cast<void>(q.execute(ALL,ctx));FAIL()<<"row bound accepted";}
                 catch(const std::runtime_error &e){EXPECT_EQ(std::string(e.what()),"logical-plan Aggregate exceeded its input row bound");}
             }else EXPECT_EQ(pairNativeCount(q.execute(ALL,ctx)),1024);}
            EXPECT_EQ(acct->used(),0U);EXPECT_EQ(trace.route,*f=='1'?1:0);
        }
        QueryGuard guard(1,0);std::this_thread::sleep_for(std::chrono::milliseconds(4));
        QueryContext expired;expired.guard=&guard;expired.resource_account=acct;
        EXPECT_THROW(static_cast<void>(engine.execute(HALF,expired)),QueryTimeoutException);
        EXPECT_EQ(acct->used(),0U);EXPECT_EQ(pairNativeCount(engine.execute(HALF,ctx)),512);
        EXPECT_EQ(acct->used(),0U);
    }
    flag.set("1");
    auto old=db.beginReadOnlyTransaction();EXPECT_EQ(pairNativeCount(old.execute(engine,HALF)),512);
    static_cast<void>(engine.execute("MATCH (n:Pair) WHERE n.id=0 SET n.b=-1"));
    EXPECT_EQ(pairNativeCount(old.execute(engine,HALF)),512);old.commit();
    EXPECT_EQ(pairNativeCount(engine.execute(HALF,ctx)),511);
    auto fresh=db.beginReadOnlyTransaction();EXPECT_EQ(pairNativeCount(fresh.execute(engine,HALF)),511);fresh.commit();
    EXPECT_EQ(acct->used(),0U);db.close();
}
TEST(ExperimentalOwnedPairCountTest, IneligibleShapesKeepOriginalRoute) {
    PairTempDb temp;pairSeed(temp.path,pairIntRows(1024));zyx::Database db(temp.path.string());db.open();db.setThreadPoolSize(1);
    PairFlag flag("1");
    for(const auto &[query,expected]:std::vector<std::pair<std::string,int64_t>>{
        {"MATCH (n:Pair) WHERE n.a<n.b RETURN COUNT(n.a) AS c",512},
        {"MATCH (n:Pair) WHERE n.a<n.b AND n.id>=0 RETURN COUNT(*) AS c",512},
        {"MATCH (n:Pair) WHERE n.a<n.a RETURN COUNT(*) AS c",0},
        {"MATCH (n:Pair) WHERE n.a<100 RETURN COUNT(*) AS c",100},
        {"MATCH (n:Pair) RETURN COUNT(*) AS c",1024}}){
        SCOPED_TRACE(query);PairObservation trace;
        {graph::debug::PerfTrace::ScopedObserver ob(&trace,PairObservation::receive);EXPECT_EQ(pairCount(db,query),expected);}
        EXPECT_EQ(trace.route,0);
    }
    db.close();
}
#endif
