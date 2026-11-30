  if(mode=="cold")testRetainPreviousMetadata=true;
  auto md=RelocatableMetadataStore::open(io);
  phase("guard_open");
  if(mode=="cold"){
   auto s=md->openSnapshot();
   std::cout<<"guarded cold generation "<<s.superblock().generation.value()<<" writes "<<io->stats().write_bytes<<std::endl;
   return;
  }
  SuperblockFile boot(io);
  const auto root=boot.recover();
  need(root.flags&RSS_SUPERBLOCK_FLAG_SCAN_COMPLETE,"not protected SCAN scope");
  const auto slot=PhysicalSlotId((size-root.data_region_offset)/RSS_SEGMENT_SIZE);
  if(mode=="resume-after-align"){
   const SuperblockPair::Slots ticket{boot.readSlot(0),boot.readSlot(1)};
   const auto target=size-RSS_SEGMENT_SIZE;
   // Both roots must already exclude the suffix before it is removed.
   verifyTrimBothExtent(io,ticket,size,target);
   const auto trimmed=md->truncateReleasedTail();
   need(trimmed.status==RelocatableTailTruncationStatus::VTTS_TRUNCATED &&
        trimmed.reclaimed_slots==1,"durably aligned retry failed to trim");
   verifyTrimBoth(io,ticket,size,target);
   phase("trim");
   return;
  }
  std::optional<Superblock> done=root;
  if(mode!="resume-after-release"){
  CatalogEntry retired;
  {
   auto s=md->openSnapshot();
   md->visitCatalogEntries(s,[&](const CatalogEntry &e){
     if(e.physical_slot==slot && e.state==SegmentState::SGS_RETIRED && e.kind==SegmentKind::SGK_PROPERTY_PAGE_POOL)retired=e;
   });
  }
  need(retired.segment_id.isValid(),"no retired PROPERTY tail");
  testRetainPreviousMetadata=true;
  const auto b=io->stats();
  const CatalogSegmentRetirementRequest req{retired.segment_id,retired.generation};
  done=publishPhase(*md,io,"release",[&]{
   return md->tryReleaseRetiredCatalogSegments(std::span(&req,1),LogSequenceNumber(root.checkpoint_lsn.value()+1));
  });
  phase("release");
  need(done.has_value() && io->fileSize()==size,"release failed");
  std::cout<<"guarded release old current "<<root.generation.value()<<" new "<<done->generation.value()
           <<" writes "<<io->stats().write_bytes-b.write_bytes<<std::endl;
  }
  if(mode!="release"){
   auto stats=io->stats();
   isolatedTailHold=slot.value();
   MetadataPublishOptions o;
   if(mode=="fail-before")o.bootstrap_failpoint=BootstrapPublishFailpoint::BPF_BEFORE_INACTIVE_WRITE;
   bool aborted=false;
   const bool pure=std::getenv("ZYX_LAB_ALIGN_NO_IDS")!=nullptr;
   try{
    publishPhase(*md,io,"align",[&]{
     if(pure)HybridPropertyNativeWriteTestAccess::alignWithoutIds(*md,slot,o.bootstrap_failpoint);
     else (void)md->reserveNativeGraphLogicalIds(1,0,o);
     return true;
    });
   }
   catch(const BootstrapPublishInterrupted &){aborted=true;}
   catch(...){isolatedTailHold=0U;throw;}
   isolatedTailHold=0U;
   phase("align");
   const auto now=boot.recover();
   need(aborted==(mode=="fail-before") && now.generation.value()==done->generation.value()+(aborted?0:1) && io->fileSize()==size,"unexpected alignment");
   need(aborted || md->isIdentityOnlyBootstrapAdvance(*done,now),"layout context changed");
   if(pure){
    need(done->next_logical_node_id==now.next_logical_node_id &&
      done->next_logical_edge_id==now.next_logical_edge_id,"alignment consumed graph IDs");
    std::cout<<"ALIGN_NO_IDS observed high-water node "<<now.next_logical_node_id
             <<" edge "<<now.next_logical_edge_id<<'\n';
   }
   auto s=md->openSnapshot();
   need(!md->isPhysicalSlotAllocated(s,slot),"alignment consumed the tail");
   s.release();
   std::cout<<"guarded align generation "<<now.generation.value()<<" writes "<<io->stats().write_bytes-stats.write_bytes
            <<" pools "<<md->pagePoolStats().pools<<" aborted "<<aborted<<std::endl;
   if(!aborted){
    const std::array ticket{boot.readSlot(0),boot.readSlot(1)};
    const bool fault=mode.starts_with("tail-") && mode!="tail-control";
    state.trimFault=mode;
    state.trimWindow=mode.starts_with("tail-");
    const auto trimmed=md->truncateReleasedTail();
    phase("trim");
    if(!fault){
     need(trimmed.status==RelocatableTailTruncationStatus::VTTS_TRUNCATED && trimmed.reclaimed_slots==1,
       "guarded trim didn't return exact tail");
     std::cout<<"guarded one-handle trim "<<trimmed.old_file_bytes<<" -> "<<trimmed.new_file_bytes<<std::endl;
    }else {
     const auto target=size-RSS_SEGMENT_SIZE;
     const bool post=mode=="tail-post-sync";
     need(state.trimInjected && trimmed.status==RelocatableTailTruncationStatus::VTTS_IO_ERROR &&
          trimmed.old_file_bytes==size && trimmed.new_file_bytes==(post?target:size) &&
          io->fileSize()==trimmed.new_file_bytes,"wrong error or exact local EOF");
     std::cout<<"TAIL_ERROR "<<trimmed.old_file_bytes<<" "<<trimmed.new_file_bytes
              <<" sync_attempts "<<state.trimOsSyncAttempts<<" truncated "<<state.truncated<<'\n';
     const auto n=state.trimOsSyncAttempts;
     const auto retried=md->truncateReleasedTail();
     if(post){
      need(retried.status==RelocatableTailTruncationStatus::VTTS_NOTHING_TO_TRUNCATE &&
          state.trimOsSyncAttempts==n,"ordinary retry unexpectedly ran a fence");
      std::cout<<"ORDINARY_RETRY nothing-to-truncate, no sync\n";
      verifyTrimBoth(io,ticket,size,target);
      io->sync(); // explicit retry on same opened file, not inferred from observed EOF
      need(state.trimOsSyncAttempts==n+1,"missing retry sync");
      verifyTrimBoth(io,ticket,size,target);
      std::cout<<"EXPLICIT_RETRY sync complete and both roots / EOF reverified\n";
     } else {
      need(retried.status==RelocatableTailTruncationStatus::VTTS_TRUNCATED &&
           retried.new_file_bytes==target && state.trimOsSyncAttempts==n+2,"unchanged-EOF retry did not fence");
      verifyTrimBoth(io,ticket,size,target);
      std::cout<<"ORDINARY_RETRY successful truncate and two syncs\n";
     }
    }
    state.trimWindow=false;
   }
  }
