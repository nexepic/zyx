#pragma once
#include "graph/storage/LogicalGraphNodeScan.hpp"
#include <optional>
namespace graph::storage {
struct EntityIdCeilings {
    uint64_t nextNode;
    uint64_t nextEdge;
};
// No extra object member or secondary provider base. Supplied only by readers
// that already carry these allocator fences on their pinned read generation.
class PinnedEntityBoundsProvider : public LogicalGraphNodeScanProvider {
public:
    virtual std::optional<EntityIdCeilings> pinnedEntityBounds() const = 0;
};
}
