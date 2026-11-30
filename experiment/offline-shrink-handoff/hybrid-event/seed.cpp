#include "zyx/zyx.hpp"
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <stdexcept>
#include <string_view>

static void check(bool ok,const char *what){if(!ok)throw std::runtime_error(what);}
static int64_t count(zyx::Database &db,const std::string &query){
 auto r=db.execute(query);
 if(!r.isSuccess())throw std::runtime_error(r.getError());
 check(r.hasNext(),"count missing");
 r.next();
 return std::get<int64_t>(r.get(0));
}

int main(int argc,char **argv){
 try {
  check(argc==4,"usage: MODE FILE N");
  const auto mode=std::string_view(argv[1]);
  const int64_t n=std::stoll(argv[3]);
  check(n>0 && n%5==0,"N positive divisible by five");
  check((mode=="seed")!=std::filesystem::exists(argv[2]),"wrong file existence");
  zyx::Database db(std::filesystem::absolute(argv[2]).string());db.open();db.setThreadPoolSize(1);
  if(mode=="append-after-fallback" || mode=="read-after-fallback"){
   if(mode=="append-after-fallback"){
    check(count(db,"MATCH (n:Item) RETURN count(n)")==n*4/5,"fallback starting count");
    const auto id=db.createNode("Item",{{"key",n+1},{"score",int64_t(123)},{"bucket",int64_t(9)},{"text",std::string("fallback-write")}});
    check(id>0,"new identity");
    std::cout<<"durable append id="<<id<<'\n';
   }
   check(count(db,"MATCH (n:Item) RETURN count(n)")==n*4/5+1,"fallback appended count");
   auto r=db.execute("MATCH (n:Item) WHERE n.key=$key RETURN n.score,n.bucket,n.text",{{"key",n+1}});
   check(r.isSuccess() && r.hasNext(),"missing inserted value");
   r.next();
   check(std::get<int64_t>(r.get(0))==123 && std::get<int64_t>(r.get(1))==9 &&
      std::get<std::string>(r.get(2))=="fallback-write" && !r.hasNext(),"fallback value mismatch");
   db.close();
   std::cout<<mode<<" exact value and count="<<(n*4/5+1)<<'\n';
   return 0;
  }
  if(mode=="seed"){
   constexpr int64_t batch=4096;
   for(int64_t lo=0;lo<n;lo+=batch){
    const auto hi=std::min(n,lo+batch);
    std::vector<zyx::PropertyColumn> cols{{"key",{}},{"score",{}},{"bucket",{}},{"text",{}}};
    for(int64_t i=lo;i<hi;++i){
     cols[0].values.emplace_back(i);
     cols[1].values.emplace_back((i*17)%1000);
     cols[2].values.emplace_back(i%13);
     cols[3].values.emplace_back(std::string("field-")+std::to_string(i%7));
    }
    auto tx=db.beginBulkTransaction();
    auto ids=tx.createNodesColumnar("Item",static_cast<size_t>(hi-lo),cols);
    check(ids.size()==size_t(hi-lo),"insert count");
    tx.commit();
   }
  }else if(mode=="stripe"){
   check(count(db,"MATCH (n:Item) RETURN count(n)")==n,"stripe input count");
   constexpr int64_t stripeBlock=250; // <=50 deletions per ordinary public transaction.
   for(int64_t lo=0;lo<n;lo+=stripeBlock){
    const auto hi=std::min(n,lo+stripeBlock);
    auto r=db.execute("MATCH (n:Item) WHERE n.key >= $lo AND n.key < $hi AND n.key % 5 = 0 DELETE n",
       {{"lo",lo},{"hi",hi}});
    if(!r.isSuccess())throw std::runtime_error("stripe block "+std::to_string(lo)+": "+r.getError());
    if(hi%10000==0)std::cerr<<"striped keys through "<<hi<<'\n';
   }
  }else check(mode=="inspect" || mode=="verify-stripe","unknown mode");
  const bool striped=mode=="stripe" || mode=="verify-stripe";
  const auto rows=count(db,"MATCH (n:Item) RETURN count(n)");
  check(rows==(striped?n*4/5:n),"count mismatch");
  const auto sum=count(db,"MATCH (n:Item) RETURN sum(n.key)");
  const auto full=n*(n-1)/2;
  check(sum==(striped?full-5*(n/5)*(n/5-1)/2:full),"key sum mismatch");
  if(mode=="verify-stripe"){
   std::vector<bool> seen(static_cast<size_t>(n),false);
   size_t checked=0;
   for(int64_t lo=0;lo<n;lo+=2000){
    const auto hi=std::min(n,lo+2000);
    auto result=db.execute("MATCH (n:Item) WHERE n.key >= $lo AND n.key < $hi RETURN n.key,n.score,n.bucket,n.text",
       {{"lo",lo},{"hi",hi}});
    if(!result.isSuccess())throw std::runtime_error(result.getError());
    while(result.hasNext()){
     result.next();
     const auto k=std::get<int64_t>(result.get(0));
     check(k>=lo&&k<hi&&k%5!=0&&!seen[k],"unexpected or duplicate key");
     check(std::get<int64_t>(result.get(1))==(k*17)%1000 && std::get<int64_t>(result.get(2))==k%13 &&
           std::get<std::string>(result.get(3))==std::string("field-")+std::to_string(k%7),"exact value mismatch");
     seen[k]=true; ++checked;
    }
   }
   check(checked==static_cast<size_t>(rows),"exact point count");
  }
  std::cout<<mode<<" rows="<<rows<<" key_sum="<<sum<<"\n";
  db.close();
 }catch(const std::exception &e){std::cerr<<e.what()<<'\n';return 1;}
}
