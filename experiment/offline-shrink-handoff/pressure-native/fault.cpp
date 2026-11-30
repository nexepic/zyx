#include <cerrno>
#include <cstdio>
#include <string_view>
#include <unistd.h>
#include <sys/stat.h>
#include <cstdint>
std::string_view fault;
off_t oldeof=0;
bool fired=false;
void arm_fault(std::string_view mode,uint64_t eof){fault=mode;oldeof=eof;}
extern "C" ssize_t __real_pwrite(int,const void*,size_t,off_t);
extern "C" int __real_ftruncate(int,off_t);
static long long sizeOf(int f){struct stat s{};if(fstat(f,&s)<0)return -1;return s.st_size;}
extern "C" ssize_t __wrap_pwrite(int f,const void *p,size_t n,off_t o){
 if(oldeof && !fired){
   if(fault.ends_with("-extend") && o==oldeof+131071 && n==1){
    fired=true;std::fprintf(stderr,"ENOSPC extend eof=%lld\n",sizeOf(f));errno=ENOSPC;return -1;
   }
   if(o==oldeof && n==4096 && (fault.ends_with("-init") || fault.ends_with("-short"))){
    fired=true; std::fprintf(stderr,"fault header eof=%lld\n",sizeOf(f));
    if(fault.ends_with("-init")){errno=ENOSPC;return -1;}
    auto r=__real_pwrite(f,p,128,o);
    std::fprintf(stderr,"physically forwarded %zd bytes\n",r);return r;
   }
 }
 const auto r=__real_pwrite(f,p,n,o);
 if(oldeof && o>=oldeof) std::fprintf(stderr,"append offset=%lld n=%zu result=%zd eof=%lld\n",static_cast<long long>(o),n,r,sizeOf(f));
 return r;
}
extern "C" int __wrap_ftruncate(int f,off_t n){
 const auto a=__real_ftruncate(f,n);
 std::fprintf(stderr,"truncate %lld result %d eof %lld\n",static_cast<long long>(n),a,sizeOf(f));return a;
}
