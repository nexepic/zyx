// Same typed directory frontier used by recovery, not the largest key in
// the route map: the latter can still have unreachable logical IDs.
static uint64_t moveNextMetadataId(const std::shared_ptr<StorageIO> &io,const Superblock &a,
                                  const Superblock &b){
 uint64_t highest=0;
 for(const auto &root:{a,b}){
  MetadataPageFile pages(io,root);
  MetadataPageRouteDirectory routes(pages);
  const auto header=pages.readPageDirectoryBootstrap(root.page_directory_root);
  auto physical=root;
  physical.page_directory_root=header.data_page_directory_root;
  const std::array typed{
   &physical.catalog_root,&physical.allocator_root,&physical.extent_directory_root,
   &physical.node_entity_directory_root,&physical.edge_entity_directory_root,
   &physical.entity_property_directory_root,&physical.index_root_directory_root,
   &physical.vector_location_directory_root,&physical.vector_manifest_directory_root,
   &physical.large_value_manifest_directory_root,&physical.state_directory_root,&physical.retire_queue_root
  };
  static_assert(typed.size()==RSS_METADATA_DIRECTORY_ROOT_COUNT);
  for(size_t i=0;i<typed.size();++i){
   const auto id=header.metadata_directory_roots[i];
   *typed[i]=id.isValid()?routes.find(root,header.metadata_page_directory_root,id):PhysicalPageRef{};
  }
  const auto seen=routes.collectRoutesFromPhysicalDirectoryRoots(physical);
  if(!seen.empty())highest=std::max(highest,seen.back().page_id.value());
 }
 need(highest>0 && highest<UINT64_MAX,"invalid exact typed metadata ID frontier");
 return highest+1;
}

#ifdef ZYX_LAB_CAPACITY_RUN
static uint64_t observeNativeMaximum(MetadataPagePoolAllocator &pool,const Superblock &at){
 labReadonlyMaximumMetadataId.reset();
 pool.validateReachability(at);
 need(labReadonlyMaximumMetadataId.has_value(),"native audit omitted frontier");
 return *labReadonlyMaximumMetadataId;
}

static void frontierNegative(const std::shared_ptr<StorageIO> &io){
 SuperblockFile boot(io);
 const auto prior=boot.recover();
 const auto eof=io->fileSize();
 MetadataPagePoolAllocator pool(io,prior,MetadataPagePoolOpenMode::CPOM_ROOT_DISCOVER_ONLY);
 const auto max=observeNativeMaximum(pool,prior);
 MetadataPageFile pages(io,prior);
 MetadataPageRouteDirectory routes(pages);
 const auto before=pages.readPageDirectoryBootstrap(prior.page_directory_root);
 const auto catalogId=before.metadata_directory_roots[static_cast<size_t>(MetadataDirectoryRootOrdinal::MDRO_CATALOG)];
 const auto parent=routes.find(prior,before.metadata_page_directory_root,catalogId);
 const auto raw=pages.readMetadataRadixUnresolved(parent);
 const auto priorResolved=pages.readMetadataRadix(parent,prior);
 need(raw.logical_children_enabled,"control requires logical Catalog parent");
 size_t i=0;
 for(;i<raw.logical_children.size();++i)
  if(raw.logical_children[i].isValid() && priorResolved.children[i].isValid() &&
     pages.supportsRoutedMetadataPageRelocation(priorResolved.children[i],raw.logical_children[i],prior))break;
 need(i<raw.logical_children.size(),"no existing logical child to move");
 const auto high=MetadataPageId(max+100000);
 MetadataWriteBatch batch(pool,prior,LogSequenceNumber(prior.checkpoint_lsn.value()+1));
 const auto newChild=pages.relocateRoutedMetadataPage(priorResolved.children[i],raw.logical_children[i],batch);
 // An authenticated new metadata image, in the route map only. No typed
 // directory parent points at that high ID, so it must not seed recovery.
 const auto orphan=batch.allocatePage();
 auto orphanBytes=raw;
 orphanBytes.page_id=high;
 orphanBytes.generation=batch.generation();
 orphanBytes.committed_lsn=batch.checkpointLsn();
 pages.writeMetadataRadix(orphan,orphanBytes);
 batch.registerMetadataPageRoute(high,orphan);
 batch.reserveMetadataFrames(routes.nextBootstrapFrameCount(batch));
 static_cast<void>(routes.publishNextBootstrap(batch));
 const auto candidate=batch.candidate();
 pool.validateReachability(candidate);
 batch.publish(boot);
 need(boot.recover()==candidate && io->fileSize()==eof,"control changed layout");
 pages.rebindSuperblock(candidate);
 const auto after=pages.readPageDirectoryBootstrap(candidate.page_directory_root);
 need(routes.find(candidate,after.metadata_page_directory_root,catalogId)==parent &&
      routes.find(candidate,after.metadata_page_directory_root,high)==orphan,"control didn't build requested roots");
 const auto latestChild=pages.readMetadataRadix(parent,candidate).children[i];
 const auto previousChild=pages.readMetadataRadix(parent,prior).children[i];
 need(latestChild==newChild && previousChild==priorResolved.children[i] && latestChild!=previousChild,
      "same physical radix resolved identically across different root maps");
 auto map=routes.collectRoutesFromRouteBranch(candidate,after.metadata_page_directory_root);
 need(!map.empty() && map.back().page_id==high,"orphan is not highest route key");
 MetadataPagePoolAllocator latest(io,candidate,MetadataPagePoolOpenMode::CPOM_ROOT_DISCOVER_ONLY);
 MetadataPagePoolAllocator previous(io,prior,MetadataPagePoolOpenMode::CPOM_ROOT_DISCOVER_ONLY);
 const auto currentMax=observeNativeMaximum(latest,candidate), previousMax=observeNativeMaximum(previous,prior);
 need(currentMax==max && previousMax==max,"orphan entered typed audit frontier");
 latest.recoverWithSnapshots(candidate,std::span(&prior,1));
 need(latest.stats().next_page_id.value()==max+1,"guarded writable recovery disagrees with read-only audit");
 std::cout<<"FRONTIER_NEGATIVE typed_max "<<max<<" orphan_route_max "<<high.value()
          <<" guarded_next_id "<<latest.stats().next_page_id.value()<<" shared_parent "
          <<parent.physical_slot.value()<<':'<<unsigned(parent.frame_index)<<" child "
          <<previousChild.physical_slot.value()<<':'<<unsigned(previousChild.frame_index)
          <<" -> "<<latestChild.physical_slot.value()<<':'<<unsigned(latestChild.frame_index)
          <<" eof "<<eof<<'\n';
}
#endif

