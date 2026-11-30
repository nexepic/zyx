#include "graph/storage/PwriteHelper.hpp"
#include "graph/query/execution/MaterializedByteBudget.hpp"
#include "graph/storage/relocatable/metadata/MetadataWriteBatch.hpp"
#include "graph/storage/relocatable/metadata/MetadataPageRouteDirectory.hpp"
#include "graph/storage/relocatable/metadata/CatalogRetireQueueReclaimer.hpp"
#include "graph/storage/relocatable/property/HybridPropertyFieldPageStore.hpp"
#include "graph/storage/relocatable/allocation/SharedPagePoolAllocator.hpp"
#include <set>
#include "graph/storage/relocatable/metadata/RelocatableMetadataStore.hpp"
#include "graph/storage/relocatable/allocation/PhysicalSegmentAllocator.hpp"
#include <sys/mman.h>
#include <sys/stat.h>
#include <filesystem>
#include <iostream>
#include <map>
#include <vector>
#include <stdexcept>
#include <cstring>
#include <csignal>
#include <bit>
#include <optional>

using namespace graph::storage;
namespace graph::storage {
extern bool testRetainPreviousMetadata;
extern uint64_t isolatedTailHold;
class SharedPagePoolAllocatorTestAccess {
public:
 static SharedPagePoolHeader header(const SharedPagePoolAllocator &p,const CatalogEntry &entry){
  return p.readPoolHeader(entry);
 }
 static PageOwnerHeader owner(const SharedPagePoolAllocator &p,const CatalogEntry &entry,uint8_t frame){
  return p.readPageOwner(entry,frame);
 }
};
class HybridPropertyNativeWriteTestAccess {
public:
 static void forecastMove(const std::shared_ptr<StorageIO> &io,size_t limit,
                          std::span<const uint64_t> nominations,bool compose);
 static void alignWithoutIds(RelocatableMetadataStore &m,PhysicalSlotId tail,BootstrapPublishFailpoint fault){
  auto writer=m.beginWrite(true);
  const auto current=m.bootstrap_.recover();
  MetadataWriteBatch batch(m.metadata_page_pool_,current,LogSequenceNumber(current.checkpoint_lsn.value()+1));
  batch.reserveDataSlot(tail);
  MetadataPageRouteDirectory routes(m.pages_);
  batch.reserveMetadataFrames(1);
  const auto header=routes.publishIdentityOnlyBootstrap(batch);
  auto expected=current;
  expected.generation=batch.generation();
  expected.checkpoint_lsn=batch.checkpointLsn();
  expected.page_directory_root=header;
  if(batch.candidate()!=expected || batch.allocatedPageCount()!=1 || batch.createdPoolCount()!=0)
   throw std::runtime_error("identity-only alignment changed other fields or allocated extra frames");
  m.publishTrackedBatch(batch,fault);
  m.synchronized_source_=batch.candidate();
  m.pages_.rebindSuperblock(batch.candidate());
  m.snapshots_.reclaimAfterPublication(writer,m.metadata_page_pool_,batch.candidate(),false);
  m.native_safe_io_epoch_=m.io_->dataMutationEpoch();
 }
};
}
#ifdef ZYX_LAB_CAPACITY_RUN
namespace graph::storage {
 extern thread_local std::optional<uint64_t> labReadonlyMaximumMetadataId;
 bool labPoolCapacityRestricted=false;
 std::map<uint64_t,uint32_t> labOnlyInitiallyFree;
 uint64_t labFrameCreditsLeft=0;
}
#endif
void need(bool b,const char *s){if(!b)throw std::runtime_error(s);}
extern "C" ssize_t __real_pread(int,void*,size_t,off_t);
extern "C" ssize_t __real_pwrite(int,const void*,size_t,off_t);
extern "C" int __real_ftruncate(int,off_t);
extern "C" int __real_fsync(int);
extern "C" int __real_fdatasync(int);

