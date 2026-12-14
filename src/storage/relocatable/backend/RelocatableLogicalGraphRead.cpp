#include "PinMembership.hpp"
#include "graph/storage/relocatable/metadata/RelocatableMetadataStore.hpp"
#include "graph/query/execution/PrepaidMemoryResource.hpp"
#include "storage/PinnedEntityBounds.hpp"
#include "graph/storage/LogicalGraphNodeScan.hpp"
#include "graph/storage/LogicalGraphJointPropertyRead.hpp"
#include "graph/storage/relocatable/property/BudgetedPresenceScope.hpp"
#include "graph/core/PropertyDecodeAllocationScope.hpp"
/**
 * @file RelocatableLogicalGraphRead.cpp
 * @brief relocatable implementation of the format-independent logical graph reader.
 *
 * @copyright Copyright (c) 2026 Nexepic
 * @license Apache-2.0
 **/

#include "graph/storage/relocatable/backend/RelocatableStorageBackend.hpp"
#include "graph/utils/OwnedPmrObject.hpp"

#include <algorithm>
#include <array>
#include <cstdint>
#include <limits>
#include <optional>
#include <unordered_map>
#include <utility>

#include "graph/storage/LogicalGraphRead.hpp"
#include "graph/storage/AdmittedNodeLabelRead.hpp"
#include "graph/storage/relocatable/adjacency/CoveredAdjacencyCandidate.hpp"
#include "graph/storage/relocatable/entity/CertifiedScanMembership.hpp"
#include "graph/utils/OwnedHeapReservation.hpp"
#include "graph/debug/PerfTrace.hpp"
#include "graph/debug/PropertyReadDiagnostic.hpp"

namespace graph::storage {

	namespace {

		void requireVisitor(const std::function<bool(const LogicalGraphNode &)> &visitor) {
			if (!visitor) {
				throw FormatException(FormatError::FERR_INVALID_HEADER, "logical graph Node scan requires a visitor");
			}
		}

		void requireVisitor(const std::function<bool(const LogicalGraphEdge &)> &visitor) {
			if (!visitor) {
				throw FormatException(FormatError::FERR_INVALID_HEADER, "logical graph Edge scan requires a visitor");
			}
		}
	} // namespace

