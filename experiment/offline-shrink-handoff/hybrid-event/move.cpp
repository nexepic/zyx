#include "graph/storage/PwriteHelper.hpp"
#include "graph/storage/relocatable/metadata/RelocatableMetadataStore.hpp"
#include "graph/query/execution/MaterializedByteBudget.hpp"
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <stdexcept>
using namespace graph::storage;
void need(bool x,const char *msg){if(!x)throw std::runtime_error(msg);}
int main(int argc,char**argv){
 try{
   need(argc==3,"usage: move|release|trim FILE");
   const auto mode=std::string_view(argv[1]);
   const auto size=std::filesystem::file_size(argv[2]);
   need(std::filesystem::hard_link_count(argv[2])==1,"isolated copy only");
   auto fd=portable_open_rw(argv[2]);need(fd!=INVALID_FILE_HANDLE,"open");
   struct Close{file_handle_t f;~Close(){portable_close_rw(f);}}close{fd};
   auto io=std::make_shared<StorageIO>(nullptr,fd,fd,StorageIOAccessMode::SIOAM_READ_WRITE,size);
   auto md=RelocatableMetadataStore::open(io);
   SuperblockFile boot(io);
   const auto prev=boot.recover();
   need(prev.flags&RSS_SUPERBLOCK_FLAG_SCAN_COMPLETE,"exact SCAN source");
   const auto stats=io->stats();
   if(mode=="open-only"){
      std::cout<<"open-only gen="<<prev.generation.value()<<" bytes="<<io->fileSize()<<" bootstrap writes="<<stats.write_bytes<<"\n";
   }else if(mode=="align" || mode=="fail-align-before" || mode=="fail-align-torn"){
      // Probe the scoped cost of an existing identity-only publisher on copies.
      // This deliberately consumes a test ID and is not a production approach.
      MetadataPublishOptions options;
      if(mode=="fail-align-before") options.bootstrap_failpoint=BootstrapPublishFailpoint::BPF_BEFORE_INACTIVE_WRITE;
      if(mode=="fail-align-torn") options.bootstrap_failpoint=BootstrapPublishFailpoint::BPF_AFTER_PARTIAL_INACTIVE_WRITE;
      bool aborted=false;
      try{(void)md->reserveNativeGraphLogicalIds(1,0,options);}
      catch(const BootstrapPublishInterrupted &){aborted=true;}
      const auto now=boot.recover();
      need(now.graph_revision==prev.graph_revision && md->isIdentityOnlyBootstrapAdvance(prev,now),
           "alignment changed graph routing");
      need(aborted==(mode!="align") && now.generation.value()==prev.generation.value()+(aborted?0:1),
           "alignment publication outcome");
      std::cout<<"align gen="<<prev.generation.value()<<"->"<<now.generation.value()<<" bytes="<<size<<"->"<<io->fileSize()<<"\n";
   }else if(mode=="trim"){
      const auto trim=md->truncateReleasedTail();
      std::cout<<"trim "<<trim.old_file_bytes<<" -> "<<trim.new_file_bytes<<" slots="<<trim.reclaimed_slots<<" status="<<static_cast<int>(trim.status)<<"\n";
      need(trim.status==RelocatableTailTruncationStatus::VTTS_TRUNCATED,"no shrink");
   }else{
     const PhysicalSlotId slot((size-prev.data_region_offset)/RSS_SEGMENT_SIZE);
     CatalogEntry selected;
     {
      auto pin=md->openSnapshot();
      md->visitCatalogEntries(pin,[&](const CatalogEntry &e){
        if(e.physical_slot==slot && e.kind==SegmentKind::SGK_PROPERTY_PAGE_POOL &&
           (e.state==SegmentState::SGS_SEALED || e.state==SegmentState::SGS_RETIRED)){
           need(!selected.segment_id.isValid(),"duplicate tail candidate");
           selected=e;
        }
      });
     }
     need(selected.segment_id.isValid(),"EOF not a property pool");
     if(mode=="move" || mode=="no-room"){
       need(std::getenv("ZYX_TEST_REUSE_PROPERTY_POOLS")!=nullptr,"explicit copy probe");
       auto memory=std::make_shared<graph::query::execution::MaterializedByteBudget>(1024*1024);
       NativeHybridPropertyPoolRelocation r{prev.database_id,prev.generation,prev.hybrid_property_descriptor_root,
         selected.segment_id,PhysicalSlotId(3),PhysicalSlotId(mode=="no-room"?3:slot.value()-1),memory};
       const auto nw=md->relocateHybridPropertyFieldPool(r,LogSequenceNumber(prev.checkpoint_lsn.value()+1));
       if(mode=="no-room"){
        need(nw==prev && io->fileSize()==size,"no room acted");
       }else need(nw.generation>prev.generation,"no direct destination");
     }else if(mode=="release-pin" || mode=="release-later-pin"){
       if(mode=="release-later-pin")(void)md->reserveNativeGraphLogicalIds(1,0);
       const auto before=boot.recover();
       auto reader=md->openSnapshot();
       const auto pins=md->activeSnapshotCount();
       const auto b=io->stats();
       const CatalogSegmentRetirementRequest req{selected.segment_id,selected.generation};
       const auto denied=md->tryReleaseRetiredCatalogSegments(std::span(&req,1),LogSequenceNumber(before.checkpoint_lsn.value()+1));
       need(!denied && boot.recover()==before && io->fileSize()==size,"pin did not keep tail");
       std::cout<<"pins="<<pins<<" refusal generation="<<before.generation.value()
                <<" writes="<<io->stats().write_bytes-b.write_bytes
                <<" syncs="<<io->stats().sync_calls-b.sync_calls<<"\n";
       reader.release();
       const auto r=md->tryReleaseRetiredCatalogSegments(std::span(&req,1),LogSequenceNumber(before.checkpoint_lsn.value()+1));
       need(r.has_value() && r->generation.value()==before.generation.value()+1,"release after pin");
       std::cout<<"released after unpin generation="<<r->generation.value()<<"\n";
     }else if(mode=="release"){
       const CatalogSegmentRetirementRequest req{selected.segment_id,selected.generation};
       const auto result=md->tryReleaseRetiredCatalogSegments(std::span(&req,1),LogSequenceNumber(prev.checkpoint_lsn.value()+1));
       need(result.has_value(),"release blocked");
     }else need(false,"unknown mode");
     std::cout<<mode<<" tail pool "<<slot.value()<<" segment "<<selected.segment_id.value()
              <<" gen="<<prev.generation.value()<<"->"<<boot.recover().generation.value()
              <<" bytes="<<size<<"->"<<io->fileSize()<<"\n";
   }
   std::cout<<"action writes "<<io->stats().write_bytes-stats.write_bytes<<" syncs "<<io->stats().sync_calls-stats.sync_calls<<"\n";
 }catch(const std::exception &e){std::cerr<<e.what()<<'\n';return 1;}
}