void HybridPropertyNativeWriteTestAccess::forecastMove(const std::shared_ptr<StorageIO> &io,
    size_t limit,std::span<const uint64_t> nominations,bool compose){
 need(!nominations.empty() && nominations.size()<=3,"bound on nominated slots");
 const auto before=io->stats();
 const auto m=RelocatableMetadataStore::openReadOnly(io);
 auto pin=m->openSnapshot();
 const auto root=pin.superblock();
 SuperblockFile boot(io);
 const SuperblockPair::Slots ticket{boot.readSlot(0),boot.readSlot(1)};
 const auto a=SuperblockCodec::decode(ticket[0]), b=SuperblockCodec::decode(ticket[1]);
 const auto prior=a==root?b:a;
 need((a==root||b==root) && prior.database_id==root.database_id &&
       prior.data_region_offset==root.data_region_offset &&
       prior.generation.value()+1==root.generation.value() &&
       (prior.flags&RSS_SUPERBLOCK_FLAG_SCAN_COMPLETE) &&
       (root.flags&RSS_SUPERBLOCK_FLAG_SCAN_COMPLETE) &&
       root.usesPageDirectoryBootstrap(),"unsupported move source");
 const auto eof=io->fileSize();
 need(eof>root.data_region_offset && (eof-root.data_region_offset)%RSS_SEGMENT_SIZE==0,"tail geometry");
 const auto tail=PhysicalSlotId((eof-root.data_region_offset)/RSS_SEGMENT_SIZE);
 CatalogEntry source;
 std::vector<CatalogEntry> destinations(nominations.size());
 const std::set<uint64_t> slots(nominations.begin(),nominations.end());
 need(slots.size()==destinations.size() && *slots.begin()>0 && *slots.rbegin()<tail.value(),"invalid nominations");
 m->catalog_.visit(root,[&](const CatalogEntry &entry){
  if(entry.state!=SegmentState::SGS_SEALED || entry.kind!=SegmentKind::SGK_PROPERTY_PAGE_POOL)return;
  if(entry.physical_slot==tail){
   need(!source.segment_id.isValid(),"duplicate source");source=entry;
  }
  for(size_t i=0;i<nominations.size();++i)if(nominations[i]==entry.physical_slot.value()){
   need(!destinations[i].segment_id.isValid(),"duplicate destination");destinations[i]=entry;
  }
 });
 need(source.segment_id.isValid() && m->allocator_.isAllocated(root,tail),"no sealed allocated PROPERTY source");
 auto sourceRoutes=m->findPageLocationsForSegment(pin,source.segment_id);
 std::ranges::sort(sourceRoutes,{},&PageLocation::page_index);
 need(!sourceRoutes.empty() && sourceRoutes.size()<=RSS_PAGE_POOL_DATA_FRAME_COUNT,"scope of source routes");
 SharedPagePoolAllocator reader(io,*m,SharedPagePoolOpenMode::SPPOM_READ_ONLY);
 const auto srcMap=SharedPagePoolAllocatorTestAccess::header(reader,source);
 const auto visible=[&](const Superblock &at,PageId id,const CatalogEntry &entry,uint8_t frame){
  const auto p=m->locations_.findPageOptional(at,id);
  return p && p->segment_id==entry.segment_id && p->generation==entry.generation && p->page_index==frame;
 };
 HybridPropertyFieldPageStore field(io,*m,pin);
 auto memory=std::make_shared<graph::query::execution::MaterializedByteBudget>(1024*1024);
 std::vector<PageLocation> published;
 const auto nextGen=Generation(root.generation.value()+1);
 const auto nextLsn=LogSequenceNumber(root.checkpoint_lsn.value()+1);
 for(const auto &dest:destinations){
  need(dest.segment_id.isValid() && dest.owner_id==source.owner_id &&
       m->allocator_.isAllocated(root,dest.physical_slot),"ineligible nomination");
  auto allowed=SharedPagePoolAllocatorTestAccess::header(reader,dest);
  for(uint8_t f=1;f<=RSS_PAGE_POOL_DATA_FRAME_COUNT;++f){
   const auto allocated=SharedPagePoolFrameMap::isAllocated(allowed,f);
   std::optional<PageOwnerHeader> owner;
   try{owner=SharedPagePoolAllocatorTestAccess::owner(reader,dest,f);}
   catch(const FormatException &){if(allocated)throw;continue;}
   const auto needed=visible(root,owner->page_id,dest,f)||visible(prior,owner->page_id,dest,f);
   need(allocated||!needed,"visible clear destination");
   if(!allocated)continue;
   need(owner->kind==PageOwnerKind::POK_HYBRID_PROPERTY &&
        owner->owner_id==dest.owner_id && owner->generation==dest.generation,"unsupported destination owner");
   if(!needed)SharedPagePoolFrameMap::release(allowed,f);
  }
  while(published.size()<sourceRoutes.size()){
   const auto f=SharedPagePoolFrameMap::allocateFirstFree(allowed);
   if(!f)break;
   const auto &old=sourceRoutes[published.size()];
   need(old.generation==source.generation && SharedPagePoolFrameMap::isAllocated(srcMap,old.page_index),
        "unallocated source route");
   const auto owner=SharedPagePoolAllocatorTestAccess::owner(reader,source,old.page_index);
   need(owner.page_id==old.page_id && owner.kind==PageOwnerKind::POK_HYBRID_PROPERTY && !owner.flags &&
        owner.owner_id==source.owner_id && owner.generation==source.generation,"unsupported source owner");
   // Use the real typed rebind, but do not emit the payload; it must preserve the authenticated free-space hint.
   auto value=field.cloneForMutation(pin,old.page_id,nextGen,memory);
   utils::OwnedHeapReservation referenceCredit(memory);
   const PageOwnerHeader to{old.page_id,dest.owner_id,owner.kind,0,RSS_PAGE_OWNER_MAX_PAYLOAD_BYTES,
                            dest.generation,nextLsn};
   auto rebound=std::move(value).bindPrivateOwner(to,dest,nextLsn,[&](size_t n){referenceCredit.set(n);});
   const auto bytes=rebound.stats().contiguous_free_bytes;
   need(bytes==old.free_bytes,"rebind changed free-space hint");
   published.push_back({old.page_id,dest.segment_id,*f,dest.generation,bytes});
   std::cout<<"MOVE_POINT "<<old.page_id.value()<<' '<<dest.segment_id.value()<<' '<<unsigned(*f)
            <<' '<<dest.generation.value()<<' '<<bytes<<'\n';
  }
 }
 need(published.size()==sourceRoutes.size(),"UNKNOWN: insufficient exact compatible destinations");
 const auto afterPayload=io->stats();
 need(afterPayload.write_bytes==before.write_bytes,"unexpected payload write");
 MetadataPagePoolAllocator inventory(io,root,MetadataPagePoolOpenMode::CPOM_ROOT_DISCOVER_ONLY);
 std::unique_ptr<MetadataPagePoolAllocator> priorInventory;
 uint64_t nextId=0;
 if(compose){
#ifdef ZYX_LAB_CAPACITY_RUN
  priorInventory=std::make_unique<MetadataPagePoolAllocator>(io,prior,MetadataPagePoolOpenMode::CPOM_ROOT_DISCOVER_ONLY);
  const auto currentMax=observeNativeMaximum(inventory,root);
  const auto previousMax=observeNativeMaximum(*priorInventory,prior);
  need(std::max(currentMax,previousMax)<UINT64_MAX,"typed metadata ID exhaustion");
  nextId=std::max(currentMax,previousMax)+1;
  std::cout<<"NATIVE_ID_AUDIT current "<<currentMax<<" predecessor "<<previousMax<<" next "<<nextId<<'\n';
#else
  throw std::runtime_error("compose is available only on the native audit probe");
#endif
 }else nextId=moveNextMetadataId(io,root,prior);
 const auto afterIds=io->stats();
 ReleasePlanFrames plan(inventory,root,eof,limit,nextId,priorInventory.get());
 MetadataPageFile pages(io,root);
 CatalogTree catalog(pages,plan);
 AllocatorDirectory alloc(pages,plan);
 LocationDirectory locations(pages,plan);
 MetadataSnapshotRegistry snapshots(boot);
 MetadataRetirement retirement(catalog,locations,snapshots);
 Superblock moved;
 {
 MetadataWriteBatch batch(plan,root,nextLsn);
 batch.reserveDataSlot(tail);
 for(const auto &d:destinations)batch.reserveDataSlot(d.physical_slot);
 auto retired=source;
 retired.state=SegmentState::SGS_RETIRED;
 catalog.prepareUpsert(batch,std::span(&retired,1));
 const RetireQueueEntry queued{tail,source.segment_id,batch.generation(),RetireQueueDisposition::RQD_RETIRED_SEGMENT};
 retirement.prepareQueueInsertions(batch,std::span(&queued,1));
 std::ranges::sort(published,{},&PageLocation::page_id);
 locations.prepareReplacePages(batch,published,{});
 catalog.prepareLogicalRootChildren(batch);
 alloc.prepareLogicalRootChildren(batch);
 locations.prepareLogicalRootChildren(batch);
 need(batch.createdPoolCount()==0 && !batch.bootstrapRouteRefreshRequested(),"non-incremental move");
 MetadataPageRouteDirectory routes(pages);
 const auto upstream=io->stats();
 const auto upstreamClaims=batch.allocatedPageCount();
 const auto final=routes.nextBootstrapFrameCount(batch);
 const auto after=io->stats();
 std::cout<<"MOVE_FORECAST gen "<<root.generation.value()<<" payload_frames "<<published.size()
          <<" gross "<<batch.allocatedPageCount()<<" final "<<final<<" decision "
          <<(final<=plan.left()?"STAGE_FITS":"UNKNOWN")<<" placement_reads "<<afterPayload.read_bytes-before.read_bytes
          <<" next_id "<<nextId<<" id_census_reads "<<afterIds.read_bytes-afterPayload.read_bytes
          <<" upstream_reads "<<upstream.read_bytes-afterIds.read_bytes
          <<" route_reads "<<after.read_bytes-upstream.read_bytes<<" private_bytes "<<after.write_bytes-before.write_bytes
          <<" durable_writes 0 ids=";
 for(const auto &entry:batch.metadataPageRoutes())std::cout<<entry.page_id.value()<<',';
 std::cout<<'\n';
 need(io->fileSize()==eof && boot.readSlot(0)==ticket[0] && boot.readSlot(1)==ticket[1] &&
      after.sync_calls==before.sync_calls && !state.reachedBound,"move preflight mutated or exceeded cap");
 if(!compose || final>plan.left())return;
 batch.reserveMetadataFrames(final);
 static_cast<void>(routes.publishNextBootstrap(batch,batch.pendingBootstrapDataRoot().value_or(PhysicalPageRef{})));
 moved=batch.candidate();
 need(batch.allocatedPageCount()==final+upstreamClaims,"private move count disagrees");
 }
 pages.rebindSuperblock(moved);
 CatalogSegmentRetirementCoordinator coord(catalog,alloc,locations,retirement);
 const auto q=coord.validateRetiredRelease(moved,source.segment_id,source.generation);
 need(q.physical_slot==tail,"virtual move lost exact retire record");
 CatalogRetireQueueReclaimer reclaimer(catalog,alloc,locations,retirement);
 Superblock released;
 size_t releaseClaims=0;
 {
  MetadataWriteBatch release(plan,moved,LogSequenceNumber(moved.checkpoint_lsn.value()+1));
  reclaimer.prepareReclamation(release,std::span(&q,1));
  catalog.prepareErase(release,std::span(&q.segment_id,1));
  catalog.prepareLogicalRootChildren(release);
  alloc.prepareLogicalRootChildren(release);
  locations.prepareLogicalRootChildren(release);
  need(release.createdPoolCount()==0 && !release.bootstrapRouteRefreshRequested(),"non-incremental release");
  MetadataPageRouteDirectory routes(pages);
  const auto releaseFinal=routes.nextBootstrapFrameCount(release);
  releaseClaims=release.allocatedPageCount()+releaseFinal;
  std::cout<<"COMPOSE_RELEASE "<<moved.generation.value()<<" next_id "<<plan.nextId()
           <<" gross "<<release.allocatedPageCount()<<" final "<<releaseFinal<<" available "<<plan.left()<<" ids=";
  for(const auto &entry:release.metadataPageRoutes())std::cout<<entry.page_id.value()<<',';
  std::cout<<'\n';
  if(releaseFinal>plan.left()){
   std::cout<<"COMPOSE_UNKNOWN at release before materializing routes\n";return;
  }
  release.reserveMetadataFrames(releaseFinal);
  static_cast<void>(routes.publishNextBootstrap(release,release.pendingBootstrapDataRoot().value_or(PhysicalPageRef{})));
  released=release.candidate();
  need(release.allocatedPageCount()==releaseClaims,"private release count disagrees");
 }
 pages.rebindSuperblock(released);
 if(!plan.left()){
  std::cout<<"COMPOSE_UNKNOWN at alignment before materializing bootstrap\n";return;
 }
 const auto tailSafe=[&](const Superblock &at){
  need(!alloc.isAllocated(at,tail),"virtual root still claims suffix");
  catalog.visit(at,[&](const CatalogEntry &entry){
   need(entry.physical_slot < tail,"virtual Catalog still reaches suffix");
  });
  locations.visitRetireQueue(at,[&](const RetireQueueEntry &entry){
   need(entry.physical_slot < tail,"virtual Retire Queue still reaches suffix");
  });
 };
 tailSafe(released);
 MetadataWriteBatch align(plan,released,LogSequenceNumber(released.checkpoint_lsn.value()+1));
 align.reserveDataSlot(tail);
 align.reserveMetadataFrames(1);
 MetadataPageRouteDirectory alignRoutes(pages);
 static_cast<void>(alignRoutes.publishIdentityOnlyBootstrap(align));
 const auto aligned=align.candidate();
 need(align.allocatedPageCount()==1 && aligned.next_logical_node_id==released.next_logical_node_id &&
      aligned.next_logical_edge_id==released.next_logical_edge_id,"bad virtual identity alignment");
 pages.rebindSuperblock(aligned);
 tailSafe(aligned);
 need(io->fileSize()==eof && boot.readSlot(0)==ticket[0] && boot.readSlot(1)==ticket[1] &&
      io->stats().sync_calls==before.sync_calls && !state.reachedBound,"composed preflight touched source state");
 state.composedFits=true;
 std::cout<<"COMPOSE_METADATA_FITS claims "<<limit-plan.left()<<" release "<<releaseClaims
          <<" eof "<<eof<<" predicted_eof "<<(eof-RSS_SEGMENT_SIZE)
          <<" next_id "<<plan.nextId()<<" logical_reads "<<io->stats().read_bytes-before.read_bytes
          <<" simulated_bytes "<<io->stats().write_bytes-before.write_bytes
          <<" source_reads "<<state.readSource<<" shadow_reads "<<state.readOverlay<<" source_writes 0\n";
}
