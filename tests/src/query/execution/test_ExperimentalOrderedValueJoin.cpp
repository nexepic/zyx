/**
 * @file test_ExperimentalOrderedValueJoin.cpp
 * @brief Default-off ordered INT64 domain join and original-order COUNT handoff.
 * @copyright Copyright (c) 2026 Nexepic
 * @license Apache-2.0
 */
#include <gtest/gtest.h>
#if defined(ZYX_ENABLE_STORAGE_TEST_HOOKS)
#include <array>
#include <chrono>
#include <thread>
#include <tuple>
#include <optional>
#include <cstdlib>
#include <filesystem>
#include <limits>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>
#include <boost/uuid/uuid_generators.hpp>
#include <boost/uuid/uuid_io.hpp>
#include "zyx/zyx.hpp"
#include "graph/core/Database.hpp"
#include "graph/debug/PerfTrace.hpp"
#include "graph/query/api/QueryEngine.hpp"
#include "graph/query/QueryContext.hpp"
#include "graph/query/QueryGuard.hpp"
#include "graph/query/execution/ResourceCoordinator.hpp"
#include "graph/storage/LogicalGraphRead.hpp"
namespace {
void orderedRequire(bool ok,const std::string &message){if(!ok)throw std::runtime_error(message);}
class OrderedFlags final {
    static constexpr std::array<const char *,8> names{"ZYX_A976_JOIN","ZYX_RECOVERY_LARGE_RIGHT","ZYX_RECOVERY_R1","ZYX_RECOVERY_R2","ZYX_RECOVERY_R2_IDS","ZYX_RECOVERY_T3","ZYX_RECOVERY_D1","ZYX_RECOVERY_ORDERED_RANGE"};
    std::array<std::optional<std::string>,names.size()> previous;
    static void set(const char *name,const char *value){
#ifdef _WIN32
        if(_putenv_s(name,value?value:"")!=0)throw std::runtime_error("ordered flag");
#else
        if((value?setenv(name,value,1):unsetenv(name))!=0)throw std::runtime_error("ordered flag");
#endif
    }
public:
    OrderedFlags(){for(size_t i=0;i<names.size();++i){if(const auto *v=std::getenv(names[i]))previous[i]=v;}}
    void stage(bool on){for(size_t i=0;i+1<names.size();++i)set(names[i],"1");set(names.back(),on?"1":"0");}
    void disabled(){for(const auto *n:names)set(n,"0");}
    ~OrderedFlags() noexcept{for(size_t i=0;i<names.size();++i)try{set(names[i],previous[i]?previous[i]->c_str():nullptr);}catch(...){}}
};
struct OrderedDb {
    const std::filesystem::path path=std::filesystem::temp_directory_path()/("zyx_ordered_join_"+boost::uuids::to_string(boost::uuids::random_generator()())+".zyx");
    ~OrderedDb(){std::error_code ec;std::filesystem::remove(path,ec);}
};
struct OrderedObservation{
    int64_t rows=0,selected=0,skipped=0,restores=0,route=0;
    static void receive(void *p,std::string_view k,int64_t v,bool duration) noexcept{
        if(duration)return;
        auto &s=*static_cast<OrderedObservation*>(p);
        if(k=="a1041.ordered_rows")s.rows+=v;
        else if(k=="a1041.ordered_selected")s.selected+=v;
        else if(k=="a1041.ordered_skipped_pairs")s.skipped+=v;
        else if(k=="a1041.ordered_restores")s.restores+=v;
        else if(k=="a975.route")s.route+=v;
    }
};
void fill(zyx::Database &db,const std::string &label,const std::vector<zyx::Value> &keys){
    auto tx=db.beginTransaction();
    std::vector<std::unordered_map<std::string,zyx::Value>> rows;
    for(size_t i=0;i<keys.size();++i){auto &row=rows.emplace_back();row.emplace("id",int64_t(i));if(!std::holds_alternative<std::monostate>(keys[i]))row.emplace("k",keys[i]);}
    orderedRequire(tx.createNodes(label,rows).size()==keys.size(),"seed rows");
    tx.commit();
}
int64_t publicCount(zyx::Database&db,const std::string&q,OrderedObservation &obs){
    graph::debug::PerfTrace::ScopedObserver observe(&obs,OrderedObservation::receive);
    auto r=db.execute(q);orderedRequire(r.isSuccess(),r.getError());orderedRequire(r.hasNext(),"count missing");r.next();
    auto n=std::get<int64_t>(r.get(0));orderedRequire(!r.hasNext(),"extra row");return n;
}
using namespace graph::query;using namespace graph::query::execution::detail;
int64_t nativeCount(QueryResult r){const auto&rows=r.getRows();orderedRequire(rows.size()==1,"count row");return std::get<int64_t>(rows[0].at("c").asPrimitive().getVariant());}
auto readBackend(graph::Database &db){auto read=std::dynamic_pointer_cast<graph::storage::LogicalGraphReadBackend>(db.getStorageBackend());orderedRequire(bool(read)&&bool(read->queryResourceDomain()),"native domain");return read;}
std::string query(const std::string &a,const std::string &b,const std::string &predicate){return "MATCH (a:"+a+") MATCH (b:"+b+") WHERE "+predicate+" RETURN COUNT(*) AS c";}
}
TEST(ExperimentalOrderedValueJoinTest, FullWidthDuplicateValuesAndOriginalOrder){
    OrderedDb file;OrderedFlags flags;
    zyx::Database db(file.path.string());db.open();db.setThreadPoolSize(1);
    const std::array<int64_t,11> vals{std::numeric_limits<int64_t>::min(),std::numeric_limits<int64_t>::min()+1,-9007199254740993LL,-9007199254740992LL,-1,0,1,9007199254740992LL,9007199254740993LL,std::numeric_limits<int64_t>::max()-1,std::numeric_limits<int64_t>::max()};
    std::vector<zyx::Value> a,b;int64_t lt=0,gt=0;
    for(int i=0;i<1024;++i){a.emplace_back(vals[(i*3)%vals.size()]);b.emplace_back(vals[(i*7+4)%vals.size()]);}
    for(auto &l:a)for(auto &r:b){lt+=std::get<int64_t>(l)<std::get<int64_t>(r);gt+=std::get<int64_t>(l)>std::get<int64_t>(r);}
    ASSERT_EQ(lt,476998);ASSERT_EQ(gt,476253);
    fill(db,"A",a);fill(db,"B",b);db.save();db.close();db.open();db.setThreadPoolSize(1);
    for(const auto &[pred,expected]:std::vector<std::pair<std::string,int64_t>>{{"a.k<b.k",lt},{"b.k<a.k",gt}}){
        SCOPED_TRACE(pred);OrderedObservation original,actual;
        flags.stage(false);ASSERT_EQ(publicCount(db,query("A","B",pred),original),expected);
        flags.stage(true);ASSERT_EQ(publicCount(db,query("A","B",pred),actual),expected);
        EXPECT_EQ(original.rows,0);EXPECT_EQ(actual.rows,1023);EXPECT_EQ(actual.skipped,523776);EXPECT_EQ(actual.restores,0);EXPECT_EQ(actual.route,1);
    }
    db.close();
}
TEST(ExperimentalOrderedValueJoinTest, MixedLeftRestoresAndMixedRightDeclines){
    OrderedDb file;OrderedFlags flags;zyx::Database db(file.path.string());db.open();db.setThreadPoolSize(1);
    std::vector<zyx::Value>a,b;for(int64_t i=0;i<1024;++i){a.emplace_back(i);b.emplace_back(i);}
    auto mixed=a;mixed[700]=double(1.0);mixed[800]=std::monostate{};mixed[900]=std::string("text");
    fill(db,"A",a);fill(db,"B",b);fill(db,"M",mixed);db.save();db.close();db.open();db.setThreadPoolSize(1);
    for(const auto &[left,right,active]:std::vector<std::tuple<std::string,std::string,bool>>{{"M","B",true},{"A","M",false}}){
        SCOPED_TRACE(left);OrderedObservation old,actual;
        flags.stage(false);const auto expected=publicCount(db,query(left,right,"a.k<b.k"),old);
        flags.stage(true);EXPECT_EQ(publicCount(db,query(left,right,"a.k<b.k"),actual),expected);
        EXPECT_EQ(actual.rows,active?1020:0);EXPECT_EQ(actual.restores,active?3:0);
    }db.close();
}
TEST(ExperimentalOrderedValueJoinTest, MillionRowLimitAndSnapshot){
    OrderedDb file;OrderedFlags flags;
    {zyx::Database seed(file.path.string());seed.open();seed.setThreadPoolSize(1);
    for(const auto &[label,split]:std::vector<std::pair<std::string,int>>{{"Aminus",575},{"Aexact",576},{"Aplus",577},{"B",0}}){
        std::vector<zyx::Value> keys;for(int64_t i=0;i<1024;++i)keys.emplace_back(label=="B"?i:(i<split?int64_t(46):int64_t(47)));
        fill(seed,label,keys);
    }seed.save();seed.close();}
    graph::Database db(file.path.string());db.open();db.setThreadPoolSize(1);auto read=readBackend(db);
    LogicalReadExecutionOptions opts;opts.bounds.maximum_materialized_bytes=64U*1024U*1024U;opts.bounds.maximum_rows=1000000;
    QueryEngine engine(read,db.getLogicalGraphWriteBackend(),opts);
    // The million-row correctness test is not a wall-clock performance gate.
    // Keep a finite fixture-local deadline on slower CI runners; the explicit
    // expired 1 ms QueryGuard below independently verifies timeout/refund.
    static_cast<void>(engine.execute("CALL dbms.setConfig('query.timeout_ms', 180000)"));
    auto account=std::make_shared<ResourceAccount>(read->queryResourceDomain(),ResourceClass::RCK_QUERY,64U*1024U*1024U);
    QueryContext ctx;ctx.resource_account=account;
    for(bool flag:{false,true}){
        SCOPED_TRACE(flag);flags.stage(flag);OrderedObservation trace;
        {graph::debug::PerfTrace::ScopedObserver observer(&trace,OrderedObservation::receive);
        EXPECT_EQ(nativeCount(engine.execute(query("Aminus","B","a.k<b.k"),ctx)),999999);}
        EXPECT_EQ(trace.rows,flag?1023:0);EXPECT_EQ(account->used(),0);
        EXPECT_EQ(nativeCount(engine.execute(query("Aexact","B","a.k<b.k"),ctx)),1000000);
        EXPECT_EQ(account->used(),0);
        try{(void)engine.execute(query("Aplus","B","a.k<b.k"),ctx);ADD_FAILURE()<<"excess selected row accepted";}
        catch(const std::exception &e){EXPECT_EQ(std::string(e.what()),"logical-plan Aggregate exceeded its input row bound");}
        EXPECT_EQ(account->used(),0);
    }
    flags.stage(true);
    QueryGuard guard(1,0);std::this_thread::sleep_for(std::chrono::milliseconds(4));QueryContext expired=ctx;expired.guard=&guard;
    EXPECT_THROW((void)engine.execute(query("Aminus","B","a.k<b.k"),expired),QueryTimeoutException);
    EXPECT_EQ(account->used(),0);
    auto old=db.beginReadOnlyTransaction();EXPECT_EQ(nativeCount(old.execute(engine,query("Aminus","B","a.k<b.k"))),999999);
    static_cast<void>(engine.execute("MATCH (a:Aminus) WHERE a.id=0 SET a.k=47"));
    EXPECT_EQ(nativeCount(old.execute(engine,query("Aminus","B","a.k<b.k"))),999999);old.commit();
    EXPECT_EQ(nativeCount(engine.execute(query("Aminus","B","a.k<b.k"),ctx)),999998);EXPECT_EQ(account->used(),0);db.close();
}
TEST(ExperimentalOrderedValueJoinTest, NonAlignedAndDisabledRoutes){
    OrderedDb file;OrderedFlags flags;zyx::Database db(file.path.string());db.open();db.setThreadPoolSize(1);
    std::vector<zyx::Value> keys;for(int64_t i=0;i<768;++i)keys.emplace_back(i);
    fill(db,"A",keys);fill(db,"B",keys);keys.resize(32);fill(db,"SmallA",keys);fill(db,"SmallB",keys);db.save();db.close();db.open();db.setThreadPoolSize(1);
    OrderedObservation actual,off;flags.stage(true);
    EXPECT_EQ(publicCount(db,query("A","B","a.k<b.k"),actual),294528);EXPECT_EQ(actual.rows,0);EXPECT_EQ(actual.route,1);
    flags.disabled();EXPECT_EQ(publicCount(db,query("SmallA","SmallB","a.k<b.k"),off),496);EXPECT_EQ(off.route,0);EXPECT_EQ(off.rows,0);
    db.close();
}
TEST(ExperimentalOrderedValueJoinTest, WideLateLeftPreservesTrueResourceBoundary){
    OrderedDb file;OrderedFlags flags;
    {zyx::Database seed(file.path.string());seed.open();seed.setThreadPoolSize(1);
    std::vector<zyx::Value>a,b;
    for(int64_t i=0;i<1024;++i){a.emplace_back(i);b.emplace_back(i+1024);}
    a[5]=std::string(16U*1024U*1024U,'z');
    fill(seed,"A",a);fill(seed,"B",b);seed.save();seed.close();}
    graph::Database db(file.path.string());db.open();db.setThreadPoolSize(1);auto read=readBackend(db);
    LogicalReadExecutionOptions opts;opts.bounds.maximum_materialized_bytes=64U*1024U*1024U;
    QueryEngine engine(read,db.getLogicalGraphWriteBackend(),opts);
    for(bool flag:{false,true}){
        SCOPED_TRACE(flag);
        flags.stage(flag);
        for(size_t cap:{16U*1024U*1024U,32U*1024U*1024U}){
            SCOPED_TRACE(cap);
            auto account=std::make_shared<ResourceAccount>(read->queryResourceDomain(),ResourceClass::RCK_QUERY,cap);
            QueryContext ctx;ctx.resource_account=account;OrderedObservation obs;
            graph::debug::PerfTrace::ScopedObserver observer(&obs,OrderedObservation::receive);
            if(cap==16U*1024U*1024U){
                try{(void)engine.execute(query("A","B","a.k>b.k"),ctx);ADD_FAILURE()<<"wide value succeeded under impossible cap";}
                catch(const std::exception&e){EXPECT_EQ(std::string(e.what()),"hierarchical resource admission denied");}
            }else{
                EXPECT_EQ(nativeCount(engine.execute(query("A","B","a.k>b.k"),ctx)),1024);
                EXPECT_EQ(obs.rows,flag?1022:0);EXPECT_EQ(obs.restores,flag?1:0);
            }
            EXPECT_EQ(account->used(),0);
        }
    }db.close();
}
#endif
