#include "gate.hpp"
#include "graph/debug/PerfTrace.hpp"
#include <array>
#include "zyx/zyx.hpp"
#include <chrono>
#include <ctime>
#include <stdexcept>
#include <iostream>
#include <variant>
#include <unordered_map>
#include <string>
#include <cstdint>
using I=std::int64_t;
I tick(){return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();}
I cpu(){timespec t{};if(clock_gettime(CLOCK_THREAD_CPUTIME_ID,&t))throw std::runtime_error("clock");return I(t.tv_sec)*1000000000+t.tv_nsec;}
int main(int argc,char** argv)try{
 if(argc!=7)throw std::runtime_error("path tag order");
 auto a=tick();zyx::Database db(argv[1]);db.setThreadPoolSize(1);
 if(!db.openIfExists())throw std::runtime_error("open");
 auto b=tick();{
 auto tx=db.beginReadOnlyTransaction();auto c=tick();
 using T=graph::debug::PerfTrace;bool diag=std::string(argv[3])=="diag";
 char mode=std::string(argv[2]).back();
 for(int j=0;j<(diag?1:2);j++){
 if(diag){T::reset();T::setValueCollectionEnabled(true);}
 auto t=cpu(),s=tick();
 std::string q=argv[4];
 auto x=tick();Gate gate(q);auto r=tx.execute(q);auto y=tick();
 if(!r.isSuccess()||r.getColumnCount()!=(std::string(argv[5])=="-"?1:2)||!r.hasNext())throw std::runtime_error("shape "+r.getError());
 r.next();I n=std::get<I>(r.get(0));if(n!=atoll(argv[6])||(std::string(argv[5])!="-"&&std::get<I>(r.get(1))!=atoll(argv[5]))||r.hasNext())throw std::runtime_error("typed");
 auto z=tick(),u=cpu();
 std::cout<<"row "<<argv[2]<<" "<<j<<" "<<n<<" "<<x-s<<" "<<y-x<<" "<<z-y<<" "<<z-s<<" "<<u-t<<"\n";
 if(diag){
 for(auto &[k,v]:T::snapshotAndReset())if(v.valueCalls)std::cerr<<argv[2]<<" "<<k<<" "<<v.maximumValue<<" "<<v.valueCalls<<" "<<v.totalValue<<"\n";
 T::setValueCollectionEnabled(false);
 auto p=tx.execute("EXPLAIN "+q);if(!p.isSuccess())throw std::runtime_error(p.getError());
 while(p.hasNext()){p.next();for(int i=0;i<p.getColumnCount();i++){auto v=p.get(i);if(auto s=std::get_if<std::string>(&v))std::cout<<*s<<"\n";}}
 }
 }
 a=tick();tx.rollback();b=tick();
 }
 db.close();std::cout<<"end "<<argv[2]<<" "<<b-a<<" "<<tick()-b<<"\n";
}catch(const std::exception &e){std::cerr<<e.what()<<"\n";return 1;}