namespace {
struct File {
 int fd;
 ~File(){if(fd>=0) ::close(fd);}
};
off_t size(int f){struct stat st{};need(!::fstat(f,&st),"fstat");return st.st_size;}
constexpr off_t maxOverlay=2*1024*1024;
struct State {
 int readFd=-1, target=-1;
 int nativeBlockedFd=-1;
 bool composedFits=false;
 off_t originalEnd=0, sourceEnd=0, peak=0, highUnique=0, faultBase=0;
 bool fault=false, failed=false, reachedBound=false, armed=false;
 std::map<off_t,off_t> dirty;
 uint64_t readSource=0, readOverlay=0, dataRegion=0;
 bool account=false, metadataPlan=false;
 std::string_view trimFault;
 bool trimWindow=false, truncated=false, trimInjected=false;
 unsigned trimOsSyncAttempts=0;
 std::string_view rootFaultStage, rootPhase;
 bool rootWriteComplete=false, rootFaultInjected=false, rootRetry=false, rootPersistent=false, rootStopOnly=false;
 const char *priorBlockCapture=nullptr;
 uint64_t originalGeneration=0;
 unsigned rootRetryAttempts=0;
 std::set<uint64_t> planLocations;
 uint64_t allocated=0, freed=0, poolsAdded=0, metadataWritePages=0;
 std::optional<MetadataPagePoolHeader> readPrevious(off_t base);
 std::map<uint64_t,uint32_t> initiallyUnavailable;
 uint64_t initiallyOccupiedClaims=0, outsideInitialPools=0, ordinaryInitialCapacity=0;
 void inventory(const std::shared_ptr<StorageIO> &io);
 void merge(off_t lo,off_t hi){
  auto p=dirty.lower_bound(lo);
  if(p!=dirty.begin() && std::prev(p)->second >= lo)--p;
  while(p!=dirty.end() && p->first<=hi){
   lo=std::min(lo,p->first);hi=std::max(hi,p->second);p=dirty.erase(p);
  }
  dirty.emplace(lo,hi);
 }
 off_t total() const { off_t n=0;for(auto [lo,hi]:dirty)n+=hi-lo;return n; }
 void clipped(off_t end){
  auto p=dirty.lower_bound(end);
  if(p!=dirty.begin() && std::prev(p)->second>end) std::prev(p)->second=end;
  dirty.erase(p,dirty.end());
  sourceEnd=std::min(sourceEnd,end);
 }
 void event(const char *type,off_t offset,size_t request,ssize_t got){
  int cause=errno;
  const auto eof=size(target);
  peak=std::max(peak,eof);
  std::cout<<"IO "<<type<<" "<<offset<<" "<<request<<" "<<got<<" "<<eof<<" "<<(got<0?cause:0)<<"\n";
  errno=cause;
 }
} state;
}

extern "C" ssize_t __wrap_pread(int fd,void *out,size_t n,off_t pos){
 if(!state.armed || state.readFd<0 || fd!=state.target)
  return __real_pread(fd,out,n,pos);
 const auto eof=size(fd);
 if(pos<0){errno=EINVAL;return -1;}
 if(pos>=eof || !n)return 0;
 const auto end=pos+std::min<off_t>(eof-pos,n);
 auto *buf=static_cast<char*>(out);
 const auto base=std::max<off_t>(0,std::min(end,state.sourceEnd)-pos);
 if(base){
  const auto got=__real_pread(state.readFd,buf,base,pos);
  if(got!=base){errno=EIO;return -1;}
  state.readSource+=base;
 }
 std::memset(buf+base,0,end-pos-base);
 auto p=state.dirty.lower_bound(pos);
 if(p!=state.dirty.begin() && std::prev(p)->second>pos)--p;
 for(;p!=state.dirty.end() && p->first<end;++p){
  const auto lo=std::max(pos,p->first),hi=std::min(end,p->second);
  if(lo>=hi)continue;
  const auto got=__real_pread(fd,buf+lo-pos,hi-lo,lo);
  if(got!=hi-lo){errno=EIO;return -1;}
  state.readOverlay+=hi-lo;
 }
 return end-pos;
}
static std::optional<MetadataPagePoolHeader> decodeControl(std::span<const std::byte> bytes){
 if(bytes.size() != RSS_METADATA_PAGE_POOL_HEADER_BYTES ||
    LittleEndianCodec::readU32(bytes,0)!=RSS_METADATA_PAGE_POOL_MAGIC)return {};
 return MetadataPagePoolHeaderCodec::decode(bytes);
}

std::optional<MetadataPagePoolHeader> State::readPrevious(off_t base){
 const auto saveSource=readSource, saveOverlay=readOverlay;
 std::array<std::byte,RSS_PAGE_SIZE> prior{};
 const auto r=__wrap_pread(target,prior.data(),prior.size(),base);
 readSource=saveSource;readOverlay=saveOverlay;
 if(r!=static_cast<ssize_t>(prior.size()))return {};
 auto pa=decodeControl(std::span(prior).subspan(RSS_ENVELOPE_BYTES,RSS_METADATA_PAGE_POOL_HEADER_BYTES));
 auto pb=decodeControl(std::span(prior).subspan(RSS_ENVELOPE_BYTES+RSS_METADATA_PAGE_POOL_HEADER_BYTES,
                                              RSS_METADATA_PAGE_POOL_HEADER_BYTES));
 if(!pa || (pb && pb->control_sequence>pa->control_sequence))return pb;
 return pa;
}

