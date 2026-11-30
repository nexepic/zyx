#include "graph/storage/PwriteHelper.hpp"
#include "graph/storage/relocatable/backend/RelocatableStorageBackend.hpp"
#include "graph/storage/relocatable/metadata/RelocatableMetadataStore.hpp"
#include <cstdarg>
#include <filesystem>
#include <iostream>
#include <optional>
#include <string>
#include <sys/stat.h>
#include <fcntl.h>

using namespace graph::storage;
extern "C" int __real_open(const char *,int,...);
extern "C" ssize_t __real_pwrite(int,const void *,size_t,off_t);
extern "C" int __real_ftruncate(int,off_t);
extern "C" int __real_fsync(int);
extern "C" int __real_fdatasync(int);
namespace {
void need(bool yes,const char *s){if(!yes)throw std::runtime_error(s);}
struct File {int fd=-1;~File(){if(fd>=0)::close(fd);}};
struct Identity {
 dev_t dev{}; ino_t ino{}; off_t eof{};
 bool operator==(const Identity &) const=default;
};
Identity id(int fd){
 struct stat st{};
 need(fd>=0 && ::fstat(fd,&st)==0 && S_ISREG(st.st_mode),"not a native regular file");
 return {st.st_dev,st.st_ino,st.st_size};
}
void lockExclusive(int fd){
 struct flock record{};
 record.l_type=F_WRLCK;record.l_whence=SEEK_SET;record.l_start=0;record.l_len=1;
 need(::fcntl(fd,F_OFD_SETLK,&record)==0,"exclusive lab fence unavailable");
}
std::array<SuperblockPair::SlotBytes,2> headers(int readFd,int writeFd=INVALID_FILE_HANDLE){
 auto io=std::make_shared<StorageIO>(nullptr,writeFd,readFd,writeFd==INVALID_FILE_HANDLE?
      StorageIOAccessMode::SIOAM_READ_ONLY:StorageIOAccessMode::SIOAM_READ_WRITE);
 SuperblockFile boot(io);
 return {boot.readSlot(0),boot.readSlot(1)};
}
struct StopEarly {};
struct State {
 std::string path,variant;
 bool armed=false,blockedWrite=false;
 int planFd=-1, backendWrite=-1, streamFd=-1;
 Identity planned{};
 std::array<SuperblockPair::SlotBytes,2> ticket;
} state;
void barrier(const char *name){
 std::cout<<"BARRIER "<<name<<std::endl;
 std::string line;
 need(std::getline(std::cin,line) && line=="continue","missing barrier acknowledgement");
}
bool protectedFd(int fd){
 if(!state.armed || fd<0)return false;
 struct stat st{};
 return ::fstat(fd,&st)==0 && S_ISREG(st.st_mode);
}
void mutationRejected(){
 state.blockedWrite=true;
 errno=EPERM;
}
int matchingStream(int planFd) {
 int result=-1;
 for(const auto &entry:std::filesystem::directory_iterator("/proc/self/fd")){
  const int fd=std::stoi(entry.path().filename());
  if(fd==planFd) continue;
  struct stat s{};
  if(::fstat(fd,&s)==0 && s.st_dev==state.planned.dev && s.st_ino==state.planned.ino){
   need(result<0,"not exactly one extra stream descriptor");
   result=fd;
  }
 }
 return result;
}
}
extern "C" int __wrap_open(const char *path,int flags,...){
 mode_t mode=0;
 if((flags&O_CREAT) || (flags&O_TMPFILE)==O_TMPFILE) {
  va_list args;va_start(args,flags);mode=static_cast<mode_t>(va_arg(args,int));va_end(args);
 }
 if(!state.armed || path!=state.path)return __real_open(path,flags,mode);
 if((flags&O_ACCMODE)==O_RDWR){
  need(state.streamFd<0 && state.backendWrite<0,"duplicate writable open");
  state.streamFd=matchingStream(state.planFd);
  need(state.streamFd>=0,"could not observe first stream on original identity");
  if(state.variant=="after-stream")barrier("after-stream");
  const auto fd=__real_open(path,flags,mode);
  state.backendWrite=fd;
  if(fd>=0)lockExclusive(fd);
  return fd;
 }
 if((flags&O_ACCMODE)==O_RDONLY && state.backendWrite>=0){
  if(state.variant=="after-write" || state.variant=="same")barrier("after-write");
  File reader{__real_open(path,flags,mode)};
  const auto read=id(reader.fd),write=id(state.backendWrite),stream=id(state.streamFd);
  need(headers(reader.fd,state.backendWrite)==state.ticket &&
       headers(state.planFd)==state.ticket,"candidate headers not byte-identical");
  need(stream==state.planned,"stream should still point to original file");
  std::cout<<"HANDLE_IDENTITIES plan "<<state.planned.ino<<" stream "<<stream.ino
           <<" write "<<write.ino<<" read "<<read.ino<<'\n';
  if(state.variant=="after-write")
   need(write==state.planned && read!=write,"did not reproduce split reader/writer");
  else if(state.variant=="after-stream")
   need(write==read && write!=stream,"did not reproduce stale stream");
  else need(write==read && stream==write,"control acquired mixed handles");
  if(write!=state.planned || read!=write || stream!=write){
   std::cout<<"REJECT_MIXED_BEFORE_RECOVERY nominal_ticket_match=1\n";
  } else std::cout<<"SAME_HANDLES_BEFORE_RECOVERY\n";
  throw StopEarly{};
 }
 return __real_open(path,flags,mode);
}
extern "C" ssize_t __wrap_pwrite(int fd,const void *buf,size_t n,off_t pos){
 if(protectedFd(fd)){mutationRejected();return -1;}
 return __real_pwrite(fd,buf,n,pos);
}
extern "C" int __wrap_ftruncate(int fd,off_t end){
 if(protectedFd(fd)){mutationRejected();return -1;}
 return __real_ftruncate(fd,end);
}
extern "C" int __wrap_fsync(int fd){
 if(protectedFd(fd)){mutationRejected();return -1;}
 return __real_fsync(fd);
}
extern "C" int __wrap_fdatasync(int fd){
 if(protectedFd(fd)){mutationRejected();return -1;}
 return __real_fdatasync(fd);
}
int main(int argc,char **argv) try{
 need(argc==3,"mode PATH");
 state.variant=argv[1];
 need(state.variant=="after-write" || state.variant=="after-stream" || state.variant=="same","unknown case");
 state.path=std::filesystem::canonical(argv[2]).string();
 File pinned{::open(state.path.c_str(),O_RDONLY|O_CLOEXEC)};
 state.planFd=pinned.fd;state.planned=id(pinned.fd);state.ticket=headers(pinned.fd);
 RelocatableStorageBackendOptions options;
 options.open_mode=OpenMode::OPEN_EXISTING_FILE;
 options.data_path=state.path;
 RelocatableStorageBackend backend(options);
 state.armed=true;
 try{backend.open();throw std::runtime_error("expected native open wrapper stop");}
 catch(const StopEarly &){}
 state.armed=false;
 need(!state.blockedWrite,"backend attempted mutation before guard");
 std::cout<<"STOPPED pristine_io=1\n";
 return 0;
}catch(const std::exception &e){std::cerr<<e.what()<<'\n';return 1;}