	class RelocatableLogicalGraphReadSnapshot final : public LogicalGraphVectorSearchSnapshot, public pintrial::Provider, public PinnedEntityBoundsProvider, public LogicalQueryScratchProvider,
            public AdmittedNodeLabelRead,
#if defined(ZYX_ENABLE_STORAGE_TEST_HOOKS) || (defined(ZYX_EXPERIMENTAL_BUDGETED_PRESENCE) && ZYX_EXPERIMENTAL_BUDGETED_PRESENCE)
            public LogicalGraphBudgetedNonNullProvider,
#endif
            public utils::OwnedPmrObject {
	public:
		RelocatableLogicalGraphReadSnapshot(const RelocatableStorageBackend &backend,
																											const PageBackedLogicalGraphReadAdapter &nativeReads,
			std::shared_ptr<std::pmr::memory_resource> memory) :
			backend_(backend), native_reads_(nativeReads), snapshot_(backend.openSnapshot()), read_session_(std::move(memory), utils::OwnedAllocationScope::owner()) {
                if (const auto *root = backend_.verifiedScanRoot(snapshot_.metadataSnapshot())) scan_root_.emplace(*root);
            }

        std::optional<EntityIdCeilings> pinnedEntityBounds() const override {
            const auto &s = snapshot_.superblock();
            return EntityIdCeilings{s.next_logical_node_id, s.next_logical_edge_id};
        }

        void enableCoveredControl(uint64_t indexId, size_t maximumEdges, size_t maximumMetadataPages,
            std::shared_ptr<std::pmr::memory_resource> memory, const CancellationCheckpoint *cancellation) {
            if (covered_ || !memory || !backend_.isReadOnly())
                throw std::invalid_argument("covered candidate control requires a read-only backend and private account");
            utils::OwnedAllocationScope scope(memory);
            utils::OwnedHeapReservation frontier(memory, 65536U), boundary(memory);
            const auto report = CoveredAdjacencyCandidate::verifyIntegrity(*backend_.btree_pages_, *backend_.native_entities_,
                *backend_.metadata_, snapshot_.metadataSnapshot(), indexId, maximumEdges, maximumMetadataPages,
                [&](size_t bytes) { boundary.set(bytes); }, cancellation);
            const bool empty = !backend_.metadata_->findIndexRootOptional(snapshot_.metadataSnapshot(), indexId);
            if (empty && report.edges)
                throw FormatException(FormatError::FERR_INVALID_STATE, "covered candidate control has no complete source tree");
            covered_.emplace(CoveredControl{indexId, empty, std::move(memory)});
            debug::PerfTrace::addValue("logical_graph.covered_candidate.setup_edges", int64_t(report.edges));
        }

		[[nodiscard]] bool queryScratchEnabled() const override {return backend_.nativeQueryScratchEnabled();}
		[[nodiscard]] std::unique_ptr<LogicalQueryScratchSession> openQueryScratchSession(size_t bytes,size_t fragments) const override {
			return const_cast<RelocatableStorageBackend &>(backend_).openNativeQueryScratchSession(bytes,fragments);
		}
        [[nodiscard]] std::unique_ptr<LogicalQueryScratchSession> openQueryScratchSession(size_t bytes, size_t fragments,
                std::shared_ptr<query::execution::detail::ResourceAccount> account) const override {
            return const_cast<RelocatableStorageBackend &>(backend_).openNativeQueryScratchSession(bytes, fragments, std::move(account));
        }

		[[nodiscard]] LogicalGraphNode readNode(uint64_t nodeId) const override {
				return readNodeShaped(nodeId, {.include_labels = true, .all_properties = true});
			}
			[[nodiscard]] LogicalGraphNode readNodeShaped(uint64_t nodeId, const EntityReadShape &shape) const override {
				return native_reads_.readNodeShaped(snapshot_.metadataSnapshot(), nodeId, shape, &sessionForRead());
			}
			[[nodiscard]] std::vector<LogicalGraphNode>
			readNodesShapedSorted(const std::span<const uint64_t> nodeIds, const EntityReadShape &shape) const override {
				return native_reads_.readNodesShapedSorted(snapshot_.metadataSnapshot(), nodeIds, shape, &sessionForRead());
			}
			[[nodiscard]] bool supportsShapedPropertyReadAdmission() const override { return true; }
			[[nodiscard]] std::vector<LogicalGraphNode>
			readNodesShapedSortedWithAdmission(std::span<const uint64_t> nodeIds, const EntityReadShape &shape,
					const std::function<void(size_t)> &admission) const override {
				if (!admission) throw std::invalid_argument("shaped Property admission callback must not be empty");
				return native_reads_.readNodesShapedSorted(snapshot_.metadataSnapshot(), nodeIds, shape, &sessionForRead(), &admission);
			}
			[[nodiscard]] std::vector<LogicalGraphEdge>
			readEdgesShapedSortedWithAdmission(std::span<const uint64_t> edgeIds, const EntityReadShape &shape,
					const std::function<void(size_t)> &admission) const override {
				if (!admission) throw std::invalid_argument("shaped Property admission callback must not be empty");
				return native_reads_.readEdgesShapedSorted(snapshot_.metadataSnapshot(), edgeIds, shape, &sessionForRead(), &admission);
			}
			[[nodiscard]] PropertyValue readNodeProperty(uint64_t nodeId, const std::string_view key) const override {
				#if defined(ZYX_ENABLE_STORAGE_TEST_HOOKS)
                debug::ScopedPropertyReadDiagnostic diagnosticScope(debug::PropertyDiagnosticStage::PDS_SELECTED);
#endif
                return native_reads_.readNodeProperty(snapshot_.metadataSnapshot(), nodeId, key, &sessionForRead());
			}
			[[nodiscard]] std::optional<bool> nodePropertyExists(uint64_t nodeId, const std::string_view key) const override {
				return native_reads_.nodePropertyExists(snapshot_.metadataSnapshot(), nodeId, key, &sessionForRead());
			}
			[[nodiscard]] bool supportsPropertyNonNullProbes() const override { return true; }
#if defined(ZYX_ENABLE_STORAGE_TEST_HOOKS) || (defined(ZYX_EXPERIMENTAL_BUDGETED_PRESENCE) && ZYX_EXPERIMENTAL_BUDGETED_PRESENCE)
			[[nodiscard]] bool nodePropertyIsNonNullWithOwner(uint64_t nodeId, std::string_view key,
					std::shared_ptr<std::pmr::memory_resource> owner) const override {
				if (!owner || !dynamic_cast<utils::UnmanagedAllocationResource *>(owner.get()))
					throw std::invalid_argument("presence probe requires an accounting owner");
				utils::OwnedHeapReservation standardBuffers(owner);
				utils::OwnedAllocationScope scope(std::move(owner));
				property_decode::AllocationScope standardScope(&standardBuffers, [](void *context, size_t bytes) {
					auto &credit = *static_cast<utils::OwnedHeapReservation *>(context);
					if (bytes > (std::numeric_limits<size_t>::max)() - credit.bytes())
						throw std::overflow_error("presence probe allocation accounting overflow");
					credit.set(credit.bytes() + bytes);
				});
				BudgetedPresenceScope budgetedPresence;
				// A local session prevents query-owned cache allocations from escaping
				// into the snapshot's longer-lived shared session.
				return native_reads_.nodePropertyExists(snapshot_.metadataSnapshot(), nodeId, key, nullptr, true);
			}
#endif
			[[nodiscard]] std::optional<bool> nodePropertyIsNonNull(uint64_t nodeId, const std::string_view key) const override {
#if defined(ZYX_ENABLE_STORAGE_TEST_HOOKS)
                debug::ScopedPropertyReadDiagnostic diagnosticScope(debug::PropertyDiagnosticStage::PDS_NONNULL);
#endif
				return native_reads_.nodePropertyExists(snapshot_.metadataSnapshot(), nodeId, key, &sessionForRead(), true);
			}


			[[nodiscard]] std::vector<PropertyValue>
			readNodePropertiesSorted(const std::span<const uint64_t> nodeIds, const std::string_view key) const override {
				#if defined(ZYX_ENABLE_STORAGE_TEST_HOOKS)
                debug::ScopedPropertyReadDiagnostic diagnosticScope(debug::PropertyDiagnosticStage::PDS_SELECTED);
#endif
                return native_reads_.readNodePropertiesSorted(snapshot_.metadataSnapshot(), nodeIds, key, &sessionForRead());
			}
			[[nodiscard]] std::vector<std::vector<PropertyValue>>
			readNodePropertyColumnsSorted(const std::span<const uint64_t> nodeIds,
																  const std::span<const std::string_view> keys) const override {
				#if defined(ZYX_ENABLE_STORAGE_TEST_HOOKS)
                debug::ScopedPropertyReadDiagnostic diagnosticScope(debug::PropertyDiagnosticStage::PDS_SELECTED);
#endif
                return native_reads_.readNodePropertyColumnsSorted(snapshot_.metadataSnapshot(), nodeIds, keys, &sessionForRead());
			}
			[[nodiscard]] bool supportsPropertyReadAdmission() const override { return true; }
			[[nodiscard]] bool supportsNodePropertyCellBatches() const override { return true; }
            [[nodiscard]] bool supportsResumableNodePropertyCells() const override { return true; }
			void readNodePropertyCellsSortedWithAdmission(std::span<const uint64_t> ids,
				std::span<const std::string_view> keys, const PropertyCellSink &sink,
				const std::function<void(size_t)> &admission) const override {
#if defined(ZYX_ENABLE_STORAGE_TEST_HOOKS)
                debug::ScopedPropertyReadDiagnostic diagnosticScope(debug::PropertyDiagnosticStage::PDS_SELECTED);
#endif
				if (!admission) throw std::invalid_argument("direct Property cells require admission");
				native_reads_.readEntityPropertyCellsSorted(snapshot_.metadataSnapshot(), EntityPropertyOwnerKind::EPOK_NODE, ids, keys,
					sink, &sessionForRead(), &admission);
			}
            [[nodiscard]] bool supportsResumableEdgePropertyCells() const override { return true; }
            void readEdgePropertyCellsSortedWithAdmission(std::span<const uint64_t> ids,
                std::span<const std::string_view> keys, const PropertyCellSink &sink,
                const std::function<void(size_t)> &admission) const override {
#if defined(ZYX_ENABLE_STORAGE_TEST_HOOKS)
                debug::ScopedPropertyReadDiagnostic diagnosticScope(debug::PropertyDiagnosticStage::PDS_SELECTED);
#endif
                if (!admission) throw std::invalid_argument("direct Edge Property cells require admission");
                native_reads_.readEntityPropertyCellsSorted(snapshot_.metadataSnapshot(), EntityPropertyOwnerKind::EPOK_EDGE,
                    ids, keys, sink, &sessionForRead(), &admission);
            }
            void readNodePropertyCellsWithScalarsSortedWithAdmission(std::span<const uint64_t> ids,
                std::span<const std::string_view> keys, const PropertyCellSink &sink,
                const PropertyScalarReadSink &scalars, const std::function<void(size_t)> &admission) const override {
#if defined(ZYX_ENABLE_STORAGE_TEST_HOOKS)
                debug::ScopedPropertyReadDiagnostic diagnosticScope(debug::PropertyDiagnosticStage::PDS_SELECTED);
#endif
                if (!sink || !scalars || !admission) throw std::invalid_argument("direct scalar cells require sinks and admission");
                native_reads_.readEntityPropertyCellsSorted(snapshot_.metadataSnapshot(), EntityPropertyOwnerKind::EPOK_NODE, ids, keys,
                    sink, &sessionForRead(), &admission, &scalars);
            }
            void readNodePropertyCellsWithViewsSortedWithAdmission(std::span<const uint64_t> ids,
                std::span<const std::string_view> keys, const PropertyCellSink &sink,
                const PropertyScalarReadSink &scalars, const PropertyTextReadSink &texts,
                const std::function<void(size_t)> &admission) const override {
#if defined(ZYX_ENABLE_STORAGE_TEST_HOOKS)
                debug::ScopedPropertyReadDiagnostic diagnosticScope(debug::PropertyDiagnosticStage::PDS_SELECTED);
#endif
                if (!sink || !scalars || !texts || !admission)
                    throw std::invalid_argument("typed Property cells require sinks and admission");
                native_reads_.readEntityPropertyCellsSorted(snapshot_.metadataSnapshot(), EntityPropertyOwnerKind::EPOK_NODE, ids, keys,
                    sink, &sessionForRead(), &admission, &scalars, &texts);
            }
            bool tryReadNodePropertyColumnBatchesSortedWithAdmission(std::span<const uint64_t> ids,
                std::span<const std::string_view> keys, const PropertyCellSink &values,
                const PropertyColumnBatchReadSinks &batches, const std::function<void(size_t)> &admission) const override {
#if defined(ZYX_ENABLE_STORAGE_TEST_HOOKS)
                debug::ScopedPropertyReadDiagnostic diagnosticScope(debug::PropertyDiagnosticStage::PDS_SELECTED);
#endif
                if (!values || !batches.scalars || !batches.texts || !admission)
                    throw std::invalid_argument("Property runs require sinks and admission");
                // These singleton fallbacks remain synchronous for complex,
                // native-field and unborrowable-page producer paths.
                const PropertyScalarReadSink scalar = [&](size_t row, size_t column, PropertyType type, uint64_t bits) {
                    batches.scalars(std::span(&row, 1U), column, type, std::span(&bits, 1U));
                };
                const PropertyTextReadSink text = [&](size_t row, size_t column, std::string_view value) {
                    batches.texts(std::span(&row, 1U), column, std::span(&value, 1U));
                };
                native_reads_.readEntityPropertyCellsSorted(snapshot_.metadataSnapshot(), EntityPropertyOwnerKind::EPOK_NODE, ids, keys,
                    values, &sessionForRead(), &admission, &scalar, &text, &batches);
                return true;
            }
			[[nodiscard]] std::vector<std::vector<PropertyValue>>
			readNodePropertyColumnsSortedWithAdmission(std::span<const uint64_t> nodeIds,
					std::span<const std::string_view> keys, const std::function<void(size_t)> &admission) const override {
#if defined(ZYX_ENABLE_STORAGE_TEST_HOOKS)
                debug::ScopedPropertyReadDiagnostic diagnosticScope(debug::PropertyDiagnosticStage::PDS_SELECTED);
#endif
				if (!admission) throw std::invalid_argument("Property admission callback must not be empty");
				return native_reads_.readNodePropertyColumnsSorted(snapshot_.metadataSnapshot(), nodeIds, keys,
						&sessionForRead(), &admission);
			}
			[[nodiscard]] std::vector<std::vector<PropertyValue>>
			readEdgePropertyColumnsSortedWithAdmission(std::span<const uint64_t> edgeIds,
					std::span<const std::string_view> keys, const std::function<void(size_t)> &admission) const override {
				if (!admission) throw std::invalid_argument("Property admission callback must not be empty");
				return native_reads_.readEdgePropertyColumnsSorted(snapshot_.metadataSnapshot(), edgeIds, keys,
						&sessionForRead(), &admission);
			}
			[[nodiscard]] bool nodeHasLabels(uint64_t nodeId,
													 const std::vector<std::string> &labels) const override {
				return native_reads_.nodeHasLabels(snapshot_.metadataSnapshot(), nodeId, labels, &sessionForRead());
			}
			[[nodiscard]] std::vector<bool> readNodeLabelMatchesSorted(
					std::span<const uint64_t> nodeIds, const std::vector<std::string> &labels) const override {
				return native_reads_.readNodeLabelMatchesSorted(snapshot_.metadataSnapshot(), nodeIds, labels, &sessionForRead());
			}
			[[nodiscard]] std::vector<bool> readNodeLabelsWithAdmission(
					std::span<const uint64_t> nodeIds, const std::vector<std::string> &labels,
					const std::function<void(size_t)> &admission) const override {
				return native_reads_.readNodeLabelMatchesSorted(snapshot_.metadataSnapshot(), nodeIds, labels,
						&sessionForRead(), &admission);
			}

			[[nodiscard]] EntityRef readNodeRef(uint64_t nodeId, const EntityReadShape &shape) const override {
				return native_reads_.readNodeRef(snapshot_.metadataSnapshot(), nodeId, shape, &sessionForRead());
			}
			void visitNodeRefsWithLabelMatches(size_t maximumRecords, const std::vector<std::string> &requiredLabels,
														  const std::function<bool(const EntityRef &, bool)> &visitor) const override {
				static_cast<void>(native_reads_.visitNodeRefsWithLabelMatchesUntil(
						snapshot_.metadataSnapshot(), maximumRecords, requiredLabels, visitor, &sessionForRead()));
			}

			void visitNodeRefsForLabelPredicate(size_t maximumRecords,
					const std::vector<std::string> &labels,
					const std::function<bool(const EntityRef &, bool)> &visitor) const override {
				auto canonical = labels;
				std::ranges::sort(canonical);
				canonical.erase(std::ranges::unique(canonical).begin(), canonical.end());
				if (backend_.visitNativeNodeLabelCandidates(snapshot_.metadataSnapshot(), canonical,
						maximumRecords, visitor, &sessionForRead()).has_value()) return;
				visitNodeRefsWithLabelMatches(maximumRecords, canonical, visitor);
			}


            [[nodiscard]] bool canReuseVerifiedColumnBatches() const override {
                return scan_root_ && backend_.verifiedScanRoot(snapshot_.metadataSnapshot());
            }

            [[nodiscard]] std::optional<bool> tryVisitNodeScanBatches(size_t maximumRecords,
                size_t maximumBatchRows, const std::vector<std::string> &labels,
                std::span<const std::string_view> keys, const NodeScanBatchVisitor &visitor,
                const std::function<void(size_t)> &admitBatch) const override {
                constexpr size_t maximumRows = 512U;
                if (!maximumRecords || !maximumBatchRows || maximumBatchRows > maximumRows ||
                    keys.empty() || !visitor || !admitBatch)
                    throw std::invalid_argument("native scan batch requires bounded rows, fields and callbacks");
                for (const auto key : keys) if (key.empty())
                    throw std::invalid_argument("native scan batch has an empty Property key");
                const auto validateFields = [&](std::span<const std::string_view> requestedFields) {
                    if (requestedFields.empty() || std::ranges::any_of(requestedFields,
                            [&](std::string_view field) { return std::ranges::find(keys, field) == keys.end(); }))
                        throw std::invalid_argument("native scan source has undeclared Property fields");
                };
                if (scan_root_ && backend_.verifiedScanRoot(snapshot_.metadataSnapshot())) {
                    constexpr size_t sourceBytes = 128U * 1024U;
                    admitBatch(sourceBytes);
                    // The parent admission owns this complete synchronous source;
                    // its child only subdivides that prepaid finite reservation.
                    auto workspace = std::make_shared<query::execution::MaterializedByteBudget>(sourceBytes - 4096U);
                    std::pmr::vector<uint64_t> tokens(size_t{0U}, workspace.get());
                    sessionForRead().bind(snapshot_.metadataSnapshot());
                    for (const auto &label : labels) {
                        std::optional<uint64_t> token;
                        if (const auto cached = sessionForRead().nodeLabelToken(label)) token = *cached;
                        else {
                            token = backend_.resolveNodeLabelName(snapshot_.metadataSnapshot(), label);
                            sessionForRead().putNodeLabelToken(label, token);
                        }
                        if (!token) return true;
                        tokens.push_back(*token);
                    }
                    std::ranges::sort(tokens);
                    tokens.erase(std::ranges::unique(tokens).begin(), tokens.end());
                    return CertifiedScanMembership::visit(*scan_root_, backend_.scanSourceIO(), *backend_.metadata_,
                        snapshot_.metadataSnapshot(), workspace, maximumRecords, maximumBatchRows, tokens,
                        [&](std::span<const uint64_t> ids, size_t examined, const ScanBatchReadGrant &grant) {
                            const NodeScanPropertySource source = [&](std::span<const uint64_t> requested,
                                std::span<const std::string_view> requestedFields,
                                const PropertyCellSink &values, const PropertyColumnBatchReadSinks &runs,
                                const std::function<void(size_t)> &admission) {
                                validateFields(requestedFields);
                                if (!values || !runs.scalars || !runs.texts || !admission)
                                    throw std::invalid_argument("certified scan requires typed sinks and admission");
                                size_t charged = sourceBytes;
                                const std::function<void(size_t)> boundedAdmission = [&](size_t bytes) {
                                    if (bytes > 1024U * 1024U - charged) throw LogicalGraphBufferPressure();
                                    admission(bytes); charged += bytes;
                                };
                                grant.read(requested, [&] {
                                    static_cast<void>(tryReadNodePropertyColumnBatchesSortedWithAdmission(
                                        requested, requestedFields, values, runs, boundedAdmission));
                                });
                            };
                            debug::PerfTrace::addValue("native_graph.read.stored_membership_scan_batches", 1);
                            return visitor(ids, examined, source);
                        });
                }
                // Both bounded arrays belong to this query's source reservation.
                // Admit before touching source data or invoking a consumer.
                admitBatch(2U * maximumRows * sizeof(uint64_t));
                std::array<uint64_t, maximumRows> ids{}, sortedIds{};
                size_t selected = 0U, examined = 0U;
                bool keepGoing = true;
                const auto flush = [&]() {
                    if (!examined) return keepGoing;
                    std::copy_n(ids.begin(), selected, sortedIds.begin());
                    std::sort(sortedIds.begin(), sortedIds.begin() + selected);
                    if (std::adjacent_find(sortedIds.begin(), sortedIds.begin() + selected) !=
                        sortedIds.begin() + selected)
                        throw std::runtime_error("native scan batch contains duplicate Node IDs");
                    const NodeScanPropertySource source = [&](std::span<const uint64_t> requested,
                                std::span<const std::string_view> requestedFields,
                        const PropertyCellSink &values, const PropertyColumnBatchReadSinks &runs,
                        const std::function<void(size_t)> &admission) {
                        validateFields(requestedFields);
                        if (!values || !runs.scalars || !runs.texts || !admission)
                            throw std::invalid_argument("native scan source requires typed sinks and admission");
                        uint64_t previous = 0U;
                        for (const auto id : requested) {
                            if (!id || id <= previous || !std::binary_search(sortedIds.begin(),
                                    sortedIds.begin() + selected, id))
                                throw std::invalid_argument("native scan source has foreign or unordered IDs");
                            previous = id;
                        }
                        size_t charged = 2U * maximumRows * sizeof(uint64_t);
                        const std::function<void(size_t)> boundedAdmission = [&](size_t bytes) {
                            constexpr size_t maximumSourceBytes = 1024U * 1024U;
                            if (bytes > maximumSourceBytes - charged)
                                throw LogicalGraphBufferPressure();
                            admission(bytes); charged += bytes;
                        };
                        static_cast<void>(tryReadNodePropertyColumnBatchesSortedWithAdmission(
                            requested, requestedFields, values, runs, boundedAdmission));
                    };
                    debug::PerfTrace::addValue("native_graph.read.certified_scan_batches", 1);
                    keepGoing = visitor(std::span(ids.data(), selected), examined, source);
                    selected = examined = 0U;
                    return keepGoing;
                };
                visitNodeRefsForLabelPredicate(maximumRecords, labels,
                    [&](const EntityRef &reference, bool matches) {
                        if (!reference.entity_id || reference.is_edge)
                            throw std::runtime_error("native scan batch contains an invalid Node reference");
                        ++examined;
                        if (matches) ids[selected++] = reference.entity_id;
                        return examined != maximumBatchRows || flush();
                    });
                if (keepGoing) flush();
                return keepGoing;
            }

			bool prepare(pintrial::Builder &t,std::stop_token stop)const override {
 const auto &pin=snapshot_.metadataSnapshot();

 if(stop.stop_requested()||!pin.isValid()||!pin.readContext())return false;
 backend_.requireOwnedSnapshot(snapshot_);
 // Scope only private cursors. The snapshot still owns its page cache.
 pintrial::Scratch verification(t.scratch.get());
 graph::utils::OwnedAllocationScope owned(t.scratch);
 NativeReadSession session(pin.readContext()->memoryOwner(),t.scratch);
 session.bind(pin);
 std::pmr::vector<uint64_t> words(t.mem.get()),ids(t.mem.get());
 std::pmr::vector<std::optional<EntityPageLocation>> locations(t.mem.get());
 ids.reserve(256);
 locations.resize(256);
 auto flush=[&]{
 if(ids.empty())return;
 backend_.requireOwnedSnapshot(snapshot_);
 auto out=std::span(locations).first(ids.size());
 backend_.metadata_->findNodePageLocationsSorted(pin,ids,out);
 for(size_t j=0;j<ids.size();++j)
   if(!out[j]||out[j]->entity_id!=ids[j])throw std::runtime_error("node verification mismatch");
 ids.clear();};
 uint64_t last=0;
 auto collect=[&](const EntityRef& r){
 if(t.built==1&&graph::debug::PerfTrace::areValuesEnabled())graph::debug::PerfTrace::addValue("membership.staged",1);
 if(stop.stop_requested())return false;
 auto id=r.entity_id;if(!id||r.is_edge||id<=last||id/64>=t.allowance||t.built>=16384)return false;
 last=id;
 if(id/64>=words.size()){
 size_t need=std::max<size_t>(id/64+1,words.size()*2);
 if(need>t.allowance||need>t.mem->availableWithParent()/8)return false;
 words.resize(need);
 }
 words[id/64]|=uint64_t(1)<<(id%64);ids.push_back(id);++t.built;
 if(ids.size()==256)flush();return true;};
 bool complete=native_reads_.visitNodeRefsUntil(pin,1000000,std::ref(collect),&session);
 if(graph::debug::PerfTrace::areValuesEnabled())graph::debug::PerfTrace::addValue("membership.private_peak",t.scratch->peakAdmitted());
 if(!complete)return false;
 flush();if(stop.stop_requested())return false; t.ctx=pin.readContext();t.pin=&pin;t.bits.swap(words);return true;
}
[[nodiscard]] bool containsNode(uint64_t nodeId) const override {
				return backend_.containsLogicalNode(snapshot_, nodeId, &sessionForRead());
			}
			[[nodiscard]] std::vector<bool> containsNodesSorted(std::span<const uint64_t> nodeIds) const override {
				if(active && nodeIds.size()==1 && nodeIds.front()!=0){
 const auto &p=snapshot_.metadataSnapshot();
 if(active->pin==&p&&p.isValid()&&p.readContext()&&active->ctx.lock()==p.readContext()&&active->has(nodeIds.front())){
 (void)backend_.containsLogicalNodesSorted(snapshot_,{},nullptr);
 sessionForRead().bind(p);
 if(graph::debug::PerfTrace::areValuesEnabled())graph::debug::PerfTrace::addValue("membership.hit",1);
 return std::vector<bool>(1,true);
 }}
 return backend_.containsLogicalNodesSorted(snapshot_, nodeIds, &sessionForRead());
			}

			[[nodiscard]] bool supportsNodeExistenceProbes() const override { return true; }

			[[nodiscard]] LogicalGraphEdge readEdge(uint64_t edgeId) const override {
				return readEdgeShaped(edgeId, {.include_type = true, .all_properties = true});
			}
			[[nodiscard]] LogicalGraphEdge readEdgeShaped(uint64_t edgeId, const EntityReadShape &shape) const override {
				return native_reads_.readEdgeShaped(snapshot_.metadataSnapshot(), edgeId, shape, &sessionForRead());
			}
			[[nodiscard]] std::vector<LogicalGraphEdge>
			readEdgesShapedSorted(const std::span<const uint64_t> edgeIds, const EntityReadShape &shape) const override {
				return native_reads_.readEdgesShapedSorted(snapshot_.metadataSnapshot(), edgeIds, shape, &sessionForRead());
			}
			[[nodiscard]] PropertyValue readEdgeProperty(uint64_t edgeId, const std::string_view key) const override {
				return native_reads_.readEdgeProperty(snapshot_.metadataSnapshot(), edgeId, key, &sessionForRead());
			}
			[[nodiscard]] std::optional<bool> edgePropertyExists(uint64_t edgeId, const std::string_view key) const override {
				return native_reads_.edgePropertyExists(snapshot_.metadataSnapshot(), edgeId, key, &sessionForRead());
			}
			[[nodiscard]] std::optional<bool> edgePropertyIsNonNull(uint64_t edgeId, const std::string_view key) const override {
				return native_reads_.edgePropertyExists(snapshot_.metadataSnapshot(), edgeId, key, &sessionForRead(), true);
			}


			[[nodiscard]] std::vector<PropertyValue>
			readEdgePropertiesSorted(const std::span<const uint64_t> edgeIds, const std::string_view key) const override {
				return native_reads_.readEdgePropertiesSorted(snapshot_.metadataSnapshot(), edgeIds, key, &sessionForRead());
			}
			[[nodiscard]] std::vector<std::vector<PropertyValue>>
			readEdgePropertyColumnsSorted(const std::span<const uint64_t> edgeIds,
																  const std::span<const std::string_view> keys) const override {
				return native_reads_.readEdgePropertyColumnsSorted(snapshot_.metadataSnapshot(), edgeIds, keys, &sessionForRead());
			}

			[[nodiscard]] EntityRef readEdgeRef(uint64_t edgeId, const EntityReadShape &shape) const override {
				return native_reads_.readEdgeRef(snapshot_.metadataSnapshot(), edgeId, shape, &sessionForRead());
			}

			[[nodiscard]] std::optional<std::vector<LogicalGraphNode>>
			findNodesByExactProperties(const std::vector<std::string> &labels,
											 const std::vector<std::pair<std::string, PropertyValue>> &properties,
											 size_t maximumNodes, size_t maximumPropertyEntries) const override {
				return backend_.findNativeNodesByExactProperties(snapshot_.metadataSnapshot(), labels, properties,
																					 maximumNodes, maximumPropertyEntries, &sessionForRead());
			}

			[[nodiscard]] std::optional<IndexCandidateBatch> findNodeCandidatesByExactProperties(
					const std::vector<std::string> &labels,
					const std::vector<std::pair<std::string, PropertyValue>> &properties, size_t maximumNodes,
					size_t maximumPropertyEntries) const override {
				return backend_.findNativeNodeCandidatesByExactProperties(snapshot_.metadataSnapshot(), labels, properties,
																					   maximumNodes, maximumPropertyEntries, &sessionForRead());
			}

			[[nodiscard]] bool supportsNativeExactNodeCandidates() const override { return true; }
			[[nodiscard]] std::optional<bool> visitNodeCandidatesByExactProperties(
					const std::vector<std::string> &labels,
					const std::vector<std::pair<std::string, PropertyValue>> &properties, size_t maximumNodes,
					size_t maximumPropertyEntries, const IndexCandidateBatchVisitor &visitor) const override {
				return backend_.visitNativeNodeCandidatesByExactProperties(snapshot_.metadataSnapshot(), labels, properties,
						maximumNodes, maximumPropertyEntries, visitor, &sessionForRead());
			}
			[[nodiscard]] std::optional<bool> visitNodeCandidatesByExactProperties(
					const std::vector<std::string> &labels,
					const std::vector<std::pair<std::string, PropertyValue>> &properties, size_t maximumNodes,
					size_t maximumPropertyEntries, size_t maximumCandidateBytes,
					const IndexCandidateBatchVisitor &visitor) const override {
				return backend_.visitNativeNodeCandidatesByExactProperties(snapshot_.metadataSnapshot(), labels, properties,
						maximumNodes, maximumPropertyEntries, visitor, &sessionForRead(), maximumCandidateBytes);
			}

			[[nodiscard]] std::optional<IndexCandidateBatch> findNodeCandidatesByPropertyRange(
					const std::vector<std::string> &labels, const LogicalGraphPropertyRange &range,
					size_t maximumNodes, size_t maximumPropertyEntries) const override {
				return backend_.findNativeNodeCandidatesByPropertyRange(snapshot_.metadataSnapshot(), labels, range,
						maximumNodes, maximumPropertyEntries, &sessionForRead());
			}

			[[nodiscard]] std::optional<IndexCandidateBatch> findNodeCandidatesByCompositePropertyRange(
					const std::vector<std::string> &labels, const LogicalGraphCompositePropertyRange &request,
					size_t maximumNodes, size_t maximumPropertyEntries) const override {
				return backend_.findNativeNodeCandidatesByCompositePropertyRange(snapshot_.metadataSnapshot(), labels, request,
						maximumNodes, maximumPropertyEntries, &sessionForRead());
			}

			[[nodiscard]] bool supportsNativeRangeNodeCandidates() const override { return true; }
			[[nodiscard]] std::optional<bool> visitNodeCandidatesByPropertyRange(
					const std::vector<std::string> &labels, const LogicalGraphPropertyRange &range, size_t maximumNodes,
					size_t maximumPropertyEntries, const IndexCandidateBatchVisitor &visitor) const override {
				return backend_.visitNativeNodeCandidatesByPropertyRange(snapshot_.metadataSnapshot(), labels, range,
						maximumNodes, maximumPropertyEntries, visitor, &sessionForRead());
			}
			[[nodiscard]] std::optional<bool> visitNodeCandidatesByPropertyRange(
					const std::vector<std::string> &labels, const LogicalGraphPropertyRange &range, size_t maximumNodes,
					size_t maximumPropertyEntries, size_t maximumCandidateBytes,
					const IndexCandidateBatchVisitor &visitor) const override {
				return backend_.visitNativeNodeCandidatesByPropertyRange(snapshot_.metadataSnapshot(), labels, range,
						maximumNodes, maximumPropertyEntries, visitor, &sessionForRead(), maximumCandidateBytes);
			}
			[[nodiscard]] std::optional<bool> visitNodeCandidatesByCompositePropertyRange(
					const std::vector<std::string> &labels, const LogicalGraphCompositePropertyRange &request,
					size_t maximumNodes, size_t maximumPropertyEntries,
					const IndexCandidateBatchVisitor &visitor) const override {
				return backend_.visitNativeNodeCandidatesByCompositePropertyRange(snapshot_.metadataSnapshot(), labels,
						request, maximumNodes, maximumPropertyEntries, visitor, &sessionForRead());
			}
			[[nodiscard]] std::optional<bool> visitNodeCandidatesByCompositePropertyRange(
					const std::vector<std::string> &labels, const LogicalGraphCompositePropertyRange &request,
					size_t maximumNodes, size_t maximumPropertyEntries, size_t maximumCandidateBytes,
					const IndexCandidateBatchVisitor &visitor) const override {
				return backend_.visitNativeNodeCandidatesByCompositePropertyRange(snapshot_.metadataSnapshot(), labels,
						request, maximumNodes, maximumPropertyEntries, visitor, &sessionForRead(), maximumCandidateBytes);
			}

			[[nodiscard]] std::optional<uint64_t> nativeSnapshotGeneration() const override {
				return snapshot_.metadataSnapshot().superblock().generation.value();
			}

			[[nodiscard]] std::optional<std::vector<LogicalGraphNode>>
			findNodesByPropertyRange(const std::vector<std::string> &labels, const LogicalGraphPropertyRange &range,
								 size_t maximumNodes, size_t maximumPropertyEntries) const override {
				return backend_.findNativeNodesByPropertyRange(snapshot_.metadataSnapshot(), labels, range, maximumNodes,
																				maximumPropertyEntries, &sessionForRead());
			}

			[[nodiscard]] std::optional<std::vector<LogicalGraphNode>> findNodesByCompositePropertyRange(
					const std::vector<std::string> &labels, const LogicalGraphCompositePropertyRange &request,
					size_t maximumNodes, size_t maximumPropertyEntries) const override {
				return backend_.findNativeNodesByCompositePropertyRange(snapshot_.metadataSnapshot(), labels, request,
																				maximumNodes, maximumPropertyEntries, &sessionForRead());
			}

			void visitNodes(size_t maximumRecords,
							const std::function<bool(const LogicalGraphNode &)> &visitor) const override {
				requireVisitor(visitor);
				static_cast<void>(native_reads_.visitNodesUntil(snapshot_.metadataSnapshot(), maximumRecords, visitor,
																												 &sessionForRead()));
			}

			void visitNodeRefs(size_t maximumRecords,
									const std::function<bool(const EntityRef &)> &visitor) const override {
				if (!visitor) {
					throw FormatException(FormatError::FERR_INVALID_HEADER,
										  "logical graph Node reference scan requires a visitor");
				}
				static_cast<void>(native_reads_.visitNodeRefsUntil(snapshot_.metadataSnapshot(), maximumRecords, visitor,
																						 &sessionForRead()));
			}

			[[nodiscard]] bool supportsNativeNodeRefScans() const override { return true; }

			[[nodiscard]] LogicalGraphNodePage scanNodesAfter(uint64_t afterNodeId, size_t maximumRecords,
																																					  size_t maximumMetadataPages) const override {
				if (maximumRecords == 0U || maximumMetadataPages == 0U) {
					throw FormatException(FormatError::FERR_INVALID_HEADER,
										  "logical graph resumable Node scan requires positive bounds");
				}
				return native_reads_.scanNodesAfter(snapshot_.metadataSnapshot(), afterNodeId, maximumRecords,
																																									 maximumMetadataPages, &sessionForRead());
			}

			[[nodiscard]] LogicalGraphNodePage scanNodesAfter(uint64_t afterNodeId, size_t maximumRecords,
																																					  size_t maximumMetadataPages,
																																					  const EntityReadShape &shape) const override {
				if (maximumRecords == 0U || maximumMetadataPages == 0U) {
					throw FormatException(FormatError::FERR_INVALID_HEADER,
												  "logical shaped Node scan requires positive bounds");
				}
				validateEntityReadShape(shape);
				return native_reads_.scanNodesAfter(snapshot_.metadataSnapshot(), afterNodeId, maximumRecords,
																																					 maximumMetadataPages, shape, &sessionForRead());
			}

		[[nodiscard]] LogicalGraphAdjacencyPage
		scanAdjacentEdges(uint64_t nodeId, LogicalGraphReadDirection direction,
							  std::optional<LogicalGraphAdjacencyContinuation> continuation,
							  size_t maximumRecords) const override {
				return native_reads_.scanAdjacentEdges(snapshot_.metadataSnapshot(), nodeId, direction,
																									 std::move(continuation), maximumRecords, &sessionForRead());
			}

			[[nodiscard]] bool supportsAdjacencyPropertyReadAdmission() const override { return true; }
			[[nodiscard]] LogicalGraphAdjacencyPage scanAdjacentEdgesWithPropertyAdmission(
				uint64_t nodeId, LogicalGraphReadDirection direction,
				std::optional<LogicalGraphAdjacencyContinuation> continuation, size_t maximumRecords,
				const std::function<void(size_t)> &admission) const override {
				if (!admission) throw std::invalid_argument("adjacency Property admission callback must not be empty");
				return native_reads_.scanAdjacentEdges(snapshot_.metadataSnapshot(), nodeId, direction,
					std::move(continuation), maximumRecords, &sessionForRead(), &admission);
			}

			[[nodiscard]] bool supportsAdjacencyReadAdmission() const override { return true; }
			[[nodiscard]] LogicalGraphAdjacencyPage scanAdjacentEdgesWithAdmission(
				uint64_t nodeId, LogicalGraphReadDirection direction,
				std::optional<LogicalGraphAdjacencyContinuation> continuation, size_t maximumRecords,
				const std::function<void(size_t)> &propertyAdmission,
				const std::function<void(size_t)> &bufferAdmission) const override {
				if (!propertyAdmission || !bufferAdmission) throw std::invalid_argument("adjacency admission callbacks must not be empty");
				return native_reads_.scanAdjacentEdges(snapshot_.metadataSnapshot(), nodeId, direction,
					std::move(continuation), maximumRecords, &sessionForRead(), &propertyAdmission, bufferAdmission);
			}

			[[nodiscard]] bool supportsAdjacencyTopologyBufferAdmission() const override { return true; }
			[[nodiscard]] LogicalGraphAdjacencyTopologyPage
			scanAdjacentEdgeTopologiesWithBufferAdmission(uint64_t nodeId, LogicalGraphReadDirection direction,
				std::optional<LogicalGraphAdjacencyContinuation> continuation, size_t maximumRecords,
				const std::function<void(size_t)> &admission) const override {
                if (covered_) {
                    if (!admission) throw std::invalid_argument("covered topology admission callback is empty");
                    return coveredTopologies(nodeId, direction, continuation, maximumRecords, admission);
                }
				return native_reads_.scanAdjacentEdgeTopologies(snapshot_.metadataSnapshot(), nodeId, direction,
					std::move(continuation), maximumRecords, &sessionForRead(), admission);
			}

			[[nodiscard]] LogicalGraphAdjacencyTopologyPage
				scanAdjacentEdgeTopologies(uint64_t nodeId, LogicalGraphReadDirection direction,
											std::optional<LogicalGraphAdjacencyContinuation> continuation,
											size_t maximumRecords) const override {
                if (covered_) return coveredTopologies(nodeId, direction, continuation, maximumRecords, {});
				return native_reads_.scanAdjacentEdgeTopologies(snapshot_.metadataSnapshot(), nodeId, direction,
																	 std::move(continuation), maximumRecords, &sessionForRead());
			}

			[[nodiscard]] LogicalGraphAdjacencyReferencePage
			scanAdjacentEdgeRefs(uint64_t nodeId, LogicalGraphReadDirection direction,
						 std::optional<LogicalGraphAdjacencyContinuation> continuation,
						 size_t maximumRecords) const override {
                if (covered_) return coveredReferences(nodeId, direction, continuation, maximumRecords, {});
				return native_reads_.scanAdjacentEdgeRefs(snapshot_.metadataSnapshot(), nodeId, direction,
																	 std::move(continuation), maximumRecords, &sessionForRead());
			}

			[[nodiscard]] bool supportsAdjacencyReferenceBufferAdmission() const override { return true; }
			[[nodiscard]] LogicalGraphAdjacencyReferencePage
			scanAdjacentEdgeRefsWithBufferAdmission(uint64_t nodeId, LogicalGraphReadDirection direction,
				std::optional<LogicalGraphAdjacencyContinuation> continuation, size_t maximumRecords,
				const std::function<void(size_t)> &admission) const override {
                if (covered_) {
                    if (!admission) throw std::invalid_argument("covered reference admission callback is empty");
                    return coveredReferences(nodeId, direction, continuation, maximumRecords, admission);
                }
				return native_reads_.scanAdjacentEdgeRefs(snapshot_.metadataSnapshot(), nodeId, direction,
					std::move(continuation), maximumRecords, &sessionForRead(), admission);
			}

			[[nodiscard]] bool supportsNativeAdjacentEdgeRefScans() const override { return true; }

			[[nodiscard]] bool supportsNativeAdjacentEdgeTopologyPages() const override { return true; }

			void visitEdges(size_t maximumRecords,
							const std::function<bool(const LogicalGraphEdge &)> &visitor) const override {
				requireVisitor(visitor);
				static_cast<void>(native_reads_.visitEdgesUntil(snapshot_.metadataSnapshot(), maximumRecords, visitor,
																												 &sessionForRead()));
			}

			void visitEdgeRefs(size_t maximumRecords,
									const std::function<bool(const EntityRef &)> &visitor) const override {
				if (!visitor) {
					throw FormatException(FormatError::FERR_INVALID_HEADER,
										  "logical graph Edge reference scan requires a visitor");
				}
				static_cast<void>(native_reads_.visitEdgeRefsUntil(snapshot_.metadataSnapshot(), maximumRecords, visitor,
																						 &sessionForRead()));
			}

			void visitEdgeRefsForTypePredicate(size_t maximumRecords, std::optional<uint64_t> typeToken,
					const std::function<bool(const EntityRef &)> &visitor) const override {
				if (typeToken.has_value() && backend_.visitNativeEdgeTypeCandidates(
						snapshot_.metadataSnapshot(), *typeToken, maximumRecords, visitor, &sessionForRead()).has_value()) return;
				visitEdgeRefs(maximumRecords, visitor);
			}

			[[nodiscard]] bool supportsNativeEdgeRefScans() const override { return true; }

			[[nodiscard]] bool supportsNativeRelationshipTypeTokens() const override { return true; }

			[[nodiscard]] std::optional<uint64_t>
			findRelationshipTypeToken(const std::string_view name) const override {
				if (name.empty()) {
					return std::nullopt;
				}
				sessionForRead().bind(snapshot_.metadataSnapshot());
				if (const auto cached = sessionForRead().relationshipTypeToken(name); cached.has_value()) {
					return *cached;
				}
				const std::optional<uint64_t> token = backend_.findRelationshipTypeTokenId(snapshot_, name);
				sessionForRead().putRelationshipTypeToken(name, token);
				return token;
			}

			[[nodiscard]] bool supportsPropertyPresenceProbes() const override { return true; }
			[[nodiscard]] bool supportsPropertyTokenResolution() const override { return true; }

			[[nodiscard]] std::optional<uint32_t> findPropertyToken(const std::string_view name) const override {
				return backend_.findPropertyKeyToken(snapshot_, name);
			}

			void visitEdgeTopologies(
					size_t maximumRecords, const std::function<bool(const LogicalGraphEdgeTopology &)> &visitor) const override {
				if (!visitor) {
					throw FormatException(FormatError::FERR_INVALID_HEADER,
									  "logical graph Edge topology scan requires a visitor");
				}
				static_cast<void>(
						native_reads_.visitEdgeTopologiesUntil(snapshot_.metadataSnapshot(), maximumRecords, visitor,
																																	 &sessionForRead()));
			}

			void visitAdjacentEdges(uint64_t nodeId, LogicalGraphReadDirection direction, size_t maximumEdges,
									const std::function<bool(const LogicalGraphEdge &)> &visitor) const override {
				requireVisitor(visitor);
				static_cast<void>(native_reads_.visitAdjacentEdgesUntil(snapshot_.metadataSnapshot(), nodeId, direction,
																															maximumEdges, visitor, &sessionForRead()));
			}

			void visitAdjacentEdgeTopologies(
					uint64_t nodeId, LogicalGraphReadDirection direction, size_t maximumEdges,
					const std::function<bool(const LogicalGraphEdgeTopology &)> &visitor) const override {
				if (!visitor) {
					throw FormatException(FormatError::FERR_INVALID_HEADER,
										  "logical graph adjacency topology scan requires a visitor");
				}
				static_cast<void>(native_reads_.visitAdjacentEdgeTopologiesUntil(snapshot_.metadataSnapshot(), nodeId,
																											 direction, maximumEdges, visitor, &sessionForRead()));
			}

			void visitAdjacentEdgeRefsForNodes(std::span<const uint64_t> nodeIds, LogicalGraphReadDirection direction,
												 size_t maximumEdges,
												 const std::function<bool(const EntityRef &)> &visitor) const override {
				if (!visitor) {
					throw FormatException(FormatError::FERR_INVALID_HEADER,
										  "logical graph batch adjacency reference scan requires a visitor");
				}
                if (covered_) { visitCoveredReferences(nodeIds, direction, maximumEdges, visitor, {}); return; }
				static_cast<void>(native_reads_.visitAdjacentEdgeRefsForNodesUntil(snapshot_.metadataSnapshot(), nodeIds,
																		 direction, maximumEdges, visitor, &sessionForRead()));
			}

			[[nodiscard]] bool supportsBatchAdjacencyReferenceBufferAdmission() const override { return true; }
			void visitAdjacentEdgeRefsForNodesWithBufferAdmission(std::span<const uint64_t> nodeIds,
				LogicalGraphReadDirection direction, size_t maximumEdges,
				const std::function<bool(const EntityRef &)> &visitor,
				const std::function<void(size_t)> &admission) const override {
                if (covered_) {
                    if (!admission) throw std::invalid_argument("covered batch admission callback is empty");
                    visitCoveredReferences(nodeIds, direction, maximumEdges, visitor, admission); return;
                }
				static_cast<void>(native_reads_.visitAdjacentEdgeRefsForNodesUntil(snapshot_.metadataSnapshot(), nodeIds,
					direction, maximumEdges, visitor, &sessionForRead(), admission));
			}

			[[nodiscard]] bool supportsNativeBatchAdjacentEdgeRefs() const override { return true; }

            [[nodiscard]] bool hasImmutableReadIdentity() const noexcept override { return true; }

			[[nodiscard]] std::optional<LogicalGraphMutationFence> mutationFence() const override {
				const Superblock &superblock = snapshot_.superblock();
				if (!superblock.database_id.isValid() || !superblock.generation.isValid()) { // ZYX_COV_EXCL_LINE:
					// SuperblockCodec rejects either invalid field before MetadataSnapshotPin is created.
					throw FormatException(FormatError::FERR_INVALID_STATE,
										  "relocatable logical snapshot has no valid optimistic mutation fence");
				}
				return backend_.resolvedLogicalGraphMutationFence(superblock);
			}

			[[nodiscard]] std::optional<LogicalGraphSchemaIdentity> bindingSchemaIdentity() const override {
				static_cast<void>(mutationFence()); // authenticates the pinned metadata identity
				return RelocatableStorageBackend::makeLogicalGraphSchemaIdentity(snapshot_.superblock());
			}

			[[nodiscard]] LogicalGraphVectorSearchResult
			searchLogicalVector(const LogicalGraphVectorSearchRequest &request) const override {
				return backend_.searchLogicalVector(snapshot_, request);
			}

			[[nodiscard]] std::optional<LogicalGraphVectorIndexDescriptor>
			describeLogicalVectorIndex(const LogicalGraphVectorSearchRequest &request) const override {
				return backend_.describeLogicalVectorIndex(snapshot_, request);
			}

			// The native exact scorer needs only the descriptor's label and vector.
			[[nodiscard]] EntityReadShape exactOverlayCandidateReadShape(
					const LogicalGraphVectorIndexDescriptor &index) const override {
				const auto token = findPropertyToken(index.property_key);
				if (!token.has_value()) return LogicalGraphVectorSearchSnapshot::exactOverlayCandidateReadShape(index);
				return {.include_labels = true, .property_tokens = {*token}};
			}

			[[nodiscard]] std::optional<LogicalGraphVectorSearchHit>
			scoreLogicalVectorExactOverlayCandidate(const LogicalGraphVectorSearchRequest &request,
													   const LogicalGraphVectorIndexDescriptor &index,
													   const LogicalGraphNode &node) const override {
				return backend_.scoreLogicalVectorExactOverlayCandidate(snapshot_, request, index, node);
			}

	private:
        struct CoveredControl { uint64_t index; bool empty; std::shared_ptr<std::pmr::memory_resource> memory; };
        std::optional<CoveredControl> covered_;
        [[nodiscard]] LogicalGraphAdjacencyTopologyPage coveredTopologies(uint64_t node,
            LogicalGraphReadDirection direction, std::optional<LogicalGraphAdjacencyContinuation> continuation,
            size_t maximumRecords, const std::function<void(size_t)> &admission) const {
            size_t referenceBytes = 0, typeBytes = 0;
            auto references = coveredReferences(node, direction, continuation, maximumRecords,
                [&](size_t bytes) { referenceBytes = bytes; if (admission) admission(bytes); });
            const auto multiply = [](size_t count, size_t width) {
                if (count > (std::numeric_limits<size_t>::max)() / width)
                    throw std::overflow_error("covered topology buffer size overflow");
                return count * width;
            };
            const auto add = [](size_t a, size_t b) { return utils::detail::addStandardHeapBytes(a, b); };
            const auto admit = [&](size_t bytes) { if (admission) admission(bytes); };
            LogicalGraphAdjacencyTopologyPage result;
            admit(add(referenceBytes, multiply(references.edges.size(), sizeof(LogicalGraphEdgeTopology))));
            result.edges.reserve(references.edges.size());
            const auto vectors = add(referenceBytes, multiply(result.edges.capacity(), sizeof(LogicalGraphEdgeTopology)));
            admit(vectors);
            const auto &pin = snapshot_.metadataSnapshot(); sessionForRead().bind(pin);
            for (const auto &edge : references.edges) {
                std::string type;
                if (edge.type_token) {
                    const auto nameAdmission = [&](size_t bytes) { admit(add(add(vectors, typeBytes), bytes)); };
                    const auto kind = NativeReadSession::TokenNameKind::TNK_RELATIONSHIP_TYPE;
                    bool remember = false;
                    if (auto cached = sessionForRead().tokenName(kind, edge.type_token, nameAdmission)) type = std::move(*cached);
                    else {
                        type = backend_.resolveRelationshipTypeTokenWithNameAdmission(pin, edge.type_token, nameAdmission);
                        remember = true;
                    }
                    if (type.empty()) throw FormatException(FormatError::FERR_INVALID_STATE, "covered topology has an unresolved relationship type");
                    if (remember) sessionForRead().putTokenName(kind, edge.type_token, type);
                }
                typeBytes = add(typeBytes, type.capacity()); admit(add(vectors, typeBytes));
                result.edges.push_back({edge.entity_id, edge.source_node_id, edge.target_node_id, std::move(type)});
            }
            result.continuation = references.continuation;
            std::vector<EntityRef>().swap(references.edges);
            admit(add(multiply(result.edges.capacity(), sizeof(LogicalGraphEdgeTopology)), typeBytes));
            debug::PerfTrace::addValue("logical_graph.covered_candidate.topology_pages", 1);
            return result;
        }
        void visitCoveredReferences(std::span<const uint64_t> nodes, LogicalGraphReadDirection direction,
            size_t maximum, const std::function<bool(const EntityRef &)> &visitor,
            const std::function<void(size_t)> &admission) const {
            if (nodes.empty() || !nodes.front() || !maximum || maximum == (std::numeric_limits<size_t>::max)() || !visitor ||
                !std::ranges::is_sorted(nodes) || std::ranges::adjacent_find(nodes) != nodes.end())
                throw FormatException(FormatError::FERR_INVALID_HEADER, "covered batch requires sorted unique Nodes, a finite bound and a visitor");
            size_t visited = 0;
            for (const auto node : nodes) {
                std::optional<LogicalGraphAdjacencyContinuation> continuation;
                do {
                    auto page = coveredReferences(node, direction, continuation,
                        (std::max)(size_t{1}, (std::min)(maximum - visited, size_t{64})), admission);
                    for (const auto &edge : page.edges) {
                        if (visited == maximum)
                            throw FormatException(FormatError::FERR_INVALID_STATE, "covered batch exceeds its total Edge bound");
                        ++visited;
                        if (!visitor(edge)) {
                            page = {}; if (admission) admission(0); return;
                        }
                    }
                    continuation = page.continuation; page = {};
                    if (admission) admission(0);
                } while (continuation);
            }
        }
        [[nodiscard]] LogicalGraphAdjacencyReferencePage coveredReferences(uint64_t node,
            LogicalGraphReadDirection direction, std::optional<LogicalGraphAdjacencyContinuation> continuation,
            size_t maximumRecords, const std::function<void(size_t)> &admission) const {
            const auto &control = *covered_;
            utils::OwnedAllocationScope scope(control.memory);
            utils::OwnedHeapReservation frontier(control.memory, 32768U), boundary(control.memory);
            const auto &pin = snapshot_.metadataSnapshot();
            if (!node || !maximumRecords || (direction != LogicalGraphReadDirection::LGRD_OUTGOING &&
                direction != LogicalGraphReadDirection::LGRD_INCOMING))
                throw std::invalid_argument("covered candidate reference scan requires a Node, direction and bound");
            if (continuation && (!continuation->previous_edge_id || continuation->next_edge_id <= continuation->previous_edge_id))
                throw std::invalid_argument("covered candidate continuation has an invalid Edge order");
            const auto diskDirection = direction == LogicalGraphReadDirection::LGRD_OUTGOING ?
                GlobalAdjacencyDirection::GAD_OUT : GlobalAdjacencyDirection::GAD_IN;
            const auto admitBoundary = [&](size_t bytes) { boundary.set(bytes); };
            if (control.empty) {
                static_cast<void>(backend_.native_entities_->readNode(pin, node));
                if (continuation) throw std::invalid_argument("empty covered candidate cannot resume adjacency");
                if (admission) admission(0);
                debug::PerfTrace::addValue("logical_graph.covered_candidate.reference_pages", 1);
                return {};
            }
            const auto identity = [&](uint64_t after, uint64_t first) {
                return AdjacencyTopologyIdentity{pin.superblock().database_id.value(), pin.superblock().generation.value(),
                    node, after, direction, first};
            };
            if (continuation) {
                // The logical continuation has no storage provenance. Prove its
                // previous member and exact next member against this pin, too.
                const auto prior = CoveredAdjacencyCandidate::scan(*backend_.btree_pages_, *backend_.native_entities_,
                    *backend_.metadata_, pin, control.index, diskDirection, node, 1,
                    continuation->previous_edge_id == 1U ? std::nullopt :
                        std::optional(identity(continuation->previous_edge_id - 1U, continuation->previous_edge_id)), admitBoundary);
                if (prior.topology.entries().empty() || prior.topology.entries().front().entity_id != continuation->previous_edge_id ||
                    !prior.continuation || prior.continuation->expected_first_edge_id != continuation->next_edge_id)
                    throw FormatException(FormatError::FERR_INVALID_STATE, "covered candidate did not resume an exact logical adjacency pair");
                debug::PerfTrace::addValue("logical_graph.covered_candidate.continuation_records", int64_t(prior.candidate_records));
            }
            const auto page = CoveredAdjacencyCandidate::scan(*backend_.btree_pages_, *backend_.native_entities_,
                *backend_.metadata_, pin, control.index, diskDirection, node, (std::min)(maximumRecords, size_t{64}),
                continuation ? std::optional(identity(continuation->previous_edge_id, continuation->next_edge_id)) : std::nullopt,
                admitBoundary);
            const auto entries = page.topology.entries();
            LogicalGraphAdjacencyReferencePage result;
            if (admission) admission(entries.size() * sizeof(EntityRef));
            result.edges.reserve(entries.size());
            if (admission) admission(result.edges.capacity() * sizeof(EntityRef));
            result.edges.insert(result.edges.end(), entries.begin(), entries.end());
            if (page.continuation) result.continuation = LogicalGraphAdjacencyContinuation{
                page.continuation->after_edge_id, page.continuation->expected_first_edge_id};
            debug::PerfTrace::addValue("logical_graph.covered_candidate.reference_pages", 1);
            debug::PerfTrace::addValue("logical_graph.covered_candidate.candidate_records", int64_t(page.candidate_records));
            return result;
        }

		const RelocatableStorageBackend &backend_;
		const PageBackedLogicalGraphReadAdapter &native_reads_;
			RelocatableReadSnapshot snapshot_;
		
 NativeReadSession& sessionForRead()const{
   if(active&&active->singleSlot){
     if(!active->session){
       auto owner=utils::OwnedAllocationScope::owner();
       if(!owner)throw std::logic_error("membership query requires owned allocation scope");
       active->session=std::shared_ptr<NativeReadSession>(new (owner) NativeReadSession(snapshot_.metadataSnapshot()));
     }
     return *static_cast<NativeReadSession*>(active->session.get());
   }
   return read_session_;
 }
 void resetTrial()override{active->session.reset();}
 mutable NativeReadSession read_session_;
        std::optional<VerifiedScanRoot> scan_root_;
	};