void State::inventory(const std::shared_ptr<StorageIO> &io){
 SuperblockFile boot(io);
 std::array<Superblock,2> roots{SuperblockCodec::decode(boot.readSlot(0)),SuperblockCodec::decode(boot.readSlot(1))};
 if(roots[0].generation>roots[1].generation)std::swap(roots[0],roots[1]);
 const auto &a=roots[0],&b=roots[1];
 need(a.generation.value()+1==b.generation.value() && a.database_id==b.database_id &&
      a.data_region_offset==b.data_region_offset,"inventory paired roots");
 const auto eof=io->fileSize();const auto tail=(eof-b.data_region_offset)/RSS_SEGMENT_SIZE;
 MetadataPagePoolAllocator old(io,a,MetadataPagePoolOpenMode::CPOM_ROOT_DISCOVER_ONLY);
 MetadataPagePoolAllocator now(io,b,MetadataPagePoolOpenMode::CPOM_ROOT_DISCOVER_ONLY);
 old.validateReachability(a);now.validateReachability(b);
 for(auto slot:now.poolSlots()){
  if(slot.value()>=tail || !old.isMetadataPoolSlot(slot) ||
     slot==a.metadata_emergency_reserve.physical_slot || slot==b.metadata_emergency_reserve.physical_slot)continue;
  const auto x=old.poolHeader(slot), y=now.poolHeader(slot);
  if(x.segment_id!=y.segment_id || x.generation!=y.generation || x.allocated_frames!=y.allocated_frames ||
     ((x.flags|y.flags)&MPPF_EMERGENCY_RESERVE_ORIGIN))continue;
  const auto used=x.allocated_frames|y.allocated_frames;
  initiallyUnavailable.emplace(slot.value(), used);
  ordinaryInitialCapacity+=RSS_PAGE_POOL_DATA_FRAME_COUNT-std::popcount(used);
 }
 std::cout<<"INVENTORY ordinary initially free "<<ordinaryInitialCapacity<<" pools "<<initiallyUnavailable.size()<<"\n";
}

static void phase(std::string_view name){
 if(!state.account)return;
 std::cout<<"PHASE "<<name<<" allocated "<<state.allocated<<" freed "<<state.freed
          <<" newpool "<<state.poolsAdded<<" metadata_frame_writes "<<state.metadataWritePages;
 if(!state.initiallyUnavailable.empty())
  std::cout<<" not-in-initial-free "<<state.initiallyOccupiedClaims<<" outside-initial-pools "<<state.outsideInitialPools;
 std::cout<<"\n";
 state.initiallyOccupiedClaims=state.outsideInitialPools=0;
 state.allocated=state.freed=state.poolsAdded=state.metadataWritePages=0;
}

