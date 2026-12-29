#pragma once

#include "graph/storage/relocatable/property/PropertyCollectionRootStore.hpp"
#include "graph/utils/OwnedHeapReservation.hpp"
#include "graph/utils/OwnedPmrAllocator.hpp"
#include "graph/utils/StandardContainerHeapBytes.hpp"
#include <limits>

namespace graph::storage::detail {

	// A page replacement can represent multiple logical owner operations.
	// Its explicit mutation lists exclude unchanged neighbors copied by COW.
	// For newly allocated destinations without a page replacement, the plan
	// key is the owner. A relocated owner can be listed twice across plans;
	// callers already canonicalize their publication intent.
	template <class Visitor>
	void visitChangedPropertyPlanOwners(const EntityPropertyRootMutationPlan &plan, Visitor &&visit) {
		if (plan.kind == EntityPropertyRootMutationPlanKind::EPRMPK_NO_CHANGE)
			return;
		if (!plan.page_replacement) {
			visit(plan.key);
			return;
		}
		const auto &page = *plan.page_replacement;
		for (const auto &location : page.upserted_properties)
			visit(location.key);
		for (const auto &key : page.erased_properties)
			visit(key);
		for (const auto &key : page.relocated_properties)
			visit(key);
	}


// All standard-vector buffers use the same audited exact reserve model as
// OwnedStdVector::reserve. The caller declares the credit before the vector
// so the data dies before its admission is refunded.
inline size_t changedOwnerBackingBytes(size_t count) {
    if (count > std::numeric_limits<size_t>::max() / sizeof(EntityPropertyKey))
        throw std::overflow_error("changed Property owner bytes overflowed");
    return utils::detail::standardAllocatorRequestBytes(count*sizeof(EntityPropertyKey),alignof(EntityPropertyKey));
}
inline size_t changedOwnerVectorBytes(size_t count) {
    return utils::detail::addStandardHeapBytes(utils::detail::standardContainerProxyBytes(),
        changedOwnerBackingBytes(count));
}
inline void incrementChangedOwnerCount(size_t &n) {
    if (n == std::numeric_limits<size_t>::max()) throw std::overflow_error("changed Property owner count overflowed");
    ++n;
}
inline void reserveChangedOwners(std::vector<EntityPropertyKey> &owners, size_t count,
        utils::OwnedHeapReservation &credit) {
    if (credit.bytes()!=utils::detail::standardVectorHeapBufferBytes(owners))
        throw std::logic_error("changed Property owner buffer credit disagrees with existing capacity");
    if (count <= owners.capacity()) return;
    const auto oldBytes=credit.bytes();
    // Reserve the new backing while the old vector backing/proxy is still live.
    // Supported C++20 default allocators reserve exactly count slots (same
    // audited platform policy as OwnedStdVector).
    credit.set(utils::detail::addStandardHeapBytes(oldBytes,changedOwnerBackingBytes(count)));
    try { owners.reserve(count); } catch (...) { credit.set(oldBytes); throw; }
    if (owners.capacity()!=count) throw std::logic_error("changed Property owner reserve exceeded its audited capacity");
    credit.set(utils::detail::standardVectorHeapBufferBytes(owners));
}

} // namespace graph::storage::detail
