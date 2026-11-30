// POSIX control only: the actual ZYX native helper supplies length directly.
#include "graph/storage/PwriteHelper.hpp"
#include <array>
#include <cstdio>
#include <cstdlib>
#include <iostream>
#include <stdexcept>

using namespace graph::storage;
void require(bool ok,const char *what){if(!ok)throw std::runtime_error(what);}
struct Handle { int fd; ~Handle(){if(fd>=0) ::close(fd);} };
int main() try{
 char path[]="/tmp/zyx-explicit-eof-XXXXXX";
 Handle original{::mkstemp(path)};
 require(original.fd>=0,"mkstemp");
 require(::unlink(path)==0,"unlink disposable fixture");
 std::array<unsigned char,16384> bytes{};
 bytes.fill(0x5A);
 require(::write(original.fd,bytes.data(),bytes.size())==static_cast<ssize_t>(bytes.size()),"seed");
 Handle duplicate{::dup(original.fd)};
 require(duplicate.fd>=0,"dup");
 require(::lseek(original.fd,4096,SEEK_SET)==4096,"legacy planned cursor");
 std::array<unsigned char,37> recovered{};
 require(::pread(duplicate.fd,recovered.data(),recovered.size(),160)==37,"POSIX explicit read");
 require(::lseek(original.fd,0,SEEK_CUR)==4096,"POSIX pread changed cursor");
 require(::lseek(duplicate.fd,197,SEEK_SET)==197 && ::lseek(original.fd,0,SEEK_CUR)==197,"dup does not share cursor");
 require(portable_ftruncate(original.fd,4096)==0,"portable_ftruncate");
 uint64_t result=0;
 require(portable_file_size(duplicate.fd,&result)==0 && result==4096,"portable_ftruncate followed shared cursor");
 require(portable_fsync(original.fd)==0,"portable_fsync");
 std::cout<<"POSIX_CONTROL shared cursor 197; explicit EOF "<<result<<'\n';
 return 0;
}catch(const std::exception &e){std::cerr<<e.what()<<'\n'; return 1;}