extern "C" ssize_t __wrap_pwrite(int fd,const void *in,size_t n,off_t pos){
 if(fd==state.nativeBlockedFd){errno=EPERM;return -1;}
 if(!state.armed || fd!=state.target)return __real_pwrite(fd,in,n,pos);
 if(state.metadataPlan){
  if(n==0 || n%RSS_PAGE_SIZE || pos<0 || pos%RSS_PAGE_SIZE){
   errno=EPERM;return -1;
  }
  for(size_t i=0;i<n;i+=RSS_PAGE_SIZE)
   if(!state.planLocations.contains(static_cast<uint64_t>(pos)+i)){
    errno=EPERM;return -1;
   }
 }
 if(state.fault && !state.failed && pos==state.faultBase && n==4096 && size(fd)>state.faultBase){
  state.failed=true;errno=ENOSPC;state.event("write",pos,n,-1);return -1;
 }
 if(state.readFd>=0){
  // Conservative limit. Do not treat refusal here as a native ENOSPC prediction.
  if(n>maxOverlay || state.total()>maxOverlay-static_cast<off_t>(n) || state.dirty.size()>=2048){
   state.reachedBound=true;errno=ENOMEM;state.event("write",pos,n,-1);return -1;
  }
 }
 std::optional<MetadataPagePoolHeader> next, prior;
 if(state.account && pos>=static_cast<off_t>(state.dataRegion)){
  const auto rel=(pos-state.dataRegion)%RSS_SEGMENT_SIZE;
  auto bytes=std::span(static_cast<const std::byte*>(in),n);
  const auto base=pos-rel;
  if(n==RSS_METADATA_PAGE_POOL_HEADER_BYTES &&
     (rel==RSS_ENVELOPE_BYTES || rel==RSS_ENVELOPE_BYTES+RSS_METADATA_PAGE_POOL_HEADER_BYTES)){
   next=decodeControl(bytes);
  }else if(n==RSS_PAGE_SIZE && rel==0){
   next=decodeControl(bytes.subspan(RSS_ENVELOPE_BYTES,RSS_METADATA_PAGE_POOL_HEADER_BYTES));
  }else if(n==RSS_PAGE_SIZE && rel%RSS_PAGE_SIZE==0){
   if(state.readPrevious(base)) ++state.metadataWritePages;
  }
  if(next)prior=state.readPrevious(base);
 }
 if(state.priorBlockCapture!=nullptr && state.rootPhase=="align" && !state.rootFaultInjected &&
    n==RSS_PAGE_SIZE && (pos==0 || pos==RSS_PAGE_SIZE)){
  need(state.readFd<0,"capture only supported on a detached dense copy");
  SuperblockPair::SlotBytes previous{};
  need(__real_pread(fd,previous.data(),previous.size(),pos)==static_cast<ssize_t>(previous.size()),
       "read prior block for model");
  const auto old=SuperblockCodec::decode(previous);
  const auto next=SuperblockCodec::decode(std::span(static_cast<const std::byte*>(in),n));
  File capture{::open(state.priorBlockCapture,O_WRONLY|O_CREAT|O_EXCL|O_CLOEXEC,0600)};
  need(capture.fd>=0 &&
       __real_pwrite(capture.fd,previous.data(),previous.size(),0)==static_cast<ssize_t>(previous.size()) &&
       __real_fsync(capture.fd)==0,"could not save simulation-only prior block");
  std::cout<<"MODEL_BLOCK offset "<<pos<<" previous_gen "<<old.generation.value()
           <<" candidate_gen "<<next.generation.value()<<'\n';
 }
 auto r=__real_pwrite(fd,in,n,pos);
 if(r==static_cast<ssize_t>(n) && next){
  const auto previousMask=prior?prior->allocated_frames:0U;
  if(!prior)++state.poolsAdded;
  const auto claims=next->allocated_frames & ~previousMask;
  state.allocated+=std::popcount(claims);
  if(!state.initiallyUnavailable.empty()){
   auto at=state.initiallyUnavailable.find(next->physical_slot.value());
   if(at==state.initiallyUnavailable.end())state.outsideInitialPools+=std::popcount(claims);
   else {
    state.initiallyOccupiedClaims+=std::popcount(at->second & claims);
    at->second |= claims; // Also catches repeated use of an initially free frame.
   }
  }
  state.freed+=std::popcount(previousMask & ~next->allocated_frames);
 }
 if(r>0 && state.readFd>=0){
  state.merge(pos,pos+r);state.highUnique=std::max(state.highUnique,state.total());
 }
 if(r==RSS_PAGE_SIZE && n==RSS_PAGE_SIZE &&
    (pos==0 || pos==RSS_PAGE_SIZE) && !state.rootFaultInjected &&
    !state.rootPhase.empty() && state.rootPhase==state.rootFaultStage){
  const auto candidate=SuperblockCodec::decode(std::span(static_cast<const std::byte*>(in),n));
  const auto delta=state.rootPhase=="move"?1:state.rootPhase=="release"?2:3;
  need(candidate.generation.value()==state.originalGeneration+delta,"unexpected injected candidate");
  state.rootWriteComplete=true;
 }
 state.event("write",pos,n,r);
 return r;
}
extern "C" int __wrap_ftruncate(int fd,off_t end){
 if(fd==state.nativeBlockedFd){errno=EPERM;return -1;}
 if(state.armed && state.metadataPlan && fd==state.target){errno=EPERM;return -1;}
 if(state.armed && fd==state.target && state.trimWindow && state.trimFault=="tail-ftruncate" && !state.trimInjected){
  state.trimInjected=true;
  errno=EIO;state.event("truncate",end,0,-1);return -1;
 }
 auto r=__real_ftruncate(fd,end);
 if(state.armed && fd==state.target){
  if(!r && state.trimWindow)state.truncated=true;
  if(!r && state.readFd>=0)state.clipped(end);
  state.event("truncate",end,0,r);
 }
 return r;
}
static bool injectRootSync(int fd,const char *name){
 if(!state.armed || fd!=state.target)return false;
 if(state.rootRetry)++state.rootRetryAttempts;
 if((state.rootWriteComplete && !state.rootFaultInjected) || (state.rootRetry && state.rootPersistent)){
  state.rootFaultInjected=true;
  errno=EIO;state.event(name,0,0,-1);return true;
 }
 return false;
}
static bool injectTrimSync(int fd,const char *name){
 if(!state.armed || fd!=state.target || !state.trimWindow)return false;
 ++state.trimOsSyncAttempts;
 const bool before=state.trimFault=="tail-pre-sync" && !state.truncated;
 const bool after=state.trimFault=="tail-post-sync" && state.truncated;
 if((before||after) && !state.trimInjected){
  state.trimInjected=true;
  errno=EIO;state.event(name,0,0,-1);return true;
 }
 return false;
}
extern "C" int __wrap_fsync(int fd){
 if(fd==state.nativeBlockedFd){errno=EPERM;return -1;}
 if(state.armed && state.metadataPlan && fd==state.target){errno=EPERM;return -1;}
 if(injectRootSync(fd,"sync") || injectTrimSync(fd,"sync"))return -1;
 const auto r=__real_fsync(fd);
 if(state.armed && fd==state.target)state.event("sync",0,0,r);
 return r;
}
extern "C" int __wrap_fdatasync(int fd){
 if(fd==state.nativeBlockedFd){errno=EPERM;return -1;}
 if(state.armed && state.metadataPlan && fd==state.target){errno=EPERM;return -1;}
 if(injectRootSync(fd,"datasync") || injectTrimSync(fd,"datasync"))return -1;
 const auto r=__real_fdatasync(fd);
 if(state.armed && fd==state.target)state.event("datasync",0,0,r);
 return r;
}