	static_assert(alignof(RelocatableLogicalGraphReadSnapshot) <= alignof(std::max_align_t));

	std::unique_ptr<LogicalGraphReadSnapshot> RelocatableStorageBackend::openLogicalGraphReadSnapshot() const {
		requireOpen();
		if (native_logical_graph_reads_ == nullptr) {
			throw std::logic_error("relocatable backend has no native logical graph reader");
		}
		return std::unique_ptr<RelocatableLogicalGraphReadSnapshot>(
			new (utils::OwnedAllocationScope::active() ? utils::OwnedAllocationScope::owner() : native_cache_memory_)
                RelocatableLogicalGraphReadSnapshot(*this, *native_logical_graph_reads_, native_cache_memory_));
	}

    std::unique_ptr<LogicalGraphReadSnapshot> RelocatableStorageBackend::openCoveredAdjacencyCandidateReadSnapshot(
        uint64_t indexId, size_t maximumEdges, size_t maximumEdgeMetadataPages,
        std::shared_ptr<std::pmr::memory_resource> memory, const CancellationCheckpoint *cancellation) const {
        requireOpen();
        if (!isReadOnly() || !memory || !native_logical_graph_reads_ || !btree_pages_ || !native_entities_)
            throw std::invalid_argument("covered candidate read control requires physical read-only native storage and an account");
        utils::OwnedAllocationScope scope(memory);
        auto snapshot = std::unique_ptr<RelocatableLogicalGraphReadSnapshot>(new (memory)
            RelocatableLogicalGraphReadSnapshot(*this, *native_logical_graph_reads_, native_cache_memory_));
        snapshot->enableCoveredControl(indexId, maximumEdges, maximumEdgeMetadataPages, std::move(memory), cancellation);
        return snapshot;
    }

	std::unique_ptr<LogicalGraphVectorSearchSnapshot>
	RelocatableStorageBackend::openLogicalGraphVectorSearchSnapshot() const {
		requireOpen();
		if (native_logical_graph_reads_ == nullptr) {
			throw std::logic_error("relocatable backend has no native logical graph reader");
		}
		return std::unique_ptr<RelocatableLogicalGraphReadSnapshot>(
			new (utils::OwnedAllocationScope::active() ? utils::OwnedAllocationScope::owner() : native_cache_memory_)
                RelocatableLogicalGraphReadSnapshot(*this, *native_logical_graph_reads_, native_cache_memory_));
	}

} // namespace graph::storage
