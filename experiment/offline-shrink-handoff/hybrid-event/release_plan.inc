class ReleasePlanFrames final:public MetadataPageAllocator {
 std::vector<std::pair<PhysicalSlotId,uint8_t>> frames_;
 size_t consumed_=0;
 uint64_t next_id_, eof_, region_;
public:
 ReleasePlanFrames(MetadataPagePoolAllocator &inventory,const Superblock &source,uint64_t eof,size_t limit,uint64_t nextId=0,MetadataPagePoolAllocator *prior=nullptr)
 :next_id_(nextId?nextId:inventory.stats().next_page_id.value()),eof_(eof),region_(source.data_region_offset) {
  need(limit && limit<=32,"private frame limit out of scope");
  const auto tail=(eof_-region_)/RSS_SEGMENT_SIZE;
  for(auto slot:inventory.poolSlots()){
   if(slot.value()>=tail || inventory.isEmergencyReserveSlot(slot))continue;
   const auto h=inventory.poolHeader(slot);
   if(h.flags&MPPF_EMERGENCY_RESERVE_ORIGIN)continue;
   if(prior){
    if(!prior->isMetadataPoolSlot(slot) || prior->isEmergencyReserveSlot(slot))continue;
    const auto older=prior->poolHeader(slot);
    if(older.segment_id!=h.segment_id || older.generation!=h.generation ||
       older.allocated_frames!=h.allocated_frames || (older.flags&MPPF_EMERGENCY_RESERVE_ORIGIN))continue;
   }
   auto free=RSS_METADATA_PAGE_POOL_VALID_FRAME_MASK & ~h.allocated_frames;
   while(free){
    const auto bit=std::countr_zero(free);
    frames_.emplace_back(slot,bit+RSS_PAGE_POOL_FIRST_DATA_FRAME);
    free&=free-1;
   }
   if(frames_.size()>=limit)break;
  }
  if(frames_.size()>limit)frames_.resize(limit);
 }
 MetadataPageId allocateMetadataPageId() override {
  need(next_id_!=0 && next_id_!=std::numeric_limits<uint64_t>::max(),"private metadata ID unsafe");
  return MetadataPageId(next_id_++);
 }
 MetadataPageAllocation allocatePage(Generation g, LogSequenceNumber,
                                     std::span<const PhysicalSlotId> excluded) override {
  while(consumed_<frames_.size()){
   const auto [slot,frame]=frames_[consumed_++];
   if(std::ranges::find(excluded,slot)!=excluded.end())continue;
   const auto base=region_+(slot.value()-1)*RSS_SEGMENT_SIZE+frame*RSS_PAGE_SIZE;
   need(state.planLocations.insert(base).second,"duplicate private projected frame");
   return {{slot,frame,g},{}};
  }
  throw std::runtime_error("UNKNOWN: private projected frame budget exhausted");
 }
 void abandonPage(PhysicalPageRef) noexcept override {}
 uint64_t physicalFileSize() const override{return eof_;}
 uint64_t nextId() const{return next_id_;}
 size_t left() const{return frames_.size()-consumed_;}
};