void outcomes(const std::shared_ptr<StorageIO> &io){
 SuperblockFile boot(io);
 const auto latest=boot.recover();
 MetadataPagePoolAllocator alloc(io,latest,MetadataPagePoolOpenMode::CPOM_ROOT_DISCOVER_ONLY);
 std::cout<<"RESULT gen "<<latest.generation.value()<<" eof "<<io->fileSize()<<" peak "<<state.peak
          <<" pools "<<alloc.stats().pools<<" emergency "
          <<latest.metadata_emergency_reserve.physical_slot.value()<<" failed "<<state.failed<<"\n";
 for(int slot=0;slot<2;++slot){
  auto root=SuperblockCodec::decode(boot.readSlot(slot));
  MetadataPagePoolAllocator pool(io,root,MetadataPagePoolOpenMode::CPOM_ROOT_DISCOVER_ONLY);
  pool.validateReachability(root);
  std::cout<<"ROOT "<<slot<<" "<<root.generation.value()<<" "<<pool.stats().allocated_pages<<"\n";
 }
}

void verifyTrimBothExtent(const std::shared_ptr<StorageIO> &io, const std::array<SuperblockPair::SlotBytes,2> &expected,
                    uint64_t original, uint64_t target){
 SuperblockFile b(io);
 need((io->fileSize()==target || io->fileSize()==original) && b.readSlot(0)==expected[0] && b.readSlot(1)==expected[1],"trim ticket changed");
 for(const auto &slot:expected){
  const auto root=SuperblockCodec::decode(slot);
  need(root.data_region_offset<target && (target-root.data_region_offset)%RSS_SEGMENT_SIZE==0,"tail geometry");
  const auto finalSlots=(target-root.data_region_offset)/RSS_SEGMENT_SIZE;
  MetadataPagePoolAllocator pool(io,root,MetadataPagePoolOpenMode::CPOM_ROOT_DISCOVER_ONLY);
  pool.validateReachability(root);
  MetadataPageFile pages(io,root);
  CatalogTree catalog(pages,pool);
  LocationDirectory loc(pages,pool);
  AllocatorDirectory alloc(pages,pool);
  const auto validate=[&](PhysicalSlotId s){
   need(s.value()<=finalSlots && alloc.isAllocated(root,s),"retained root beyond target");
  };
  for(auto s:pool.poolSlots())validate(s);
  catalog.visit(root,[&](const CatalogEntry &entry){
   if(entry.state==SegmentState::SGS_SEALED || entry.state==SegmentState::SGS_RETIRED)validate(entry.physical_slot);
  });
  loc.visitRetireQueue(root,[&](const RetireQueueEntry &entry){validate(entry.physical_slot);});
  for(uint64_t at=finalSlots+1; at<=(original-root.data_region_offset)/RSS_SEGMENT_SIZE; ++at)
   need(!alloc.isAllocated(root,PhysicalSlotId(at)),"retained bitmap still claims removed bytes");
 }
}

void verifyTrimBoth(const std::shared_ptr<StorageIO> &io,const SuperblockPair::Slots &expected,
                    uint64_t original,uint64_t target){
 need(io->fileSize()==target,"changed exact EOF");
 verifyTrimBothExtent(io,expected,original,target);
}

