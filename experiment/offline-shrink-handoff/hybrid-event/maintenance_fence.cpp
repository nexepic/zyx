#include "graph/storage/relocatable/backend/RelocatableStorageBackend.hpp"
#include "graph/storage/PwriteHelper.hpp"
#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <filesystem>
#include <iostream>
#include <stdexcept>
#include <string_view>

using namespace graph::storage;
using graph::PropertyValue;
namespace {
void need(bool p,const char *e){if(!p)throw std::runtime_error(e);}
struct File { int fd=-1; ~File(){if(fd>=0)::close(fd);} };
bool lock(int fd, int command, short type){
 struct flock record{};
 record.l_type=type;
 record.l_whence=SEEK_SET;
 record.l_start=0;
 record.l_len=1;
 if(::fcntl(fd,command,&record)==0)return true;
 if(errno==EAGAIN || errno==EACCES)return false;
 throw std::system_error(errno,std::generic_category(),"record lock");
}
void wait(){std::cout<<"HELD"<<std::endl;std::string s;need(bool(std::getline(std::cin,s)),"missing final signal");}
void verifySeed(RelocatableStorageBackend &b){
 auto snapshot=b.openLogicalGraphReadSnapshot();
 need(snapshot->readNodeProperty(1U,"value")==PropertyValue(int64_t{7}),"seed value changed");
}
}

int main(int argc,char **argv) try{
 need(argc==3,"mode PATH");
 std::string_view mode(argv[1]);
 RelocatableStorageBackendOptions opts;
 opts.data_path=std::filesystem::absolute(argv[2]);
 opts.query_scratch_enabled=true;
 opts.maximum_database_query_scratch_bytes=RSS_SEGMENT_SIZE;
 opts.open_mode=OpenMode::OPEN_EXISTING_FILE;
 if(mode=="crash"){
  opts.open_mode=OpenMode::OPEN_CREATE_NEW_FILE;
  auto b=RelocatableStorageBackend::initializeNew(opts);b->open();
  need(b->createLogicalNodes({{{"CrashSeed"},{{"value",PropertyValue(int64_t{7})}}}}).front()==1,"seed id");
  auto scratch=b->openNativeQueryScratchSession(RSS_SEGMENT_SIZE,1);
  need(bool(scratch),"create orphan scratch");
  std::vector<std::byte> bytes(4096,std::byte{0x3a});
  auto h=scratch->write(bytes);
  need(scratch->read(h)==bytes,"orphan validation");
  std::_Exit(87);
 }
 const bool onlyFence=mode.starts_with("maint-") || mode.starts_with("hold-") || mode=="close-unrelated";
 const bool admit=!mode.starts_with("stock-");
 const bool writer=mode.ends_with("-rw") || mode.starts_with("maint-") || mode=="close-unrelated";
 File admission;
 if(admit){
  admission.fd=::open(argv[2],(writer?O_RDWR:O_RDONLY)|O_CLOEXEC);
  need(admission.fd>=0,"open fence fd");
  bool ok;
  if(mode=="hold-flock"){
   ok=::flock(admission.fd,LOCK_SH|LOCK_NB)==0;
   if(!ok)need(errno==EWOULDBLOCK,"shared flock");
  }else{
   ok=lock(admission.fd,mode.ends_with("-posix")?F_SETLK:F_OFD_SETLK,
           mode.starts_with("maint-")||mode=="close-unrelated"?F_WRLCK:F_RDLCK);
  }
  if(!ok){std::cout<<"BUSY_BEFORE_BACKEND_OPEN\n";return 3;}
 }
 if(onlyFence){
  if(mode=="close-unrelated" || mode=="maint-posix"){
   File other{::open(argv[2],O_RDONLY|O_CLOEXEC)};
   need(other.fd>=0,"open unrelated descriptor");
  } // Deliberately close a separate descriptor on the same inode before waiting.
  wait();
  return 0;
 }
 opts.open_mode=writer?OpenMode::OPEN_EXISTING_FILE:OpenMode::OPEN_READ_ONLY_EXISTING_FILE;
 {
  RelocatableStorageBackend b(opts); b.open();
  if(!mode.starts_with("stock-check-"))verifySeed(b);
  if(mode=="stock-held-writer-rw"){
   (void)b.verifyIntegrity(); // Recover before the cutover, while the path still names this inode.
   wait();
   b.replaceLogicalNodeProperties({{1U,{{"value",PropertyValue(int64_t{37})}}}});
   std::cout<<"OLD_COMMIT_ACK\n";
  }else if(mode=="stock-check-present-ro" || mode=="stock-check-absent-ro"){
   const bool present=mode=="stock-check-present-ro";
   {
    auto snapshot=b.openLogicalGraphReadSnapshot();
    need(snapshot->readNodeProperty(1U,"value")==PropertyValue(int64_t{present?37:7}),"unexpected old writer marker");
   }
   (void)b.verifyIntegrity();
   std::cout<<(present?"OLD_MARKER_PRESENT":"OLD_MARKER_ABSENT")<<"\n";
  }else if(mode.starts_with("inspect-")){
   bool rejected=false;
   try{(void)b.verifyIntegrity();}catch(const FormatException &){rejected=true;}
   need(rejected,"orphan unexpectedly absent");
   std::cout<<"ORPHAN_RETAINED\n";
  }else if(writer) {
   (void)b.verifyIntegrity();
   auto scratch=b.openNativeQueryScratchSession(RSS_SEGMENT_SIZE,1);
   need(bool(scratch),"recovered quota unavailable");
   std::vector<std::byte> bytes(4096,std::byte{0x6b});
   auto h=scratch->write(bytes);
   need(scratch->read(h)==bytes,"new scratch bytes");
   scratch->finish();
   (void)b.verifyIntegrity();
   std::cout<<"RECOVERY_OK_QUOTA_REUSED\n";
  }else{
   auto pinned=b.openLogicalGraphReadSnapshot();
   wait();
   need(pinned->readNodeProperty(1U,"value")==PropertyValue(int64_t{7}),"pinned seed changed");
  }
  b.close();
 } // Entire ordinary backend and its fd teardown precede admission release.
 return 0;
} catch(const std::exception &e){std::cerr<<e.what()<<"\n";return 1;}
