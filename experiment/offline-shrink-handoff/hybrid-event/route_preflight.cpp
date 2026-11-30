#include "graph/storage/PwriteHelper.hpp"
#include "graph/storage/relocatable/metadata/RelocatableMetadataStore.hpp"
#include "graph/storage/relocatable/metadata/MetadataWriteBatch.hpp"
#include "graph/storage/relocatable/metadata/MetadataPageFile.hpp"
#include "graph/storage/relocatable/metadata/MetadataPageRouteDirectory.hpp"
#include <bit>
#include <filesystem>
#include <iostream>
#include <limits>
#include <set>
using namespace graph::storage;
namespace {
void need(bool b,const char *s){if(!b)throw std::runtime_error(s);}
struct File { int fd;~File(){if(fd>=0)::close(fd);} };
uint64_t bucket(MetadataPageId id){return (id.value()-1)/RSS_METADATA_PAGE_ROUTE_LEAF_MAX_ENTRIES;}
class ProjectedClaims final:public MetadataPageAllocator {
 std::vector<std::pair<PhysicalSlotId,uint8_t>> free_;
 size_t used_=0;
 uint64_t eof_;
public:
 ProjectedClaims(const std::shared_ptr<StorageIO> &io, MetadataPagePoolAllocator &initial, const Superblock &s)
     :eof_(io->fileSize()) {
  const auto tail=(eof_-s.data_region_offset)/RSS_SEGMENT_SIZE;
  for(auto slot:initial.poolSlots()){
   if(slot.value()>=tail || initial.isEmergencyReserveSlot(slot))continue;
   const auto h=initial.poolHeader(slot);
   if(h.flags&MPPF_EMERGENCY_RESERVE_ORIGIN)continue;
   auto free=RSS_METADATA_PAGE_POOL_VALID_FRAME_MASK & ~h.allocated_frames;
   while(free && free_.size()<32){
    const auto bit=std::countr_zero(free);
    free_.emplace_back(slot,bit+RSS_PAGE_POOL_FIRST_DATA_FRAME);
    free&=free-1;
   }
  }
 }
 MetadataPageId allocateMetadataPageId() override {
  throw std::logic_error("forecast may not claim real metadata IDs");
 }
 MetadataPageAllocation allocatePage(Generation g,LogSequenceNumber,std::span<const PhysicalSlotId> exclusions) override {
  need(used_<free_.size(),"projected budget exhausted");
  const auto [slot,frame]=free_.at(used_++);
  need(std::ranges::find(exclusions,slot)==exclusions.end(),"projected frame in excluded slot");
  return {{slot,frame,g},{}};
 }
 void abandonPage(PhysicalPageRef) noexcept override {}
 uint64_t physicalFileSize() const override{return eof_;}
};
}

