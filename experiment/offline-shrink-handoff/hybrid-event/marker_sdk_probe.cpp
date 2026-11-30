#include "zyx/zyx.hpp"
#include "graph/storage/PwriteHelper.hpp"
#include <iostream>
#include <string_view>
#include <sys/stat.h>

extern "C" ssize_t __real_pwrite(int,const void *,size_t,off_t);
namespace {
bool armed=false, paused=false;
struct stat expected {};
void require(bool b,const char *message){if(!b)throw std::runtime_error(message);}
void go(){
 std::string next;
 require(std::getline(std::cin,next) && next=="continue","bad acknowledgement");
}
int64_t count(zyx::Result r){
 if(!r.isSuccess())throw std::runtime_error(r.getError());
 require(r.hasNext(),"no count row");
 r.next();
 return std::get<int64_t>(r.get(0));
}
constexpr const char *query="MATCH (n:MarkerLab) RETURN count(n)";
}
extern "C" ssize_t __wrap_pwrite(int fd,const void *buf,size_t n,off_t at){
 if(armed && !paused && n==4096 && (at==0||at==4096)){
  struct stat got{};
  if(::fstat(fd,&got)==0 && got.st_dev==expected.st_dev && got.st_ino==expected.st_ino){
   paused=true;
   std::cout<<"WRITE_PENDING slot "<<at/4096<<std::endl;
   go();
  }
 }
 return __real_pwrite(fd,buf,n,at);
}
int main(int argc,char **argv) try{
 require(argc==3,"mode FILE");
 const std::string_view mode=argv[1];
 zyx::Database db(argv[2]);db.open();db.setThreadPoolSize(1);
 if(mode=="create"){
  auto b=db.beginBulkTransaction();require(b.createNode("MarkerLab",{{"key",int64_t(1)}})>0,"seed ID");
  b.commit();db.save();db.close();return 0;
 }
 if(mode=="view"){
  std::cout<<"COUNT "<<count(db.execute(query))<<std::endl;
  db.close();return 0;
 }
 if(mode=="pinned"){
  auto t=db.beginReadOnlyTransaction();
  const auto before=count(t.execute(query));
  std::cout<<"PINNED "<<before<<std::endl;go();
  try{
   const auto after=count(t.execute(query));
   std::cout<<"AFTER_PIN "<<after<<std::endl;
  }catch(const std::exception &e){std::cout<<"AFTER_PIN_REFUSED "<<e.what()<<'\n';}
  t.rollback();db.close();return 0;
 }
 require(mode=="open-idle" || mode=="prepared" || mode=="publishing","bad mode");
 bool ack=false;
 try{
  if(mode=="open-idle"){
   std::cout<<"SDK_OPEN"<<std::endl;go();
   require(db.createNode("MarkerLab",{{"key",int64_t(2)}})>0,"create ID");
   ack=true;
  }else{
   auto tx=db.beginTransaction();
   require(tx.createNode("MarkerLab",{{"key",int64_t(2)}})>0,"staged ID");
   if(mode=="prepared"){
    std::cout<<"SDK_STAGED"<<std::endl;go();
   }else{
    require(::stat(argv[2],&expected)==0,"file stat failed");
    armed=true;
   }
   tx.commit();armed=false;ack=true;
  }
 }catch(const std::exception &e){
  armed=false;std::cout<<"WRITE_REFUSED "<<e.what()<<'\n';
 }
 if(mode=="publishing")require(paused,"no actual root write barrier");
 if(ack)std::cout<<"COMMIT_ACK\n";
 try{db.close();}catch(const std::exception &e){std::cout<<"CLOSE_REFUSED "<<e.what()<<'\n';}
 return 0;
}catch(const std::exception &e){std::cerr<<e.what()<<'\n';return 3;}