struct RootSyncUncertain {
 std::string_view stage;
 SuperblockPair::Slots ticket;
};
template<class F>
auto publishPhase(RelocatableMetadataStore &md,const std::shared_ptr<StorageIO> &io,std::string_view stage,F &&f){
 state.rootPhase=stage;
 try{
  auto result=f();
  state.rootPhase={};
  need(!md.hasIndeterminatePublication(),"phase returned without a confirmed publication");
  return result;
 }catch(const std::exception &e){
  state.rootPhase={};
  if(!md.hasIndeterminatePublication() || !state.rootWriteComplete || !state.rootFaultInjected)throw;
  SuperblockFile boot(io);
  const auto delta=stage=="move"?1:stage=="release"?2:3;
  need(boot.recover().generation.value()==state.originalGeneration+delta &&
       io->fileSize()==static_cast<uint64_t>(state.originalEnd),"fault did not expose exactly the candidate at unchanged EOF");
  std::cout<<"ROOT_STOP "<<stage<<" locally_visible "<<boot.recover().generation.value()<<" eof "<<io->fileSize()<<'\n';
  throw RootSyncUncertain{stage,{boot.readSlot(0),boot.readSlot(1)}};
 }
}

bool confirmRootSync(const std::shared_ptr<StorageIO> &io,const RootSyncUncertain &uncertain){
 // This lab owns a detached copy or a private memfd, with no competing open.
 // Never infer an acknowledged root from recover() alone.
 verifyTrimBoth(io,uncertain.ticket,state.originalEnd,state.originalEnd);
 bool synced=false;
 state.rootRetry=true;
 try{io->sync();synced=true;}catch(const std::exception &){
  if(!state.rootPersistent)throw;
 }
 state.rootRetry=false;
 need(state.rootRetryAttempts==1 && synced!=state.rootPersistent,"unexpected root sync retry");
 verifyTrimBoth(io,uncertain.ticket,state.originalEnd,state.originalEnd);
 std::cout<<"ROOT_RETRY "<<uncertain.stage<<' '<<(synced?"sync-confirmed":"uncertain")<<'\n';
 return synced;
}

void guard(const std::shared_ptr<StorageIO> &io, std::string_view mode, uint64_t size) {
#include "shadow_flow.inc"
}

void relocate(const std::shared_ptr<StorageIO> &io,bool noRoom) {
 auto md=RelocatableMetadataStore::open(io);
 SuperblockFile boot(io);
 const auto root=boot.recover();
 phase("relocate_open");
 need(root.flags&RSS_SUPERBLOCK_FLAG_SCAN_COMPLETE,"relocation requires SCAN_COMPLETE");
 const auto slot=PhysicalSlotId((io->fileSize()-root.data_region_offset)/RSS_SEGMENT_SIZE);
 CatalogEntry selected;
 {
  auto pin=md->openSnapshot();
  md->visitCatalogEntries(pin,[&](const CatalogEntry &e){
   if(e.physical_slot==slot && e.kind==SegmentKind::SGK_PROPERTY_PAGE_POOL &&
      e.state==SegmentState::SGS_SEALED){
    need(!selected.segment_id.isValid(),"duplicate tail"); selected=e;
   }
  });
 }
 need(selected.segment_id.isValid(),"not a sealed property tail");
 auto budget=std::make_shared<graph::query::execution::MaterializedByteBudget>(1024*1024);
 NativeHybridPropertyPoolRelocation req{root.database_id,root.generation,root.hybrid_property_descriptor_root,
  selected.segment_id,PhysicalSlotId(3),PhysicalSlotId(noRoom?3:slot.value()-1),budget};
 const auto done=publishPhase(*md,io,"move",[&]{
  return md->relocateHybridPropertyFieldPool(req,LogSequenceNumber(root.checkpoint_lsn.value()+1));
 });
 phase("relocate_execution");
 need(noRoom? done==root : done.generation.value()==root.generation.value()+1,"wrong relocation outcome");
 std::cout<<"RELOCATE "<<root.generation.value()<<" -> "<<done.generation.value()<<" eof "<<io->fileSize()<<"\n";
}

void pressure(const std::shared_ptr<StorageIO> &io, bool requireFailure){
 auto md=RelocatableMetadataStore::open(io);
 SuperblockFile boot(io);
 std::vector<MetadataSnapshotPin> pins;
 const auto old=io->fileSize();
 state.faultBase=old;
 for(unsigned i=0;i<96;++i){
  pins.push_back(md->openSnapshot());
  const auto prev=boot.recover();
  const auto pools=md->pagePoolStats().pools;
  try{(void)md->reserveNativeGraphLogicalIds(1,0);}
  catch(const std::exception &e){
   need(requireFailure && state.failed && boot.recover()==prev && io->fileSize()==old,"wrong pressure outcome");
   std::cout<<"PRESSURE failure at pin "<<pins.size()<<" reason "<<e.what()<<"\n";
   return;
  }
  if(md->pagePoolStats().pools>pools){
   need(!requireFailure && io->fileSize()==old+RSS_SEGMENT_SIZE,"unexpected pressure success");
   std::cout<<"PRESSURE success at pin "<<pins.size()<<"\n";
   return;
  }
 }
 throw std::runtime_error("no append pressure exercised");
}

