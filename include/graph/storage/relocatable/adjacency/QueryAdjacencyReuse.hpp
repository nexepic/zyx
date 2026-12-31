#pragma once
#include "graph/storage/relocatable/adjacency/AdjacencyKeyCodec.hpp"
#include "graph/storage/relocatable/index/BTreeIndex.hpp"
#include "graph/query/execution/MaterializedByteBudget.hpp"
#include <optional>
namespace graph::storage {
class GlobalAdjacencyIndex;
// Experimental, strictly query-stack-bound: no cache entry may outlive this scope.
struct QueryAdjacencyReuse final {
    explicit QueryAdjacencyReuse(bool enabled,bool immutable) noexcept
        : enabled(enabled), directImmutable(immutable), previous(current) { current=this; }
    ~QueryAdjacencyReuse() { cursor.reset();current=previous; }
    QueryAdjacencyReuse(const QueryAdjacencyReuse&)=delete;
    QueryAdjacencyReuse& operator=(const QueryAdjacencyReuse&)=delete;
    bool enabled=false;
    bool directImmutable=false;
    bool overlayBasePermit=false;
    struct ScopedBasePermit {
        QueryAdjacencyReuse* scope=nullptr;
        bool prior=false;
        explicit ScopedBasePermit(bool confirmed) noexcept :scope(current) {
            if(scope){prior=scope->overlayBasePermit;scope->overlayBasePermit=confirmed;}
        }
        ~ScopedBasePermit(){if(scope)scope->overlayBasePermit=prior;}
    };
    QueryAdjacencyReuse* previous=nullptr;
    std::optional<BTreeIndex::RangeCursor> cursor;
    const GlobalAdjacencyIndex* index=nullptr;
    const MetadataSnapshotPin* pin=nullptr;
    DatabaseId database{};
    Generation generation{};
    uint64_t lastNode=0;
    GlobalAdjacencyDirection direction=GlobalAdjacencyDirection::GAD_OUT;
    std::shared_ptr<std::pmr::memory_resource> owner;
    inline static thread_local QueryAdjacencyReuse* current=nullptr;
    static constexpr size_t advisoryHeadroom=4U*1024U*1024U;
    static bool sufficientHeadroom() {
        auto owner=utils::OwnedAllocationScope::owner();
        const auto* budget=dynamic_cast<const query::execution::MaterializedByteBudget*>(owner.get());
        return budget && budget->availableWithParent()>=advisoryHeadroom;
    }
};
}
