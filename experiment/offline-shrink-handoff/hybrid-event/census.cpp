#include "graph/storage/PwriteHelper.hpp"
#include "graph/storage/relocatable/allocation/SharedPagePoolAllocator.hpp"
#include "graph/storage/relocatable/property/HybridPropertyFieldPageStore.hpp"
#include "graph/storage/relocatable/maintenance/RelocatableIntegrityScanner.hpp"
#include <iostream>
#include <bit>
#include <map>
#include <stdexcept>
#include <string_view>
using namespace graph::storage;
void need(bool yes,const char *what){if(!yes)throw std::runtime_error(what);}
int census(std::string_view mode,const char *path){
 const bool older=mode=="force-older";
 auto fd=older?portable_open_rw(path) : ::open(path,O_RDONLY);
 need(fd!=INVALID_FILE_HANDLE,"open");
 struct Close{file_handle_t fd;~Close(){portable_close_rw(fd);}}close{fd};
 auto io=std::make_shared<StorageIO>(nullptr,older?fd:INVALID_FILE_HANDLE,fd,
        older?StorageIOAccessMode::SIOAM_READ_WRITE:StorageIOAccessMode::SIOAM_READ_ONLY);
 SuperblockFile boot(io);
 const auto bk=boot.recover();
 if(older){
  for(uint8_t slot=0;slot<2;++slot){
   const auto s=SuperblockCodec::decode(boot.readSlot(slot));
   if(s==bk){const std::byte zero{};io->writeAt(slot*RSS_PAGE_SIZE,&zero,1);break;}
  }
  io->sync();
  need(boot.recover().generation.value()+1==bk.generation.value(),"not predecessor");
  return 0;
 }
 if(mode=="both-frames"){
   // A conservative early gate on untouched bytes: never opens with write permission.
   try {
    std::array<Superblock,2> roots{SuperblockCodec::decode(boot.readSlot(0)),SuperblockCodec::decode(boot.readSlot(1))};
    if(roots[0].generation>roots[1].generation)std::swap(roots[0],roots[1]);
    need(roots[0].database_id==roots[1].database_id && roots[0].data_region_offset==roots[1].data_region_offset,
         "foreign/forked A/B geometry");
    need(roots[0].generation.value()+1==roots[1].generation.value() && roots[1]==bk,"non-adjacent A/B metadata roots");
    for(const auto &root:roots){
     need((root.flags&RSS_SUPERBLOCK_FLAG_SCAN_COMPLETE)!=0,"not two SCAN_COMPLETE roots");
     MetadataPagePoolAllocator pool(io,root,MetadataPagePoolOpenMode::CPOM_ROOT_DISCOVER_ONLY);
     pool.validateReachability(root);
    }
   }catch(const std::exception &e){
    need(io->stats().write_bytes==0,"early gate wrote");
    std::cout<<"UNKNOWN: "<<e.what()<<" (writes 0)\n";
    return 2;
   }
   need(io->stats().write_bytes==0,"early gate wrote");
   std::cout<<"both metadata roots accounted for; still not capacity admission (writes 0)\n";
   return 0;
 }
 if(mode=="recovery-extents"){
  const auto length=io->fileSize();
  std::vector<uint64_t> outside;
  for(uint8_t slot=0;slot<2;++slot){
   const auto root=SuperblockCodec::decode(boot.readSlot(slot));
   need(length>=root.data_region_offset && (length-root.data_region_offset)%RSS_SEGMENT_SIZE==0,"bad EOF");
   const uint64_t slots=(length-root.data_region_offset)/RSS_SEGMENT_SIZE;
   MetadataPagePoolAllocator pool(io,root,MetadataPagePoolOpenMode::CPOM_ROOT_DISCOVER_ONLY);
   pool.validateReachability(root);
   MetadataPageFile pages(io,root);
   CatalogTree catalog(pages,pool);
   LocationDirectory loc(pages,pool);
   AllocatorDirectory alloc(pages,pool);
   const auto check=[&](std::string_view why,PhysicalSlotId id){
    if(id.value()<=slots)return;
    const bool owned=alloc.isAllocated(root,id);
    std::cout<<"OUTSIDE_EOF root "<<root.generation.value()<<" "<<why<<" slot "<<id.value()
             <<" owned "<<owned<<'\n';
    outside.push_back(id.value());
   };
   for(auto physical:pool.poolSlots())check("metadata-pool",physical);
   catalog.visit(root,[&](const CatalogEntry &e){
    if(e.state==SegmentState::SGS_SEALED || e.state==SegmentState::SGS_RETIRED)check("catalog",e.physical_slot);
   });
   loc.visitRetireQueue(root,[&](const RetireQueueEntry &e){check("retire-queue",e.physical_slot);});
   std::cout<<"CHECKED generation "<<root.generation.value()<<" slots "<<slots<<" eof "<<length<<'\n';
  }
  need(io->stats().write_bytes==0,"recovery audit wrote");
  return outside.empty()?0:4;
 }
 if(mode=="frames-only"){
   // One-root check, no reconciliation, no mutating opener or write fd.
   MetadataPagePoolAllocator pool(io,bk,MetadataPagePoolOpenMode::CPOM_ROOT_DISCOVER_ONLY);
   pool.validateReachability(bk);
   need(io->stats().write_bytes==0,"diagnostic wrote");
   const auto stats=pool.stats();
   std::cout<<"metadata frames available at generation "<<bk.generation.value()
            <<" pools "<<stats.pools<<" allocated "<<stats.allocated_pages<<" free "<<stats.free_pages<<"\n";
   return 0;
 }
 auto md=RelocatableMetadataStore::openReadOnly(io);
 if(mode=="integrity"){
   const auto r=RelocatableIntegrityScanner(io,*md).scan();
   need(r.generation==bk.generation && io->stats().write_bytes==0,"integrity root/writes");
   std::cout<<"integrity generation="<<r.generation.value()<<" retired="<<r.queued_retired_slots<<" routes="<<r.page_locations<<"\n";
   return 0;
 }
 auto snap=md->openSnapshot();
 need(snap.superblock()==bk,"selected snapshot mismatch");
 need((bk.flags & RSS_SUPERBLOCK_FLAG_SCAN_COMPLETE)!=0,"not SCAN_COMPLETE");
 if (mode=="early-placement" || mode=="early-placement-slot3"){
  const uint64_t length=io->fileSize();
  need(length>bk.data_region_offset && (length-bk.data_region_offset)%RSS_SEGMENT_SIZE==0,
       "unexpected file geometry");
  const auto tail=PhysicalSlotId((length-bk.data_region_offset)/RSS_SEGMENT_SIZE);
  const auto last=mode.ends_with("slot3")?PhysicalSlotId(3):PhysicalSlotId(tail.value()-1);
  CatalogEntry source;
  bool duplicates=false;
  md->visitCatalogEntries(snap,[&](const CatalogEntry &e){
   if(e.physical_slot!=tail||e.state!=SegmentState::SGS_SEALED||
      e.kind!=SegmentKind::SGK_PROPERTY_PAGE_POOL)return;
   duplicates=source.segment_id.isValid();
   source=e;
  });
  need(!duplicates && source.segment_id.isValid() && md->isPhysicalSlotAllocated(snap,tail),
       "not single allocated PROPERTY tail");
  struct Pool { CatalogEntry entry; uint32_t mask=0; };
  std::map<uint64_t,Pool> target;
  md->visitCatalogEntries(snap,[&](const CatalogEntry &e){
   if(e.physical_slot<PhysicalSlotId(3)||e.physical_slot>last || e.owner_id!=source.owner_id ||
      e.state!=SegmentState::SGS_SEALED || e.kind!=SegmentKind::SGK_PROPERTY_PAGE_POOL ||
      !md->isPhysicalSlotAllocated(snap,e.physical_slot))return;
   need(target.size()<512,"pool cap");
   need(target.try_emplace(e.segment_id.value(),Pool{e}).second,"duplicate catalog segment");
  });
  uint32_t from=0;
  size_t visits=0;
  bool firstAuthenticated=false;
  const bool complete=md->visitPageLocationsUntil(snap,[&](const PageLocation &loc){
   if(++visits>131072)return false;
   const bool isSource=loc.segment_id==source.segment_id;
   auto x=target.find(loc.segment_id.value());
   if(!isSource && x==target.end())return true;
   const auto &e=isSource?source:x->second.entry;
   need(loc.page_index>0 && loc.page_index<=RSS_PAGE_POOL_DATA_FRAME_COUNT &&
        e.generation==loc.generation,"bad route");
   auto &mask=isSource?from:x->second.mask;
   const uint32_t bit=1U<<(loc.page_index-1);
   need(!(mask&bit),"duplicate frame");
   mask|=bit;
   if(isSource && target.empty()){
    // One authenticated routed source frame makes a completely empty destination range insufficient.
    HybridPropertyFieldPageStore fieldReader(io,*md);
    (void)fieldReader.read(snap,loc.page_id);
    firstAuthenticated=true;
    return false;
   }
   return true;
  });
  need(complete || (firstAuthenticated && target.empty()),"route cap");
  std::array<unsigned,3> best{};
  for(const auto &[id,pool]:target){
   unsigned cap=RSS_PAGE_POOL_DATA_FRAME_COUNT-std::popcount(pool.mask);
   for(auto &chosen:best)if(cap>chosen)std::swap(cap,chosen);
  }
  const auto needCount=std::popcount(from);
  const auto upper=best[0]+best[1]+best[2];
  const auto status=needCount && upper<static_cast<unsigned>(needCount)?"REJECT_PLACEMENT":"UNKNOWN";
  // Positive capacity is not permission: owner compatibility, previous roots,
  // metadata COW allocation, fallback paths and durable exclusion remain unchecked.
  const auto stat=io->stats();
  need(stat.write_calls==0 && stat.sync_calls==0,"placement preflight mutated source");
  std::cout<<status<<" required="<<needCount<<" optimistic="<<upper<<" required_is_lower_bound="<<firstAuthenticated<<" candidates="<<target.size()
    <<" routes="<<visits<<" bytes="<<stat.read_bytes<<" reads="<<stat.read_calls<<'\n';
  return 0;
 }
 struct State { CatalogEntry entry; uint32_t mask=0; size_t typed=0, row=0; };
 std::map<uint64_t,State> properties;
 uint64_t highest=0;
 md->visitCatalogEntries(snap,[&](const CatalogEntry &entry){
  if(entry.state!=SegmentState::SGS_SEALED && entry.state!=SegmentState::SGS_RETIRED)return;
  highest=std::max(highest,entry.physical_slot.value());
  if(entry.state==SegmentState::SGS_SEALED && entry.kind==SegmentKind::SGK_PROPERTY_PAGE_POOL)
    properties.emplace(entry.segment_id.value(),State{entry});
 });
 SharedPagePoolAllocator reader(io,*md,SharedPagePoolOpenMode::SPPOM_READ_ONLY);
 HybridPropertyFieldPageStore fieldReader(io,*md);
 size_t count=0;
 need(md->visitPageLocationsUntil(snap,[&](const PageLocation &loc){
  if(++count>250000)return false;
  auto found=properties.find(loc.segment_id.value());
  if(found==properties.end())return true;
  auto &state=found->second;
  need(loc.page_index>=1 && loc.page_index<=31 && loc.generation==state.entry.generation,"invalid route frame");
  const auto bit=1u<<(loc.page_index-1);
  need((state.mask&bit)==0,"physical frame alias");
  // Native typed owner/header and exact payload read; not structural verification of all graph values.
  try{
   const auto off=bk.data_region_offset+(state.entry.physical_slot.value()-1)*RSS_SEGMENT_SIZE+loc.page_index*RSS_PAGE_SIZE;
   std::array<std::byte,RSS_PAGE_OWNER_HEADER_BYTES> hdr{};
   need(io->readAtSequential(off,hdr.data(),hdr.size())==hdr.size(),"owner header short");
   const auto owner=PageOwnerHeaderCodec::decode(hdr);
   need(owner.page_id==loc.page_id && owner.generation==loc.generation && owner.owner_id==state.entry.owner_id,"physical owner mismatch");
   if(owner.kind==PageOwnerKind::POK_HYBRID_PROPERTY){
    (void)fieldReader.read(snap,loc.page_id); ++state.typed;
   }else {
    need(owner.kind==PageOwnerKind::POK_PROPERTY,"non-property owner");
    const auto contents=reader.read(snap,loc.page_id);
    need(contents.location==loc,"route mismatch");
    ++state.row;
   }
  }catch(const std::exception &e){
   std::cerr<<"property error pool "<<state.entry.physical_slot.value()<<" frame "<<unsigned(loc.page_index)<<" "<<e.what()<<'\n';
   throw;
  }
  state.mask|=bit;
  return true;
 }),"route census exceeded scope");
 const uint64_t slots=(io->fileSize()-bk.data_region_offset)/RSS_SEGMENT_SIZE;
 uint64_t highestAllocated=slots;
 while(highestAllocated && !md->isPhysicalSlotAllocated(snap,PhysicalSlotId(highestAllocated)))--highestAllocated;
 std::cout<<"gen="<<bk.generation.value()<<" bytes="<<io->fileSize()<<" route_count="<<count<<" highest_catalog="<<highest
          <<" highest_allocated="<<highestAllocated<<" writes="<<io->stats().write_bytes<<'\n';
 for(const auto &[id,p]:properties)
  std::cout<<p.entry.physical_slot.value()<<" "<<id<<" "<<p.entry.generation.value()<<" "<<p.entry.owner_id
    <<" "<<p.mask<<" "<<p.typed<<" "<<p.row<<"\n";
 return 0;
}
int main(int argc,char **argv){try{need(argc==3,"usage");return census(argv[1],argv[2]);}catch(const std::exception &e){std::cerr<<e.what()<<'\n';return 1;}}