int main(int argc,char **argv) try {
 need(argc==4,"usage: forecast|materialize FILE same|split|repeat|grow|empty");
 const std::string_view kind(argv[1]), geometry(argv[3]);
 const bool write=kind=="materialize";
 need(write || kind=="forecast","unknown kind");
 need(!write || std::filesystem::hard_link_count(argv[2])==1,"materialization on detached clone only");
 File f{::open(argv[2],(write?O_RDWR:O_RDONLY)|O_CLOEXEC)};
 need(f.fd>=0,"open");
 auto io=std::make_shared<StorageIO>(nullptr,write?f.fd:INVALID_FILE_HANDLE,f.fd,
   write?StorageIOAccessMode::SIOAM_READ_WRITE:StorageIOAccessMode::SIOAM_READ_ONLY);
 SuperblockFile boot(io);
 const auto sb=boot.recover();
 need(sb.usesPageDirectoryBootstrap(),"requires routed metadata");
 MetadataPageFile pages(io,sb);
 const auto header=pages.readPageDirectoryBootstrap(sb.page_directory_root);
 const auto routeRoot=pages.readMetadataRadix(header.metadata_page_directory_root);
 MetadataPageRouteDirectory routes(pages);
 std::vector<MetadataPageId> intents;
 if (geometry.starts_with("ids=")) {
  need(!write,"captured stable routes are forecast only");
  auto remain=geometry.substr(4);
  while(!remain.empty()){
   const auto comma=remain.find(',');
   const auto id=std::stoull(std::string(remain.substr(0,comma)));
   intents.emplace_back(id);
   need(intents.size()<=32,"route intent budget");
   if(comma==std::string_view::npos)break;
   remain=remain.substr(comma+1);
  }
 } else if (geometry!="empty" && geometry!="grow"){
  // Setup selector only: production preflight gets these IDs from its upstream mutation plan.
  const auto candidates=routes.collectRoutesFromRouteBranch(sb,header.metadata_page_directory_root);
  std::set<uint64_t> rootIds;
  for(auto id:header.metadata_directory_roots)rootIds.emplace(id.value());
  MetadataPageId first,second,another;
  for(size_t i=1;i<candidates.size() && !first.isValid();++i){
   const auto a=candidates[i-1].page_id,b=candidates[i].page_id;
   if(bucket(a)==bucket(b) && !rootIds.contains(a.value()) && !rootIds.contains(b.value())){
    first=a;second=b;
   }
  }
  need(first.isValid() && second.isValid(),"same-leaf IDs unavailable");
  for(const auto &x:candidates)if(bucket(x.page_id)!=bucket(first) && !rootIds.contains(x.page_id.value())){
   another=x.page_id;break;
  }
  need(another.isValid(),"second leaf unavailable");
  intents.push_back(first);
  if(geometry=="same")intents.push_back(second);
  else if(geometry=="split")intents.push_back(another);
  else if(geometry=="repeat")intents.push_back(first);
  else throw std::runtime_error("invalid geometry");
 }else if(geometry=="grow"){
  uint64_t boundary=RSS_METADATA_PAGE_ROUTE_LEAF_MAX_ENTRIES;
  for(unsigned i=0;i<=routeRoot.level;++i){
   need(boundary<(std::numeric_limits<uint64_t>::max)()/RSS_CATALOG_RADIX_FANOUT,"cannot grow");
   boundary*=RSS_CATALOG_RADIX_FANOUT;
  }
  intents.emplace_back(boundary+1);
 }
 MetadataPagePoolAllocator physical(io,sb,MetadataPagePoolOpenMode::CPOM_ROOT_DISCOVER_ONLY);
 ProjectedClaims projected(io,physical,sb);
 auto &pool=write?static_cast<MetadataPageAllocator&>(physical):static_cast<MetadataPageAllocator&>(projected);
 const auto lsn=LogSequenceNumber(sb.checkpoint_lsn.value()+1);
 size_t counted=0, gross=0, distinct=0, materialized=0;
 uint64_t countBytes=0,countReads=0, setupBytes=0;
 {
  MetadataWriteBatch batch(pool,sb,lsn);
  for(auto id:intents){
   const auto target=batch.allocatePage();
   batch.registerMetadataPageRoute(id,target);
  }
  gross=batch.allocatedPageCount();
  distinct=batch.metadataPageRoutes().size();
  const auto before=io->stats();
  setupBytes=before.read_bytes;
  counted=routes.nextBootstrapFrameCount(batch);
  const auto after=io->stats();
  countBytes=after.read_bytes-before.read_bytes;
  countReads=after.read_calls-before.read_calls;
  need(after.write_bytes==before.write_bytes,"count wrote");
  if(write){
   batch.reserveMetadataFrames(counted);
   const auto staged=routes.publishNextBootstrap(batch);
   need(staged.isValid(),"invalid private bootstrap");
   materialized=batch.allocatedPageCount()-gross;
   need(materialized==counted,"route count did not match actual claims");
   // These logical target IDs are test inputs only. Do not call batch.publish().
  }
 }
 need(boot.recover()==sb,"must not publish a generation");
 if(!write)need(io->stats().write_calls==0 && io->stats().sync_calls==0,"read-only forecast wrote");
 std::cout<<"route "<<geometry<<" level "<<routeRoot.level<<" gross "<<gross<<" distinct "<<distinct
          <<" final "<<counted<<" materialized "<<materialized
          <<" count_reads "<<countReads<<" count_bytes "<<countBytes<<" setup_bytes "<<setupBytes<<" source_gen "<<sb.generation.value()<<"\n";
} catch(const std::exception &e){std::cerr<<e.what()<<'\n';return 1;}
