#pragma once
#include "graph/storage/relocatable/metadata/LocationDirectory.hpp"
#include "graph/storage/relocatable/format/Superblock.hpp"

namespace graph::storage::detail {
// One invocation under the metadata writer. No owning views escape a lookup.
struct RecoveryPageLookup final {
    MetadataPageFile &file;
    const Superblock &root;
    const uint64_t epoch;
    uint64_t ordinal{};
    PhysicalPageRef reference{};
    bool ready{};

    bool accepts(const Superblock &snapshot, uint64_t now) const {
        return epoch != UINT64_MAX && epoch == now && snapshot == root;
    }
    std::optional<PageLocation> find(PageId id);
};
}
