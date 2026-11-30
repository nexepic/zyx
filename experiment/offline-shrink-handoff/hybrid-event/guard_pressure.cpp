#include "graph/storage/PreadHelper.hpp"
#include "graph/storage/PwriteHelper.hpp"
#include "graph/storage/relocatable/allocation/PhysicalSegmentAllocator.hpp"
#include <iostream>
#include <filesystem>
#include <stdexcept>
#include <string_view>
using namespace graph::storage;
namespace graph::storage { extern uint64_t isolatedTailHold; }
void arm_fault(std::string_view mode,uint64_t eof);
void check(bool ok,const char *msg){if(!ok)throw std::runtime_error(msg);}
int run(std::string_view mode,const char *path){
    const bool ro=mode=="inspect";
    const auto fd=ro?::open(path,O_RDONLY):portable_open_rw(path);
    check(fd!=INVALID_FILE_HANDLE,"open");
    struct Close{file_handle_t f;~Close(){portable_close_rw(f);}} close{fd};
    const uint64_t currentBytes=std::filesystem::file_size(path);
    const auto access=ro?StorageIOAccessMode::SIOAM_READ_ONLY:StorageIOAccessMode::SIOAM_READ_WRITE;
    auto io=mode.ends_with("-sole")?std::make_shared<StorageIO>(nullptr,fd,fd,access,currentBytes+RSS_SEGMENT_SIZE):
        std::make_shared<StorageIO>(nullptr,ro?INVALID_FILE_HANDLE:fd,fd,access);
    SuperblockFile boot(io);
    if(mode=="make" || mode=="retire"){
        Superblock root;root.database_id=DatabaseId(71);root.generation=Generation(1);root.checkpoint_lsn=LogSequenceNumber(1);
        auto md=RelocatableMetadataStore::initializeNewComplete(io,root);
        PhysicalSegmentAllocator segments(io,*md);
        PhysicalSegmentAllocationRequest req;req.segment_id=SegmentId(71);req.kind=SegmentKind::SGK_ENTITY_PAGE_POOL;
        req.owner_id=17;req.generation=Generation(1);req.payload={std::byte{0x51},std::byte{0x6b}};
        check(segments.allocate(req,PhysicalSlotId(40),PhysicalSlotId(40),LogSequenceNumber(3)).has_value(),"allocation");
        (void)segments.retire(SegmentId(71),Generation(1),LogSequenceNumber(4));
        if(mode=="make")(void)segments.releaseRetired(SegmentId(71),Generation(1),LogSequenceNumber(5));
        std::cout<<boot.recover().generation.value()<<" len="<<io->fileSize()<<"\n";
    }else if(mode=="align" || mode=="align-fail" || mode=="natural" || mode=="pressure" ||
             mode=="interrupt-before" || mode=="interrupt-torn"){
        auto md=RelocatableMetadataStore::open(io);
        const auto b=io->stats(); const auto len=io->fileSize();
        const auto before=boot.recover();
        check(before.usesPageDirectoryBootstrap(),"requires routed bootstrap");
        if(mode=="align" || mode=="align-fail" || mode=="pressure" || mode=="natural"){
            auto pin=mode=="pressure"?md->openSnapshot():MetadataSnapshotPin{};
            if(mode=="natural"){
                PhysicalSegmentAllocator segments(io,*md);
                PhysicalSegmentAllocationRequest req;req.segment_id=SegmentId(72);req.kind=SegmentKind::SGK_ENTITY_PAGE_POOL;
                req.owner_id=17;req.generation=Generation(1);
                req.payload={std::byte{0x23}};
                check(segments.allocate(req,PhysicalSlotId(5),PhysicalSlotId(5),LogSequenceNumber(6)).has_value(),
                    "natural nested slot allocation");
            }else {
                MetadataPublishOptions o;
                if(mode=="align-fail")o.bootstrap_failpoint=BootstrapPublishFailpoint::BPF_BEFORE_INACTIVE_WRITE;
                bool aborted=false;
                try{(void)md->reserveNativeGraphLogicalIds(1,0,o);}
                catch(const BootstrapPublishInterrupted &){aborted=true;}
                check(aborted==(mode=="align-fail"),"alignment failpoint");
            }
            const auto newroot=boot.recover();
            check(newroot.generation.value()==before.generation.value()+(mode=="align-fail"?0:1),"alignment generation");
            std::cout<<mode<<" generation "<<newroot.generation.value()
                     <<" software write B="<<io->stats().write_bytes-b.write_bytes
                     <<" calls="<<io->stats().write_calls-b.write_calls
                     <<" syncs="<<io->stats().sync_calls-b.sync_calls
                     <<" length delta="<<io->fileSize()-len
                     <<" bootstrap slot "<<before.page_directory_root.physical_slot.value()
                     <<" -> "<<newroot.page_directory_root.physical_slot.value()
                     <<" emergency="<<newroot.metadata_emergency_reserve.physical_slot.value()
                     <<" equivalent routes="<<md->isIdentityOnlyBootstrapAdvance(before,newroot)<<"\n";
            if(mode=="align" || mode=="pressure")
                check(md->isIdentityOnlyBootstrapAdvance(before,newroot) && newroot.graph_revision==before.graph_revision,
                    "identity-only graph storage semantics");
        }else {
            PhysicalSegmentAllocator segments(io,*md);
            MetadataPublishOptions opt;
            opt.bootstrap_failpoint=mode=="interrupt-before"?BootstrapPublishFailpoint::BPF_BEFORE_INACTIVE_WRITE:
                BootstrapPublishFailpoint::BPF_AFTER_PARTIAL_INACTIVE_WRITE;
            bool aborted=false;
            try{(void)segments.releaseRetired(SegmentId(71),Generation(1),LogSequenceNumber(5),opt);}
            catch(const BootstrapPublishInterrupted &){aborted=true;}
            check(aborted && boot.recover().generation==Generation(4) && io->fileSize()==len,"pre-publish old root and tail");
            std::cout<<"interrupted release retains generation 4 and length "<<len<<"\n";
        }
    }else if(mode=="open-only"){
        const auto b=io->stats();
        auto md=RelocatableMetadataStore::open(io);
        std::cout<<"open wrote "<<io->stats().write_bytes-b.write_bytes<<" B, gen "<<boot.recover().generation.value()<<std::endl;
    }else if(mode.starts_with("saturation")){
        auto md=RelocatableMetadataStore::open(io);
        if(mode.ends_with("-sole")){
          const auto root=boot.recover();
          (void)io->reserveAppendSpace(RSS_SEGMENT_SIZE);
          auto s=md->openSnapshot();
          check(io->fileSize()==root.data_region_offset+3*RSS_SEGMENT_SIZE,"fixture length");
          check(md->isPhysicalSlotAllocated(s,PhysicalSlotId(1)) && md->isPhysicalSlotAllocated(s,PhysicalSlotId(2)) &&
                 !md->isPhysicalSlotAllocated(s,PhysicalSlotId(3)),"one free tail");
        }
        std::vector<MetadataSnapshotPin> pins;
        unsigned moved=0;
        arm_fault(mode,io->fileSize());
        if(mode=="saturation-protected-sole") isolatedTailHold=3;
        for(unsigned i=0;i<96;++i){
            pins.push_back(md->openSnapshot());
            const auto prev=boot.recover();
            const auto b=io->stats();
            const auto bytes=io->fileSize();
            const auto pools=md->pagePoolStats().pools;
            try{(void)md->reserveNativeGraphLogicalIds(1,0);}
            catch(const std::exception &e){
                check(boot.recover()==prev,"failed candidate selected");
                std::cout<<"failure with "<<pins.size()<<" pins: "<<bytes<<" -> "<<io->fileSize()
                         <<" attempted bytes "<<io->stats().write_bytes-b.write_bytes
                         <<" retained generation "<<prev.generation.value()<<" reason "<<e.what()<<std::endl;
                return 0;
            }
            const auto now=boot.recover();
            if(md->pagePoolStats().pools>pools){
                check(now.graph_revision==prev.graph_revision,"pressure graph revision");
                std::cout<<"new metadata pool with "<<pins.size()<<" pins: "<<bytes<<" -> "<<io->fileSize()
                         <<" software write B="<<io->stats().write_bytes-b.write_bytes
                         <<" bootstrap slot "<<prev.page_directory_root.physical_slot.value()<<" -> "
                         <<now.page_directory_root.physical_slot.value()<<std::endl;
                ++moved;
                break;
            }
        }
        check(moved==1,"no pool materialized after 96 guarded publications");
    }else if(mode=="no-trim"){
        auto md=RelocatableMetadataStore::open(io);
        const auto n=md->truncateReleasedTail();
        check(n.status==RelocatableTailTruncationStatus::VTTS_NOTHING_TO_TRUNCATE,"expected no space returned");
        std::cout<<"nothing to truncate at "<<io->fileSize()<<std::endl;
    }else if(mode=="trim"){
        auto md=RelocatableMetadataStore::open(io);
        auto pin=md->openSnapshot();
        check(md->truncateReleasedTail().status==RelocatableTailTruncationStatus::VTTS_AWAITING_SNAPSHOTS,"pin refusal");
        pin.release();
        auto r=md->truncateReleasedTail();
        std::cout<<"trim "<<r.old_file_bytes<<" -> "<<r.new_file_bytes<<" slots="<<r.reclaimed_slots<<"\n";
        check(r.status==RelocatableTailTruncationStatus::VTTS_TRUNCATED,"no truncation");
    }else if(mode=="force-old"){
        const auto current=boot.recover();
        int target=-1; Superblock prior;
        for(uint8_t i=0;i<2;++i){
            const auto h=SuperblockCodec::decode(boot.readSlot(i));
            if(h.generation==current.generation)target=i;
            else prior=h;
        }
        check(target>=0 && prior.generation.value()+1==current.generation.value(),"adjacent roots expected");
        constexpr std::byte invalidMagic{};
        io->writeAt(target*RSS_PAGE_SIZE,&invalidMagic,1);io->sync();
        check(boot.recover()==prior,"did not select prior root");
        std::cout<<"forced generation "<<prior.generation.value()<<" from "<<current.generation.value()<<"\n";
    }else if(mode=="inspect"){
        const auto root=boot.recover();
        const auto eof=io->fileSize();
        check(root.usesPageDirectoryBootstrap(),"requires routed bootstrap");
        std::cout<<"selected "<<root.generation.value()<<" len="<<eof<<" bootstrap slot="
                 <<root.page_directory_root.physical_slot.value()<<std::endl;
        auto md=RelocatableMetadataStore::openReadOnly(io);
        auto s=md->openSnapshot();
        const auto e=md->findCatalog(s,SegmentId(71));
        check(e.physical_slot==PhysicalSlotId(40),"slot identity");
        uint64_t max=0;
        for(uint64_t n=1;n<=40;n++)if(md->isPhysicalSlotAllocated(s,PhysicalSlotId(n)))max=n;
        std::cout<<"maximum allocated="<<max<<" catalog="<<static_cast<int>(e.state)
                 <<" slot40_allocated="<<md->isPhysicalSlotAllocated(s,PhysicalSlotId(40))<<std::endl;
        if(md->isPhysicalSlotAllocated(s,PhysicalSlotId(40))){
            const auto q=md->findRetireQueueEntryOptional(s,PhysicalSlotId(40));
            check(q && q->segment_id==SegmentId(71) && e.state==SegmentState::SGS_RETIRED,"retirement state");
            const auto pos=root.data_region_offset+39*RSS_SEGMENT_SIZE;
            std::array<std::byte,RSS_ENVELOPE_BYTES+2> bytes{};
            check(io->readAtSequential(pos,bytes.data(),bytes.size())==bytes.size(),"older root refers to a missing retired slot");
            const auto h=SegmentEnvelopeCodec::decode(bytes);
            check(h.segment_id==SegmentId(71) && h.generation==Generation(1) &&
                  bytes[RSS_ENVELOPE_BYTES]==std::byte{0x51} && bytes.back()==std::byte{0x6b},"exact older slot bytes differ");
        }
    }else throw std::runtime_error("mode");
    return 0;
}
int main(int argc,char **argv){
    try{check(argc==3,"arguments");return run(argv[1],argv[2]);}
    catch(const std::exception &e){std::cerr<<e.what()<<"\n";return 1;}
}
