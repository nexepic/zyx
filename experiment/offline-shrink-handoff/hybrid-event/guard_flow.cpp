#include "graph/storage/PwriteHelper.hpp"
#include "graph/storage/relocatable/metadata/RelocatableMetadataStore.hpp"
#include <filesystem>
#include <iostream>
#include <stdexcept>
using namespace graph::storage;
namespace graph::storage {extern bool testRetainPreviousMetadata; extern uint64_t isolatedTailHold;}
void need(bool b,const char *s){if(!b)throw std::runtime_error(s);}
int main(int n,char **v){
 try{
  need(n==3,"usage: FILE align|fail-before|release");
  const auto mode=std::string_view(v[2]);
  need(std::filesystem::hard_link_count(v[1])==1,"only detached copy");
  const auto size=std::filesystem::file_size(v[1]);
  const auto fd=portable_open_rw(v[1]);need(fd!=INVALID_FILE_HANDLE,"open");
  struct Close{file_handle_t f;~Close(){portable_close_rw(f);}} close{fd};
  auto io=std::make_shared<StorageIO>(nullptr,fd,fd,StorageIOAccessMode::SIOAM_READ_WRITE,size);
  if(mode=="cold")testRetainPreviousMetadata=true;
  auto md=RelocatableMetadataStore::open(io);
  if(mode=="cold"){
   auto s=md->openSnapshot();
   std::cout<<"guarded cold generation "<<s.superblock().generation.value()<<" writes "<<io->stats().write_bytes<<std::endl;
   return 0;
  }
  SuperblockFile boot(io);
  const auto root=boot.recover();
  need(root.flags&RSS_SUPERBLOCK_FLAG_SCAN_COMPLETE,"not protected SCAN scope");
  const auto slot=PhysicalSlotId((size-root.data_region_offset)/RSS_SEGMENT_SIZE);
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
  const auto done=md->tryReleaseRetiredCatalogSegments(std::span(&req,1),LogSequenceNumber(root.checkpoint_lsn.value()+1));
  need(done.has_value() && io->fileSize()==size,"release failed");
  std::cout<<"guarded release old current "<<root.generation.value()<<" new "<<done->generation.value()
           <<" writes "<<io->stats().write_bytes-b.write_bytes<<std::endl;
  if(mode!="release"){
   auto stats=io->stats();
   isolatedTailHold=slot.value();
   MetadataPublishOptions o;
   if(mode=="fail-before")o.bootstrap_failpoint=BootstrapPublishFailpoint::BPF_BEFORE_INACTIVE_WRITE;
   bool aborted=false;
   try{(void)md->reserveNativeGraphLogicalIds(1,0,o);}
   catch(const BootstrapPublishInterrupted &){aborted=true;}
   isolatedTailHold=0U;
   const auto now=boot.recover();
   need(aborted==(mode=="fail-before") && now.generation.value()==done->generation.value()+(aborted?0:1) && io->fileSize()==size,"unexpected alignment");
   need(aborted || md->isIdentityOnlyBootstrapAdvance(*done,now),"layout context changed");
   auto s=md->openSnapshot();
   need(!md->isPhysicalSlotAllocated(s,slot),"alignment consumed the tail");
   s.release();
   std::cout<<"guarded align generation "<<now.generation.value()<<" writes "<<io->stats().write_bytes-stats.write_bytes
            <<" pools "<<md->pagePoolStats().pools<<" aborted "<<aborted<<std::endl;
   if(!aborted){
    const auto trimmed=md->truncateReleasedTail();
    need(trimmed.status==RelocatableTailTruncationStatus::VTTS_TRUNCATED && trimmed.reclaimed_slots==1,
      "guarded trim didn't return exact tail");
    std::cout<<"guarded one-handle trim "<<trimmed.old_file_bytes<<" -> "<<trimmed.new_file_bytes<<std::endl;
   }
  }
 }catch(const std::exception &e){std::cerr<<e.what()<<'\n';return 1;}
}
