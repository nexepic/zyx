#include "gate.hpp"
#include "graph/query/QueryGuard.hpp"
#include "graph/query/api/QueryEngine.hpp"
#include "graph/query/execution/ResourceCoordinator.hpp"
#include "graph/storage/relocatable/backend/RelocatableStorageBackend.hpp"
#include "graph/debug/PerfTrace.hpp"
#include "zyx/zyx.hpp"
#include <bit>
#include <iostream>
#include <chrono>
#include <fstream>
#include <map>
#include <sstream>
#include <filesystem>
#ifdef CONTROL
#include "query/execution/ProcessResourceDomains.hpp"
using namespace graph::query::execution::detail;
#endif
using namespace std;
using I=int64_t;
using Row=vector<zyx::Value>;
using Rows=vector<Row>;
using C=chrono::steady_clock;
auto now(){return chrono::duration_cast<chrono::nanoseconds>(C::now().time_since_epoch()).count();}
void check(bool b){if(!b)throw runtime_error("assertion");}
const string suffix=" RETURN id(e) AS rid,id(x) AS src,id(y) AS dst,type(e) AS t,e.i AS i,e.v AS v ORDER BY rid";
const string allq="MATCH (x)-[e]->(y)"+suffix;
Rows readq(zyx::Transaction&t,const string&q,bool timed=false,bool writer=false){
 auto u=now();auto a=[&](){Gate gate(q, !writer);return t.execute(q);}();auto v=now();if(!a.isSuccess())throw runtime_error(a.getError());
 Rows rows;while(a.hasNext()){a.next();auto&row=rows.emplace_back();for(int i=0;i<a.getColumnCount();i++)row.push_back(a.get(i));}
 auto w=now();if(timed)cerr<<"ns "<<v-u<<" "<<w-v<<" "<<w-u<<" "<<rows.size()<<endl;
 return rows;}
void emit(const Rows&r){
 for(auto&row:r){cout<<"SDK fresh";for(auto&v:row){cout<<" "<<v.index()<<":";
 if(auto x=get_if<string>(&v))cout<<*x;
 else if(auto x=get_if<I>(&v))cout<<*x;
 else if(auto x=get_if<bool>(&v))cout<<*x;
 else if(auto x=get_if<double>(&v))cout<<bit_cast<uint64_t>(*x);
 else if(v.index())throw runtime_error("unsupported");
 }cout<<'\n';}}
void seed(zyx::Database&db,string path){
 db.open();auto w=db.beginTransaction();for(int i=0;i<6;i++)check(w.createNode("N",{{"k",I(i)},{"v",I(-i)}})==i+1);w.commit();
 if(!getenv("WITHOUT")){auto res=db.execute("CREATE CONSTRAINT unique_i FOR ()-[e:E]-() REQUIRE e.i IS UNIQUE");check(res.isSuccess());}
 ifstream f(path);check(f.good());string line;vector<tuple<I,I,string,unordered_map<string,zyx::Value>>> data;
 while(getline(f,line)){istringstream ss(line);I rid,s,d,i,k;string type,x;check(bool(ss>>rid>>s>>d>>type>>i>>k));ss>>x;
 auto&[a,b,t,p]=data.emplace_back();a=s;b=d;t=type;p["i"]=i;
 if(k==1)p["v"]=bool(stoi(x));else if(k==3)p["v"]=bit_cast<double>(stoull(x));else if(k==4)p["v"]=x;else check(!k);}
 for(size_t j=0;j<data.size();j+=512){auto tx=db.beginTransaction();for(size_t n=j;n<min(j+512,data.size());n++){auto&[a,b,t,p]=data[n];check(tx.createEdge(a,b,t,p)>0);}tx.commit();cerr<<"batch "<<j<<endl;}}
