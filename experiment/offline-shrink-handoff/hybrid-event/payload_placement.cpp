#include "graph/query/execution/MaterializedByteBudget.hpp"
#include "graph/storage/relocatable/metadata/HybridPropertyPoolPlacement.hpp"
#include "graph/storage/relocatable/property/HybridPropertyFieldPageStore.hpp"
#include "graph/storage/PwriteHelper.hpp"
#include <iostream>
#include <stdexcept>
#include <string_view>

namespace graph::storage {
extern bool testRetainPreviousMetadata;
void requireResult(bool b,const char *s){if(!b)throw std::runtime_error(s);}
class SharedPagePoolAllocatorTestAccess {
public:
 static SharedPagePoolHeader header(const SharedPagePoolAllocator &p,const CatalogEntry &entry){
  return p.readPoolHeader(entry);
 }
 static PageOwnerHeader owner(const SharedPagePoolAllocator &p,const CatalogEntry &entry,uint8_t frame){
  return p.readPageOwner(entry,frame);
 }
 template<class FindPage,class FindCatalog,class Visible>
 static void guardedAppend(const SharedPagePoolAllocator &reader, StorageIO &io, uint64_t region,
    const CatalogEntry &pool, const SharedPagePoolPreparedAppend &append, PageLocation &route,
    LogSequenceNumber lsn,FindPage current,FindCatalog catalog,Visible visible){
  static_cast<void>(reader.reconcilePoolFrames(pool,current,catalog,visible,true));
  SharedPagePoolAllocator::prepareAppendPagesUnderWrite(io,region,pool,std::span(&append,1),std::span(&route,1),lsn,true);
 }
};
class HybridPropertyNativeWriteTestAccess {
 static constexpr uint64_t tag=99;
public:
 static void realForecast(RelocatableMetadataStore &m,std::span<const uint64_t> destinations) {
  auto snap=m.openSnapshot();
  const auto &current=snap.superblock();
  const auto a=SuperblockCodec::decode(m.bootstrap_.readSlot(0));
  const auto b=SuperblockCodec::decode(m.bootstrap_.readSlot(1));
  const auto prior=a==current ? b : a;
  requireResult(prior.database_id==current.database_id &&
    prior.generation.value()+1==current.generation.value() &&
    prior.data_region_offset==current.data_region_offset,"not adjacent authentic roots");
  const uint64_t tail=(m.io_->fileSize()-current.data_region_offset)/RSS_SEGMENT_SIZE;
  CatalogEntry source;
  std::vector<CatalogEntry> pools(destinations.size());
  m.visitCatalogEntries(snap,[&](const CatalogEntry &e){
   if(e.state!=SegmentState::SGS_SEALED || e.kind!=SegmentKind::SGK_PROPERTY_PAGE_POOL)return;
   if(e.physical_slot.value()==tail)source=e;
   for(size_t i=0;i<destinations.size();++i)if(destinations[i]==e.physical_slot.value())pools[i]=e;
  });
  requireResult(source.segment_id.isValid(),"missing tail source");
  auto routes=m.findPageLocationsForSegment(snap,source.segment_id);
  std::ranges::sort(routes,{},&PageLocation::page_index);
  requireResult(!routes.empty() && routes.size()<=31,"bounded relocation source");
  SharedPagePoolAllocator reader(m.io_,m,SharedPagePoolOpenMode::SPPOM_READ_ONLY);
  const auto visible=[&](const Superblock &root,PageId id,const CatalogEntry &pool,uint8_t frame){
   const auto point=m.locations_.findPageOptional(root,id);
   return point && point->segment_id==pool.segment_id && point->generation==pool.generation && point->page_index==frame;
  };
  size_t done=0;
  for(const auto &pool:pools){
   requireResult(pool.segment_id.isValid() && pool.owner_id==source.owner_id &&
      m.isPhysicalSlotAllocated(snap,pool.physical_slot),"bad destination");
   const auto original=SharedPagePoolAllocatorTestAccess::header(reader,pool);
   auto newest=original;auto joint=original;
   unsigned preserved=0;
   for(uint8_t frame=1;frame<=31;++frame){
    const bool allocated=SharedPagePoolFrameMap::isAllocated(original,frame);
    std::optional<PageOwnerHeader> owner;
    try{ owner=SharedPagePoolAllocatorTestAccess::owner(reader,pool,frame); }
    catch(const FormatException &){if(allocated)throw;continue;}
    const bool cur=visible(current,owner->page_id,pool,frame);
    const bool old=visible(prior,owner->page_id,pool,frame);
    requireResult(allocated || !(cur||old),"visible clear frame in destination");
    if(allocated)requireResult(owner->kind==PageOwnerKind::POK_HYBRID_PROPERTY &&
       owner->generation==pool.generation && owner->owner_id==pool.owner_id,"only typed owners");
    if(allocated && !cur){
     SharedPagePoolFrameMap::release(newest,frame);
     if(!old)SharedPagePoolFrameMap::release(joint,frame);
     else ++preserved;
    }
   }
   std::cout<<"POOL "<<pool.physical_slot.value()<<" original "<<original.allocated_frames
      <<" newest "<<newest.allocated_frames<<" union "<<joint.allocated_frames<<" older_only "<<preserved<<'\n';
   while(done<routes.size()){
    const auto f=SharedPagePoolFrameMap::allocateFirstFree(joint);
    if(!f)break;
    std::cout<<"PLAN "<<routes[done++].page_id.value()<<" "<<pool.segment_id.value()<<" "<<unsigned(*f)<<'\n';
   }
  }
  requireResult(done==routes.size() && m.io_->stats().write_calls==0,"unproved exact destination");
 }
 static std::pair<SegmentId,uint8_t> stage(RelocatableMetadataStore &m, PageId id, char mark, SegmentId chosen,
                                         bool protectDurable, bool fault, uint8_t expectedFrame){
  auto writer=m.beginWrite(true);
  const auto current=m.bootstrap_.recover();
  auto pin=m.snapshots_.pinCurrentUnderWrite(writer,current);
  auto memory=std::make_shared<graph::query::execution::MaterializedByteBudget>(1024U*1024U);
  MetadataWriteBatch batch(m.metadata_page_pool_,current,LogSequenceNumber(current.checkpoint_lsn.value()+1),memory);
  auto placement=HybridPropertyPoolPlacement(m,batch,writer,pin,PhysicalSlotId(40),PhysicalSlotId(40),memory,[]{});
  auto &reader=placement.source_;
  CatalogEntry pool;
  if(chosen.isValid())pool=m.catalog_.find(current,chosen);
  else pool=placement.allocate(SegmentKind::SGK_PROPERTY_PAGE_POOL,tag,1,true,true);
  PageOwnerHeader owner{id,tag,PageOwnerKind::POK_HYBRID_PROPERTY,0,RSS_PAGE_OWNER_MAX_PAYLOAD_BYTES,
                        pool.generation,batch.checkpointLsn()};
  auto image=SlottedPage::create(owner);
  std::array marker{std::byte(mark)};
  (void)image.insert(marker);
  SharedPagePoolPreparedAppend append{owner,image.serialize(),image.stats().contiguous_free_bytes};
  PageLocation loc{id,pool.segment_id,0,pool.generation,append.free_bytes};
  const auto older=[&]{
   if(!chosen.isValid())return Superblock{};
   const auto a=SuperblockCodec::decode(m.bootstrap_.readSlot(0));
   const auto b=SuperblockCodec::decode(m.bootstrap_.readSlot(1));
   const auto prior=a==current ? b : a;
   requireResult(prior.generation.value()+1==current.generation.value(),"not immediate predecessor");
   return prior;
  }();
  const auto visible=[&](const Superblock &root,PageId page,SegmentId segment,uint8_t frame,Generation generation){
   if(!root.generation.isValid())return false;
   const auto route=m.locations_.findPageOptional(root,page);
   return route && route->segment_id==segment && route->page_index==frame && route->generation==generation;
  };
  if(chosen.isValid()){
   const auto h=SharedPagePoolAllocatorTestAccess::header(reader,pool);
   SharedPagePoolHeader planned=h;
   for(uint8_t frame=1;frame<=RSS_PAGE_POOL_DATA_FRAME_COUNT;++frame){
    if(!SharedPagePoolFrameMap::isAllocated(h,frame))continue;
    const auto currentOwner=SharedPagePoolAllocatorTestAccess::owner(reader,pool,frame);
    if(!visible(current,currentOwner.page_id,pool.segment_id,frame,pool.generation) &&
       !(protectDurable && visible(older,currentOwner.page_id,pool.segment_id,frame,pool.generation)))
     SharedPagePoolFrameMap::release(planned,frame);
   }
   const auto plannedFrame=SharedPagePoolFrameMap::allocateFirstFree(planned);
   const auto o1=SharedPagePoolAllocatorTestAccess::owner(reader,pool,1);
   requireResult(plannedFrame && plannedFrame==expectedFrame,"read-only frame forecast disagreement");
   std::cout<<"latest "<<current.generation.value()<<" older "<<older.generation.value()<<" initially_allocated "
     <<h.allocated_frames<<" old_routes_low "<<visible(older,o1.page_id,pool.segment_id,1,pool.generation)
     <<" predicted_frame "<<unsigned(*plannedFrame)<<" guard "<<protectDurable<<'\n';
  }
  if(chosen.isValid() && protectDurable){
   SharedPagePoolAllocatorTestAccess::guardedAppend(reader,*m.io_,current.data_region_offset,pool,append,loc,batch.checkpointLsn(),
      [&](PageId p){return m.locations_.findPageOptional(current,p);},
      [&](SegmentId s){return m.catalog_.find(current,s);},
      [&](PageId p,SegmentId s,uint16_t frame,Generation g){return visible(older,p,s,frame,g);});
  }else {
   if(chosen.isValid()){
    placement.candidate(chosen,pool.kind,tag,true);
    requireResult(placement.reservations_.size()==1 && placement.reservations_[0].capacity>=1,"no native capacity");
    placement.reservations_[0].assigned=1;
   }
   placement.write(pool,std::span(&append,1),std::span(&loc,1),true);
  }
  requireResult(loc.page_index==expectedFrame,"native selected different frame");
  requireResult(SharedPagePoolAllocatorTestAccess::owner(reader,pool,loc.page_index).page_id==id,"wrong physical owner");
  if(!chosen.isValid()){
   m.allocator_.prepareSetAllocated(batch,pool.physical_slot,true);
   m.catalog_.prepareUpsert(batch,std::span(&pool,1));
  }
  m.locations_.prepareReplacePages(batch,std::span(&loc,1),{});
  MetadataPublishOptions options;
  if(fault)options.bootstrap_failpoint=BootstrapPublishFailpoint::BPF_BEFORE_INACTIVE_WRITE;
  bool failed=false;
  try{m.publishBatch(batch,writer,options);}
  catch(const BootstrapPublishInterrupted &){failed=true;}
  requireResult(failed==fault && m.bootstrap_.recover().generation.value()==current.generation.value()+(fault?0:1),
     "wrong publication outcome");
  std::cout<<"staged "<<unsigned(loc.page_index)<<" owner "<<loc.page_id.value()<<" fault "<<fault<<'\n';
  return {pool.segment_id,loc.page_index};
 }
};
}
using namespace graph::storage;
int main(int argc,char **argv) try{
 requireResult(argc>=3,"mode FILE");
 const std::string_view mode=argv[1];
 const bool inspect=mode=="inspect" || mode=="real-plan" || mode=="real-observe";
 auto fd=::open(argv[2],inspect?O_RDONLY:mode=="force-older"?O_RDWR:O_RDWR|O_CREAT|O_EXCL,0600);
 requireResult(fd>=0,"open");
 struct Close{int f;~Close(){::close(f);}} close{fd};
 auto io=std::make_shared<StorageIO>(nullptr,inspect?INVALID_FILE_HANDLE:fd,fd,
   inspect?StorageIOAccessMode::SIOAM_READ_ONLY:StorageIOAccessMode::SIOAM_READ_WRITE);
 SuperblockFile boot(io);
 if(mode=="force-older"){
  const auto active=boot.recover();
  for(uint8_t i=0;i<2;++i)if(SuperblockCodec::decode(boot.readSlot(i))==active){
   const std::byte bad{};io->writeAt(i*RSS_PAGE_SIZE,&bad,1);break;
  }
  io->sync();requireResult(boot.recover().generation.value()+1==active.generation.value(),"not predecessor");
  return 0;
 }
 if(mode=="real-plan" || mode=="real-observe"){
  auto m=RelocatableMetadataStore::openReadOnly(io);
  std::vector<uint64_t> keys;
  for(int i=3;i<argc;++i)keys.push_back(std::stoull(argv[i]));
  if(mode=="real-plan"){
   requireResult(!keys.empty() && keys.size()<=3,"one to three nominated pools");
   HybridPropertyNativeWriteTestAccess::realForecast(*m,keys);
  }else {
   auto pin=m->openSnapshot();
   HybridPropertyFieldPageStore fields(io,*m);
   for(auto key:keys){
    const auto loc=m->findPageLocation(pin,PageId(key));
    (void)fields.read(pin,PageId(key));
    std::cout<<"PLAN "<<key<<" "<<loc.segment_id.value()<<" "<<unsigned(loc.page_index)<<'\n';
   }
  }
  return 0;
 }
 if(inspect){
  requireResult(argc==6,"inspect FILE id frame mark");
  const PageId id(std::stoull(argv[3]));
  auto m=RelocatableMetadataStore::openReadOnly(io);
  auto pin=m->openSnapshot();
  const auto loc=m->findPageLocation(pin,id);
  requireResult(loc.page_index==std::stoul(argv[4]),"wrong routed frame");
  HybridPropertyFieldPageStore fields(io,*m);
  (void)fields.read(pin,id);
  const auto pool=m->findCatalog(pin,loc.segment_id);
  const auto offset=pin.superblock().data_region_offset+(pool.physical_slot.value()-1)*RSS_SEGMENT_SIZE+
                     uint64_t(loc.page_index)*RSS_PAGE_SIZE;
  std::array<std::byte,RSS_PAGE_SIZE> bytes{};
  requireResult(io->readAtSequential(offset,bytes.data(),bytes.size())==bytes.size(),"short typed frame");
  const auto owner=PageOwnerHeaderCodec::decode(std::span(bytes).first(RSS_PAGE_OWNER_HEADER_BYTES));
  auto page=SlottedPage::open(owner,std::span(bytes).subspan(RSS_PAGE_OWNER_HEADER_BYTES));
  const auto slots=page.liveSlots();
  requireResult(slots.size()==1,"wrong record count");
  const auto row=page.read(slots.front());
  requireResult(row.size()==1 && row[0]==std::byte(argv[5][0]),"wrong exact typed payload");
  std::cout<<"generation "<<pin.superblock().generation.value()<<" route "<<unsigned(loc.page_index)<<" value "<<argv[5][0]<<'\n';
  return 0;
 }
 const bool drop=mode.starts_with("dropped");
 const bool protect=!mode.starts_with("stock");
 const bool fault=mode.ends_with("-fault");
 Superblock seed;seed.database_id=DatabaseId(71);seed.generation=Generation(1);seed.checkpoint_lsn=LogSequenceNumber(1);
 auto m=RelocatableMetadataStore::initializeNewComplete(io,seed);
 const auto [seg,x]=HybridPropertyNativeWriteTestAccess::stage(*m,PageId(101),'A',{},false,false,1);
 testRetainPreviousMetadata=true;
 (void)HybridPropertyNativeWriteTestAccess::stage(*m,PageId(101),'B',seg,false,false,2);
 if(drop)(void)m->reserveNativeGraphLogicalIds(1,0);
 (void)HybridPropertyNativeWriteTestAccess::stage(*m,PageId(102),'C',seg,protect,fault,drop||!protect?1:3);
} catch(const std::exception &e){std::cerr<<e.what()<<'\n';return 1;}
