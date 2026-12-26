from pathlib import Path
p=Path('read_runtime/TraversalOperator.inc')
s=p.read_text()
def replace(old,new):
 global s
 assert s.count(old)==1,(old,s.count(old));s=s.replace(old,new)
replace('const auto visitDirection = [&](storage::LogicalGraphReadDirection adjacencyDirection) {','const auto visitDirection = [&](storage::LogicalGraphReadDirection adjacencyDirection) { a679::Stage scanStage(a679::Supply);')
replace('const auto flushReferences = [&]() {','const auto flushReferences = [&]() { a679::Stage targetStage(a679::Select);')
replace('MaterializedByteReservation expandedPropertyBytes(&state.shared.materialized_budget);','a679::Stage binding(a679::Bind);\n                                        if(a679::active)++a679::rowsBuilt;\n                                        MaterializedByteReservation expandedPropertyBytes(&state.shared.materialized_budget);')
replace('const auto page = reuse ? Page{} : readReferencePageBudgeted(state, sourceNodeId, adjacencyDirection, continuation, pageRecords, referenceBytes);','const auto page = reuse ? Page{} : [&] { a679::Stage read(a679::Read); return readReferencePageBudgeted(state, sourceNodeId, adjacencyDirection, continuation, pageRecords, referenceBytes); }();')
replace('for (const storage::EntityRef &reference: (reuse ? std::span<const Route>(routes) : std::span<const Route>(page.edges))) {','for (const storage::EntityRef &reference: (reuse ? std::span<const Route>(routes) : std::span<const Route>(page.edges))) {\n                                        if(a679::active)++a679::referenceCandidates;')
old='if (!visitor(std::move(expanded))) {'
at=s.index(old)
s=s[:at]+s[at:].replace(old,'if (![&] { a679::Stage emit(a679::Emit); return visitor(std::move(expanded)); }()) {',1)
p.write_text(s)
p=Path('read_runtime/PlanInspectionAndBatching.inc')
s=p.read_text();old='const auto acceptInput = [&](LogicalPlanReadRow row, MaterializedByteReservation charge) {'
assert s.count(old)==1;s=s.replace(old,old+' a679::Stage admission(a679::Input);')
p.write_text(s)
p=Path('stages.hpp');s=p.read_text().replace('Measure, PhaseCount','Measure, Read, Emit, Input, PhaseCount').replace('inline thread_local uint64_t directCandidates','inline thread_local uint64_t referenceCandidates{},directCandidates').replace('directCandidates=rowsBuilt','referenceCandidates=directCandidates=rowsBuilt');p.write_text(s)
p=Path('sdk.cpp');s=p.read_text().replace("<< a679::directFilteredPassed << '\\n'","<< a679::directFilteredPassed << ' ' << a679::referenceCandidates << '\\n'");p.write_text(s)