using T=graph::debug::PerfTrace;
void diag(zyx::Transaction& tx,string label,string q){
 T::reset();T::setValueCollectionEnabled(true);
 try{auto r=readq(tx,q,false,label=="writer");cout<<label<<" ";emit(r);}catch(exception&e){cout<<label<<" ERROR "<<e.what()<<endl;}
 T::setValueCollectionEnabled(false);auto d=T::snapshotAndReset();
 cerr<<label<<" "<<d["experimental.route_build"].totalValue<<" "<<d["experimental.route_replay"].totalValue<<" "<<d["experimental.reused"].totalValue<<" "<<d["native_graph.read.adjacency_topology_scan_edges"].totalValue<<endl;
}
void run(int argc,char**argv){
 if(string(argv[2])=="guard"){
 using namespace graph;
 storage::RelocatableStorageBackendOptions opts;opts.data_path=argv[1];
 auto b=make_shared<storage::RelocatableStorageBackend>(opts);b->open();
 {query::QueryEngine engine(b);using namespace query::execution::detail;
 for(int ms:{0,1,4,15,50}){if(ms&&getenv("QCAP"))break;
 query::QueryContext ctx;ctx.execMode=query::ExecMode::EM_READ_ONLY;
 auto ac=make_shared<ResourceAccount>(b->queryResourceDomain(),ResourceClass::RCK_QUERY,getenv("QCAP")?stoull(getenv("QCAP")):4194304);ctx.resource_account=ac;
 query::QueryGuard guard(ms,0);if(ms)ctx.guard=&guard;
 T::reset();T::setValueCollectionEnabled(true);
 try{Gate gate(argv[3]);auto r=engine.execute(argv[3],ctx);cout<<r.rowCount()<<" OK ";}catch(exception&e){cout<<e.what()<<" ";}
 ctx.guard=nullptr;auto d=T::snapshotAndReset();T::setValueCollectionEnabled(false);
 cout<<ms<<" "<<d["experimental.reused"].totalValue<<" "<<ac->used()<<endl;check(!ac->used());
 {auto r=engine.execute("RETURN 1 AS n",ctx);check(r.rowCount()==1);}check(!ac->used());
 }}b->close();return;
 }

 string mode=argc>2?argv[2]:"read";auto path=filesystem::absolute(argv[1]).string();zyx::Database db(path);db.setThreadPoolSize(1);
 if(mode=="seed"){check(!filesystem::exists(path));seed(db,argv[3]);return;}
 auto u=now();check(db.openIfExists());auto v=now();auto tx=db.beginReadOnlyTransaction();auto w=now();cerr<<"open_tx_ns "<<v-u<<" "<<w-v<<endl;
 if(mode=="many"){for(int i=3;i<argc;i++)diag(tx,to_string(i),argv[i]);}
 else if(mode=="life"){
 string q=argv[3];diag(tx,"old",q);
 for(int j=0;j<2;j++){auto w=db.beginTransaction();w.createEdge(2,3,"T",{{"i",I(500)}});diag(w,"writer",q);if(j)w.commit();else w.rollback();
 diag(tx,"pinned",q);auto f=db.beginReadOnlyTransaction();diag(f,"fresh",q);f.rollback();}
 }
 else if(mode=="q"){Rows expected;for(int i=0;i<stoi(argv[4]);i++){auto r=readq(tx,argv[3],true);if(!i)expected=move(r);else check(expected==r);}emit(expected);}
 else{auto before=readq(tx,allq);check(before==readq(tx,"MATCH (y)<-[e]-(x)"+suffix));
 if(mode=="set"||mode=="back"){auto t=db.beginTransaction();auto r=readq(t,"MATCH ()-[e:E]->() WHERE e.i=1 SET e.v=false RETURN id(e)");check(r.size()==1&&r[0][0]==before[0][0]);auto staged=readq(t,allq);auto after=before;after.at(0).at(5)=false;check(staged==after&&before!=after);if(mode=="set")t.commit();else t.rollback();check(before==readq(tx,allq));auto fresh=db.beginReadOnlyTransaction();auto actual=readq(fresh,allq);check(actual==(mode=="set"?after:before));emit(actual);fresh.rollback();}
 else emit(before);}tx.rollback();}
int main(int argc,char**argv){
#ifdef CONTROL
 auto owner=ProcessResourceDomains::defaultOwner();if(auto e=getenv("CAP")){auto cap=stoull(e);check(cap<=owner->database_limits_.classes[2]);owner->database_limits_.classes[2]=cap;}
#endif
 if(auto e=getenv("WCAP"))owner->database_limits_.classes[static_cast<size_t>(ResourceClass::RCK_WRITE)]=stoull(e); int rc=0;try{run(argc,argv);}catch(exception&e){cerr<<"error "<<e.what()<<endl;rc=1;}
#ifdef CONTROL
 cerr<<"closed "<<owner->process_->usage().total<<endl;if(owner->process_->usage().total)return 3;
#endif
 return rc;}
