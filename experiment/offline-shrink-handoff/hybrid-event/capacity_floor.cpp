#include "graph/storage/PwriteHelper.hpp"
#include "graph/storage/relocatable/metadata/RelocatableMetadataStore.hpp"
#include <bit>
#include <iostream>
#include <optional>
#include <set>
#include <vector>
using namespace graph::storage;
namespace {
void need(bool b,const char *e){if(!b)throw std::runtime_error(e);}
struct Close { int fd; ~Close(){::close(fd);} };
struct Inventory {
 PhysicalSlotId slot;
 unsigned free;
};
std::optional<std::vector<PhysicalSlotId>> subset(const std::vector<Inventory> &pools,unsigned goal){
 std::vector<std::optional<std::vector<PhysicalSlotId>>> solutions(goal+1);
 solutions[0].emplace();
 for(const auto &[slot,free]:pools){
  if(free==0 || free>goal) continue;
  for(unsigned n=goal; n>=free; --n)if(!solutions[n] && solutions[n-free]){
   solutions[n]=solutions[n-free]; solutions[n]->push_back(slot);
  }
 }
 return solutions[goal];
}
}

int main(int argc,char **argv) try{
 need(argc==3,"usage: FILE observed_gross_frame_claims");
 const unsigned request=std::stoul(argv[2]);
 need(request>1 && request<65,"bounded input");
 Close file{::open(argv[1],O_RDONLY|O_CLOEXEC)};
 need(file.fd>=0,"open source");
 auto io=std::make_shared<StorageIO>(nullptr,INVALID_FILE_HANDLE,file.fd,StorageIOAccessMode::SIOAM_READ_ONLY);
 SuperblockFile boot(io);
 std::array<Superblock,2> roots{SuperblockCodec::decode(boot.readSlot(0)),SuperblockCodec::decode(boot.readSlot(1))};
 if(roots[0].generation>roots[1].generation)std::swap(roots[0],roots[1]);
 const auto &a=roots[0], &b=roots[1];
 need(a.generation.value()+1==b.generation.value() && a.database_id==b.database_id &&
      a.data_region_offset==b.data_region_offset && boot.recover()==b,"invalid paired roots");
 const auto eof=io->fileSize();
 need(eof>b.data_region_offset && (eof-b.data_region_offset)%RSS_SEGMENT_SIZE==0,"unexpected geometry");
 const PhysicalSlotId tail((eof-b.data_region_offset)/RSS_SEGMENT_SIZE);
 MetadataPagePoolAllocator old(io,a,MetadataPagePoolOpenMode::CPOM_ROOT_DISCOVER_ONLY);
 MetadataPagePoolAllocator now(io,b,MetadataPagePoolOpenMode::CPOM_ROOT_DISCOVER_ONLY);
 old.validateReachability(a);now.validateReachability(b);
 const auto slots=now.poolSlots();
 need(slots.size()<1024,"bounded registry");
 std::vector<Inventory> inventory;
 unsigned total=0;
 for(auto slot:slots){
  if(slot>=tail || !old.isMetadataPoolSlot(slot) ||
     slot==a.metadata_emergency_reserve.physical_slot || slot==b.metadata_emergency_reserve.physical_slot)continue;
  const auto x=old.poolHeader(slot), y=now.poolHeader(slot);
  if (x.segment_id!=y.segment_id || x.generation!=y.generation || x.allocated_frames!=y.allocated_frames) continue;
  if ((x.flags|y.flags)&MPPF_EMERGENCY_RESERVE_ORIGIN) continue;
  const auto free=RSS_PAGE_POOL_DATA_FRAME_COUNT-static_cast<unsigned>(std::popcount(x.allocated_frames|y.allocated_frames));
  inventory.push_back({slot,free}); total+=free;
 }
 std::cout<<"RAW_BOTH_ROOTS "<<inventory.size()<<" eligible pools "<<total
          <<" existing frames, advertised current "<<now.allocatableFreePages()<<'\n';
 auto probe=[&](std::string_view label,const std::vector<PhysicalSlotId> &allowed,unsigned needed,bool shouldPass){
  std::vector<PhysicalSlotId> excluded;
  for(auto slot:slots)if(std::ranges::find(allowed,slot)==allowed.end())excluded.push_back(slot);
  bool passed=false;
  try{
   now.reserveMetadataFrames(needed,excluded,{},nullptr);
   passed=true;
  }catch(const FormatException &e){
   need(e.error()==FormatError::FERR_INVALID_STATE,"unexpected reservation failure");
  }
  if(passed)now.releaseMetadataFrames();
  need(passed==shouldPass,"reservation mismatch");
  std::cout<<label<<" need "<<needed<<" permitted pools "<<allowed.size()<<" -> "<<(passed?"RESERVED_IN_MEMORY":"REJECTED")<<'\n';
 };

 const auto at=subset(inventory,request), below=subset(inventory,request-1);
 need(at && below,"exact-capacity subset not found");
 probe("AT_CAPACITY",*at,request,true);
 probe("ONE_BELOW",*below,request,false);
 // Even if requested explicitly, the current emergency reserve isn't ordinary headroom.
 const auto emergency=b.metadata_emergency_reserve.physical_slot;
 need(emergency.isValid() && now.isMetadataPoolSlot(emergency),"reserve absent");
 const auto freeEmergency=RSS_PAGE_POOL_DATA_FRAME_COUNT-std::popcount(now.poolHeader(emergency).allocated_frames);
 need(freeEmergency>0,"reserve test needs spare room");
 probe("EMERGENCY_ONLY",{emergency},1,false);

 auto md=RelocatableMetadataStore::openReadOnly(io);
 auto pin=md->openSnapshot();
 PhysicalSlotId virgin;
 for(uint64_t i=3;i<tail.value();++i)
  if(!md->isPhysicalSlotAllocated(pin,PhysicalSlotId(i)) && !now.isMetadataPoolSlot(PhysicalSlotId(i))){
   virgin=PhysicalSlotId(i);break;
  }
 if(virgin.isValid())probe("NONPOOL_FREE_SLOT_ONLY",{virgin},1,false);
 else std::cout<<"NONPOOL_FREE_SLOT_ONLY no matching slot in fixture\n";

 const auto st=io->stats();
 need(st.write_calls==0 && st.sync_calls==0 && io->fileSize()==eof && boot.recover()==b,"mutated source");
 std::cout<<"READS "<<st.read_bytes<<" "<<st.read_calls<<"; zero writes/syncs; no operation admitted\n";
} catch(const std::exception &e){std::cerr<<e.what()<<'\n';return 1;}
