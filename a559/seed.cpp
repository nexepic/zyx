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
Rows readq(zyx::Transaction&t,const string&q,bool timed=false){
 auto u=now();auto a=t.execute(q);auto v=now();if(!a.isSuccess())throw runtime_error(a.getError());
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
void run(int argc,char**argv){
 string mode=argc>2?argv[2]:"read";auto path=filesystem::absolute(argv[1]).string();zyx::Database db(path);db.setThreadPoolSize(1);
 if(mode=="seed"){check(!filesystem::exists(path));seed(db,argv[3]);return;}
 auto u=now();check(db.openIfExists());auto v=now();auto tx=db.beginReadOnlyTransaction();auto w=now();cerr<<"open_tx_ns "<<v-u<<" "<<w-v<<endl;
 if(mode=="q"){Rows expected;for(int i=0;i<stoi(argv[4]);i++){auto r=readq(tx,argv[3],true);if(!i)expected=move(r);else check(expected==r);}emit(expected);}
 else{auto before=readq(tx,allq);check(before==readq(tx,"MATCH (y)<-[e]-(x)"+suffix));
 if(mode=="set"||mode=="back"){auto t=db.beginTransaction();auto r=readq(t,"MATCH ()-[e:E]->() WHERE e.i=1 SET e.v=false RETURN id(e)");check(r.size()==1&&r[0][0]==before[0][0]);auto staged=readq(t,allq);auto after=before;after.at(0).at(5)=false;check(staged==after&&before!=after);if(mode=="set")t.commit();else t.rollback();check(before==readq(tx,allq));auto fresh=db.beginReadOnlyTransaction();auto actual=readq(fresh,allq);check(actual==(mode=="set"?after:before));emit(actual);fresh.rollback();}
 else emit(before);}tx.rollback();}
int main(int argc,char**argv){
#ifdef CONTROL
 auto owner=ProcessResourceDomains::defaultOwner();if(auto e=getenv("CAP")){auto cap=stoull(e);check(cap<=owner->database_limits_.classes[2]);owner->database_limits_.classes[2]=cap;}
#endif
 int rc=0;try{run(argc,argv);}catch(exception&e){cerr<<"error "<<e.what()<<endl;rc=1;}
#ifdef CONTROL
 cerr<<"closed "<<owner->process_->usage().total<<endl;if(owner->process_->usage().total)return 3;
#endif
 return rc;}
