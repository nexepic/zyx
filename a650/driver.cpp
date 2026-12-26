#include "graph/storage/StorageIO.hpp"
#include "graph/storage/relocatable/metadata/RelocatableMetadataStore.hpp"
#include <array>
#include <chrono>
#include <fcntl.h>
#include <iostream>
#include <sys/stat.h>
#include <unistd.h>
using namespace graph::storage;
int main(int argc,char **argv) try {
    if(argc!=2) return 1;
    const int fd=std::stoi(argv[1]);
    struct stat st{};
    if(fstat(fd,&st)!=0 || st.st_dev!=27 || st.st_ino!=3847650 ||
       st.st_nlink!=1 || st.st_size!=22020096 || fcntl(fd,F_GETLEASE)!=F_WRLCK) return 2;
    using Clock=std::chrono::steady_clock;
    const auto start=Clock::now();
    auto io=std::make_shared<StorageIO>(nullptr,fd,fd,StorageIOAccessMode::SIOAM_READ_WRITE,22020096);
    std::array<char,8192> before{},after{};
    if(pread(fd,before.data(),before.size(),0)!=ssize_t(before.size())) return 3;
    auto m=RelocatableMetadataStore::open(io);
    {
        auto guard=m->beginWrite(true);
        if(pread(fd,after.data(),after.size(),0)!=ssize_t(after.size()) || before!=after) return 4;
    }
    const auto pre=io->stats();
    auto r=m->truncateReleasedTail();
    const auto post=io->stats();
    std::cout<<"before trim writes "<<pre.write_bytes<<" calls "<<pre.write_calls
        <<" trim writes "<<post.write_bytes-pre.write_bytes<<" calls "<<post.write_calls-pre.write_calls
        <<" trim syncs "<<post.sync_calls-pre.sync_calls<<" reserved "<<post.reserved_bytes
        <<" us "<<std::chrono::duration_cast<std::chrono::microseconds>(Clock::now()-start).count()<<std::endl;
    std::cout<<"status "<<int(r.status)<<" old "<<r.old_file_bytes<<" new "<<r.new_file_bytes
        <<" slots "<<r.reclaimed_slots<<" cap 22020096"<<std::endl;
    return r.status==RelocatableTailTruncationStatus::VTTS_TRUNCATED && r.reclaimed_slots==1 &&
      r.new_file_bytes==21889024 && fstat(fd,&st)==0 && st.st_size==21889024 ? 0 : 5;
} catch(const std::exception &e) {std::cerr<<e.what()<<std::endl;return 6;}
