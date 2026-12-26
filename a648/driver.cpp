#include "graph/storage/relocatable/backend/RelocatableStorageBackend.hpp"
#include "graph/storage/relocatable/allocation/SlottedPagePool.hpp"
#include "graph/storage/relocatable/index/BTreePageStore.hpp"
#include "graph/storage/relocatable/maintenance/RelocatableCompactionCoordinator.hpp"
#include <iostream>
using namespace graph::storage;
void require(bool ok, const char *why) { if (!ok) throw std::runtime_error(why); }
int main(int argc, char **argv) try {
    using Options = RelocatableStorageBackendOptions;
    require(argc == 2, "expected one isolated database");
    Options options;
    options.data_path = argv[1];
    options.open_mode = OpenMode::OPEN_EXISTING_FILE;
    options.maximum_database_file_bytes = 22020096;
    RelocatableStorageBackend backend(options);
    backend.open();
    auto &metadata = *backend.metadata_;
    std::lock_guard publication(backend.native_publication_mutex_);
    auto verify = [&](uint64_t generation, uint64_t frames, bool released) {
        auto writer = metadata.beginWrite(true);
        const auto current = metadata.bootstrap_.recover();
        auto &allocator = metadata.metadata_page_pool_;
        std::unique_lock lock(allocator.mutex_);
        std::cout << "gen " << current.generation.value() << " frames " << allocator.available_metadata_frames_ << " next " << allocator.next_page_id_.value() << std::endl;
        const auto available = allocator.available_metadata_frames_;
        const auto next = allocator.next_page_id_.value();
        lock.unlock();
        require(current.generation.value() == generation && metadata.io_->fileSize() == 22020096 &&
            available >= frames && next <= 541 &&
            metadata.allocator_.isAllocated(current, PhysicalSlotId(166)) &&
            metadata.allocator_.isAllocated(current, PhysicalSlotId(167)) != released, "protected state differs");
    };
    verify(43,121,false);
    auto old = metadata.openSnapshot();
    const auto source = metadata.findCatalog(old,SegmentId(167));
    const auto destination = metadata.findCatalog(old,SegmentId(11));
    require(source.owner_id == (3ULL<<62) && source.owner_id == destination.owner_id && source.kind == destination.kind &&
        source.physical_slot == PhysicalSlotId(167) && destination.physical_slot == PhysicalSlotId(11) &&
        backend.slotted_pages_->availableFrameCount(old,SegmentId(11)) >= 5, "pool identity or capacity");
    RelocatableCompactionCoordinator coordinator(*backend.slotted_pages_, *backend.btree_pages_, metadata);
    const uint64_t floors[] = {121,112,103,94,85};
    for (unsigned i=0;i<5;++i) {
        verify(43+i, floors[i],false);
        auto result = coordinator.compactBTreePool({SegmentId(167),SegmentId(11),1,LogSequenceNumber(44+i)});
        require(result.moved_pages == 1 && result.source_retired == (i==4) && !result.source_released, "unexpected maintenance outcome");
        auto current=metadata.openSnapshot();
        const PageId id(3814+i);
        require(metadata.findPageLocation(old,id).segment_id==SegmentId(167) &&
            metadata.findPageLocation(current,id).segment_id==SegmentId(11) &&
            backend.btree_pages_->read(old,id).entries()==backend.btree_pages_->read(current,id).entries(), "old/new B-tree entries differ");
        std::cout << "verified moved page " << id.value() << std::endl;
    }
    verify(49,47,false);
    require(metadata.activeSnapshotCount()==1,"expected original pin");
    old.release();
    require(backend.slotted_pages_->tryReleaseRetiredEmptyPool(SegmentId(167),source.generation,LogSequenceNumber(50)).has_value(),"release blocked");
    verify(50,32,true);
    require(metadata.activeSnapshotCount()==0,"reader remains");
    std::cout << "released; retained original EOF" << std::endl;
    return 0;
} catch(const std::exception &e) {std::cerr << e.what() << '\n';return 1;}