#include "release_plan.inc"
#include "move_plan.inc"
#include "singlefd_plan.inc"

int main(int argc,char **argv) try {
 need(argc>=4 && argc<=8,"usage: shadow|dense FILE align|fail-before|pressure|pressure-fault [expected-dense-file]");
#ifdef ZYX_LAB_CAPACITY_RUN
 if(std::string_view(argv[1])=="single-fd")return runSingleFd(argc,argv);
#endif
 const auto shadow=std::string_view(argv[1])=="shadow";
 need(shadow || std::string_view(argv[1])=="dense","bad backend");
 const auto mode=std::string_view(argv[3]);
 File source{shadow?::open(argv[2],O_RDONLY|O_CLOEXEC):-1};
 File target{shadow?::memfd_create("zyx-sparse-rehearsal",MFD_CLOEXEC): ::open(argv[2],O_RDWR|O_CLOEXEC)};
 need(target.fd>=0 && (!shadow || source.fd>=0),"open");
 need(shadow || std::filesystem::hard_link_count(argv[2])==1,"detached dense copies only");
 state.originalEnd=state.sourceEnd=state.peak=size(shadow?source.fd:target.fd);
 if(shadow)need(!__real_ftruncate(target.fd,state.originalEnd),"memfd init");
 state.readFd=source.fd; state.target=target.fd;
 state.fault=(mode=="pressure-fault");
 state.armed=true;
 auto io=std::make_shared<StorageIO>(nullptr,target.fd,target.fd,StorageIOAccessMode::SIOAM_READ_WRITE,
    mode.starts_with("pressure")?std::numeric_limits<uint64_t>::max():static_cast<uint64_t>(state.originalEnd));
 if(mode=="plan-pages-control"){
  need(shadow && argc==4,"private batch control needs read-only source");
  state.metadataPlan=true;
  planPagesControl(io);
  return 0;
 }
#ifdef ZYX_LAB_CAPACITY_RUN
 if(mode=="frontier-negative"){
  need(!shadow && argc==4,"frontier negative needs a detached writable lab clone");
  frontierNegative(io);
  return 0;
 }
#endif
 if(mode=="plan-move" || mode=="plan-compose"){
  need(shadow && argc>=6,"private move planner requires read-only source, frame limit and slot nominations");
  std::vector<uint64_t> nominations;
  for(int i=5;i<argc;++i)nominations.push_back(std::stoull(argv[i]));
  state.metadataPlan=true;
  HybridPropertyNativeWriteTestAccess::forecastMove(io,std::stoul(argv[4]),nominations,mode=="plan-compose");
  return 0;
 }
 need(argc==4 || argc==5,"unexpected argument count");
 if(mode.starts_with("plan-release")){
  need(shadow && argc==5,"private release planner requires read-only source and numeric frame limit");
  state.metadataPlan=true;
  forecastRelease(io,std::stoul(argv[4]),mode!="plan-release-no-erase");
  state.armed=false;
  struct stat st{};need(!::fstat(target.fd,&st),"physical footprint");
  std::cout<<"PLAN_PRIVATE peak_dirty "<<state.highUnique<<" allocated "<<st.st_blocks*512<<'\n';
  return 0;
 }
 if(mode.starts_with("root-")){
  const auto tail=mode.substr(5);
  state.rootPersistent=tail.ends_with("-persistent");
  state.rootStopOnly=tail.ends_with("-stop");
  state.rootFaultStage=state.rootPersistent?tail.substr(0,tail.size()-11):
                       state.rootStopOnly?tail.substr(0,tail.size()-5):tail;
  state.priorBlockCapture=std::getenv("ZYX_LAB_CAPTURE_MISSED_ROOT");
  if(state.priorBlockCapture!=nullptr)
   need(!shadow && state.rootStopOnly && state.rootFaultStage=="align","capture only allowed for detached alignment stop");
  need(state.rootFaultStage=="move" || state.rootFaultStage=="release" || state.rootFaultStage=="align","bad root stage");
  state.originalGeneration=SuperblockFile(io).recover().generation.value();
 }
 state.account=mode.starts_with("root-") || mode.starts_with("tail-") || mode=="full" || mode=="move-only" || mode=="no-room" || mode=="align" || mode=="fail-before";
 if(state.account)state.dataRegion=SuperblockFile(io).recover().data_region_offset;
 if(mode=="full" || mode=="move-only"){
  const auto src=state.readSource, over=state.readOverlay;
  state.inventory(io);
  state.readSource=src; state.readOverlay=over; // Keep old cumulative I/O metrics comparable.
#ifdef ZYX_LAB_CAPACITY_RUN
  const auto *budget=std::getenv("ZYX_LAB_FRAME_CREDITS");
  need(budget!=nullptr,"missing lab credits");
  labFrameCreditsLeft=std::stoull(budget);
  for(const auto &[slot,used]:state.initiallyUnavailable)
   labOnlyInitiallyFree[slot]=RSS_METADATA_PAGE_POOL_VALID_FRAME_MASK & ~used;
  labPoolCapacityRestricted=true;
#endif
 }
 if(mode.starts_with("pressure"))pressure(io,state.fault);
 else if(mode.starts_with("root-")){
  need(std::getenv("ZYX_TEST_REUSE_PROPERTY_POOLS") && std::getenv("ZYX_LAB_ALIGN_NO_IDS"),
       "root experiment requires direct move and ID-free align");
  bool stopped=false;
  testRetainPreviousMetadata=true;
  try{
   relocate(io,false);
   guard(io,"align",state.originalEnd);
  }catch(const RootSyncUncertain &u){
   stopped=true;
   // No production authority after writeback EIO. Existing auto-retry is kept
   // only as a comparison for a syscall shim that never drops a block.
   if(state.rootStopOnly)std::cout<<"ROOT_UNCERTAIN_NO_RETRY source EOF unchanged\n";
   else if(confirmRootSync(io,u)){
    // Scoped recovery: candidate is exact and just synced. Reopen guarded.
    testRetainPreviousMetadata=true;
    if(u.stage=="move")guard(io,"align",state.originalEnd);
    else if(u.stage=="release")guard(io,"resume-after-release",state.originalEnd);
    else guard(io,"resume-after-align",state.originalEnd);
   }
  }
  need(stopped && state.rootFaultInjected && io->fileSize()==
       static_cast<uint64_t>(state.originalEnd)-((state.rootPersistent || state.rootStopOnly)?0:RSS_SEGMENT_SIZE),"wrong composed completion");
 } else if (mode=="full" || mode=="move-only" || mode=="no-room") {
  need(std::getenv("ZYX_TEST_REUSE_PROPERTY_POOLS"),"explicit copy probe");
  if(std::getenv("ZYX_LAB_KEEP_PREVIOUS_FROM_OPEN"))testRetainPreviousMetadata=true;
  relocate(io,mode=="no-room");
  if(mode=="full") guard(io,"align",state.originalEnd);
 } else guard(io,mode,state.originalEnd);
 need(!state.reachedBound,"overlay budget exceeded; result UNKNOWN");
 if(mode.starts_with("pressure")){
  auto sb=SuperblockFile(io).recover();
  std::cout<<"RESULT gen "<<sb.generation.value()<<" eof "<<io->fileSize()<<" peak "<<state.peak
           <<" emergency "<<sb.metadata_emergency_reserve.physical_slot.value()<<" failed "<<state.failed<<"\n";
 } else if(mode=="no-room" || mode=="move-only"){
  auto sb=SuperblockFile(io).recover();
  std::cout<<"RESULT gen "<<sb.generation.value()<<" eof "<<io->fileSize()<<" peak "<<state.peak
           <<" emergency "<<sb.metadata_emergency_reserve.physical_slot.value()<<" no-room\n";
 } else outcomes(io);
 const auto baseReads=state.readSource, overlayReads=state.readOverlay;
#ifdef ZYX_LAB_CAPACITY_RUN
 std::cout<<"CREDITS_LEFT "<<labFrameCreditsLeft<<"\n";
#endif
 if(argc==5){
  File expected{::open(argv[4],O_RDONLY|O_CLOEXEC)};
  need(expected.fd>=0 && size(expected.fd)==size(target.fd),"different output EOF");
  std::array<char,65536> a,b;
  for(off_t at=0,end=size(target.fd); at<end;){
   const auto n=std::min<off_t>(a.size(),end-at);
   need(__wrap_pread(target.fd,a.data(),n,at)==n && __real_pread(expected.fd,b.data(),n,at)==n,"read compare");
   need(!std::memcmp(a.data(),b.data(),n),"different output bytes");
   at+=n;
  }
  std::cout<<"MATCH_ALL_BYTES\n";
 }
 struct stat st{};need(!fstat(target.fd,&st),"fstat blocks");
 if(shadow)
  std::cout<<"OVERLAY peak-dirty "<<state.highUnique<<" final-allocated "<<st.st_blocks*512
           <<" source-read "<<baseReads<<" overlap-read "<<overlayReads<<" intervals "<<state.dirty.size()<<"\n";
} catch(const std::exception &e){std::cerr<<e.what()<<"\n";return 1;}
