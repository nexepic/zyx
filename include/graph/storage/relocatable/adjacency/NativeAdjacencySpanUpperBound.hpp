#pragma once
#include <cstddef>
#include <optional>
namespace graph::storage {
// Experimental internal cross-cast, not a public query API. A conservative
// bound on directional index keys for valid native data in this exact pin.
// This is a routing hint only; existing physical and result limits still check.
class NativeAdjacencySpanUpperBound {
public:
    virtual ~NativeAdjacencySpanUpperBound() = default;
    [[nodiscard]] virtual std::optional<size_t> nativeDirectionalAdjacencyUpperBound() const noexcept = 0;
};
}