void forecastRelease(const std::shared_ptr<StorageIO> &io,size_t limit,bool eraseFinal){
 SuperblockFile boot(io);
 const auto source=boot.recover();
 need(source.usesPageDirectoryBootstrap() &&
      (source.flags&RSS_SUPERBLOCK_FLAG_SCAN_COMPLETE),"requires complete routed fixture");
 const auto eof=io->fileSize();
 const auto tail=PhysicalSlotId((eof-source.data_region_offset)/RSS_SEGMENT_SIZE);
 const auto before=io->stats();
 MetadataPagePoolAllocator inventory(io,source,MetadataPagePoolOpenMode::CPOM_ROOT_DISCOVER_ONLY);
 ReleasePlanFrames plan(inventory,source,eof,limit);
 MetadataPageFile pages(io,source);
 CatalogTree catalog(pages,plan);
 AllocatorDirectory alloc(pages,plan);
 LocationDirectory locations(pages,plan);
 MetadataSnapshotRegistry snapshots(boot);
 MetadataRetirement retire(catalog,locations,snapshots);
 CatalogSegmentRetirementCoordinator coord(catalog,alloc,locations,retire);
 CatalogRetireQueueReclaimer reclaimer(catalog,alloc,locations,retire);
 CatalogEntry selected;
 catalog.visit(source,[&](const CatalogEntry &entry){
  if(entry.physical_slot==tail && entry.kind==SegmentKind::SGK_PROPERTY_PAGE_POOL && entry.state==SegmentState::SGS_RETIRED){
   need(!selected.segment_id.isValid(),"multiple retired target matches");
   selected=entry;
  }
 });
 need(selected.segment_id.isValid(),"missing retired PROPERTY pool");
 const auto queued=coord.validateRetiredRelease(source,selected.segment_id,selected.generation);
 need(queued.physical_slot==tail,"retired identity mismatch");
 // This is sizing only; native snapshot and detached media proof are unchanged.
 MetadataWriteBatch batch(plan,source,LogSequenceNumber(source.checkpoint_lsn.value()+1));
 reclaimer.prepareReclamation(batch,std::span(&queued,1));
 const auto first=batch.allocatedPageCount();
 if(eraseFinal)catalog.prepareErase(batch,std::span(&queued.segment_id,1));
 const auto erase=batch.allocatedPageCount()-first;
 catalog.prepareLogicalRootChildren(batch);
 alloc.prepareLogicalRootChildren(batch);
 locations.prepareLogicalRootChildren(batch);
 const auto upstream=batch.allocatedPageCount(), logical=upstream-first-erase;
 need(batch.createdPoolCount()==0 && !batch.bootstrapRouteRefreshRequested(),"not existing/incremental");
 MetadataPageRouteDirectory routes(pages);
 const auto afterUpdates=io->stats();
 const auto final=routes.nextBootstrapFrameCount(batch);
 const auto end=io->stats();
 // Check simultaneous budget without publishing or emitting the final header.
 const bool fits=final <= plan.left();
 std::cout<<"RELEASE_FORECAST gen "<<source.generation.value()<<" segment "<<selected.segment_id.value()
          <<" obsolete_queue_allocator "<<first<<" erase "<<erase<<" logicalize "<<logical
          <<" gross "<<upstream<<" final "<<final<<" planned "<<(upstream+final)
          <<" decision "<<(fits?"STAGE_FITS":"UNKNOWN")<<" setup_and_upstream_reads "<<afterUpdates.read_bytes-before.read_bytes
          <<" route_reads "<<end.read_bytes-afterUpdates.read_bytes<<" private_bytes "<<end.write_bytes-before.write_bytes
          <<" durable_writes 0 ids=";
 for (const auto &entry:batch.metadataPageRoutes()) std::cout<<entry.page_id.value()<<',';
 std::cout<<'\n';
 need(io->fileSize()==eof && boot.recover()==source && end.sync_calls==before.sync_calls &&
      !state.reachedBound,"unexpected plan mutation");
}

void planPagesControl(const std::shared_ptr<StorageIO> &io) {
 const auto source=SuperblockFile(io).recover();
 MetadataPagePoolAllocator inventory(io,source,MetadataPagePoolOpenMode::CPOM_ROOT_DISCOVER_ONLY);
 uint64_t offset=0;
 for(auto slot:inventory.poolSlots()){
  if(inventory.isEmergencyReserveSlot(slot))continue;
  const auto h=inventory.poolHeader(slot);
  if(h.flags&MPPF_EMERGENCY_RESERVE_ORIGIN)continue;
  const auto free=RSS_METADATA_PAGE_POOL_VALID_FRAME_MASK & ~h.allocated_frames;
  const auto pair=free & (free>>1);
  if(!pair)continue;
  offset=source.data_region_offset+(slot.value()-1)*RSS_SEGMENT_SIZE+
     (std::countr_zero(pair)+RSS_PAGE_POOL_FIRST_DATA_FRAME)*RSS_PAGE_SIZE;
  break;
 }
 need(offset && offset+2*RSS_PAGE_SIZE<=io->fileSize(),"no existing consecutive frames");
 std::array<std::byte,2*RSS_PAGE_SIZE> bytes{}, observed{};
 bytes.fill(std::byte{0x49});
 const auto before=io->stats();
 state.planLocations.emplace(offset);
 bool denied=false;
 try{ io->writePages({offset,source.generation.value()+1},bytes.data(),bytes.size()); }
 catch(const std::system_error &e){denied=e.code().value()==EPERM;}
 need(denied && io->stats().write_bytes==before.write_bytes && state.dirty.empty(),"crossing unclaimed frame wrote");
 state.planLocations.emplace(offset+RSS_PAGE_SIZE);
 io->writePages({offset,source.generation.value()+1},bytes.data(),bytes.size());
 need(io->readAtSequential(offset,observed.data(),observed.size())==observed.size() &&
      observed==bytes && io->stats().write_bytes-before.write_bytes==bytes.size() &&
      io->stats().sync_calls==before.sync_calls && io->fileSize()==state.originalEnd,"private batch bytes");
 std::cout<<"PROJECTED_BATCH_WRITE 8192 bytes, unclaimed second frame refused atomically, no durable writes\n";
}
