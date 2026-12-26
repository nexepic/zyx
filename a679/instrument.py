from pathlib import Path
def replace(file,changes):
 p=Path('read_runtime',file+'.inc')
 s=p.read_text()
 prefix=''
 if file=='TraversalSupply':
  at=s.index('tryVisitDirectTraversal(');prefix,s=s[:at],s[at:]
 for old,new in changes:
  assert s.count(old)==1,(file,old,s.count(old))
  s=s.replace(old,new)
 p.write_text(prefix+s)
p=Path('LogicalPlanReadRuntime.cpp')
p.write_text('#include "stages.hpp"\n'+p.read_text().removeprefix('#include "stages.hpp"\n'))
replace('TraversalSupply',[
 ('const auto flushPending = [&]() {','const auto flushPending = [&]() { a679::Stage flushStage(a679::Select);'),
 ('const std::vector<bool> present = state.shared.snapshot.containsNodesSorted(sourceIds);','const std::vector<bool> present = [&] { a679::Stage source(a679::Source); return state.shared.snapshot.containsNodesSorted(sourceIds); }();'),
 ('selection.forEachSelected([&](const size_t index) {\n\t\t\t\t\tcheckGuard(state);','selection.forEachSelected([&](const size_t index) {\n                    a679::Stage bind(a679::Bind);\n                    if(a679::active)++a679::rowsBuilt;\n\t\t\t\t\tcheckGuard(state);'),
 ('SelectionVector selection(pending.size(), &selectionMemory);','SelectionVector selection(pending.size(), &selectionMemory);\n                if(a679::active)a679::directFilteredCandidates+=pending.size();'),
 ('// Sorted source columns have been destroyed; reordered copies retain their own reservation.','if(a679::active)a679::directFilteredPassed+=selection.selectedCount();\n                // Sorted source columns have been destroyed; reordered copies retain their own reservation.'),
 ('state.shared.snapshot.readNodeLabelMatchesSorted(targetIds, traversal.getTargetLabels());','[&] { a679::Stage labels(a679::Labels); return state.shared.snapshot.readNodeLabelMatchesSorted(targetIds, traversal.getTargetLabels()); }();'),
 ('const size_t edgeVisitBound = checkedSizeAdd(state.shared.bounds.maximum_edge_records, 1U,','a679::Stage supply(a679::Supply);\n            const size_t edgeVisitBound = checkedSizeAdd(state.shared.bounds.maximum_edge_records, 1U,'),
 ('validateEdge(edge);\n\t\t\t\tif (edgeRecords','validateEdge(edge);\n                if(a679::active)++a679::directCandidates;\n\t\t\t\tif (edgeRecords')
])
replace('ExecutionStateAndBudgets',[
 ('void checkGuard(const ExecutionState &state) {','void checkGuard(const ExecutionState &state) {\n            if(a679::active)++a679::stats[a679::current].checked;'),
 ('void checkGuardNow(const ExecutionState &state) {','void checkGuardNow(const ExecutionState &state) {\n            if(a679::active)++a679::stats[a679::current].nowChecked;'),
 ('size_t logicalReadRowBytes(const LogicalPlanReadRow &row, const QueryContext *context = nullptr) {','size_t logicalReadRowBytes(const LogicalPlanReadRow &row, const QueryContext *context = nullptr) {\n            if(a679::active)++a679::stats[a679::current].rowBytes;')
])
replace('PlanInspectionAndBatching',[
 ('flush = [&]() {','flush = [&]() { a679::Stage prefetch(a679::Prefetch);'),
 ('const size_t bitmapBytes = selectionPredicate ? SelectionVector::requiredStorageBytes(rows.size()) : 0U;','a679::Stage handoff(a679::Handoff);\n                    if(a679::active)a679::batchRows+=rows.size();\n                    const size_t bitmapBytes = selectionPredicate ? SelectionVector::requiredStorageBytes(rows.size()) : 0U;'),
 ('if (!selectionPredicate(rows.values()[index], state)) {','if (![&] { a679::Stage predicate(a679::Predicate); return selectionPredicate(rows.values()[index], state); }()) {'),
 ('if (!includes(index)) { rows.discardBack(); continue; }','if (!includes(index)) { a679::Stage drop(a679::Cleanup); if(a679::active)++a679::rejected; rows.discardBack(); continue; }'),
 ('auto charged = rows.popBackCharged();','auto charged = rows.popBackCharged();\n                            if(a679::active)++a679::delivered;')
])
replace('AggregateOperator',[
 ('ScopedBoundInputs scopedInputs(state, boundInputs, row);\n\t\t\t\t\t\tif (countOnlyAggregate)','a679::Stage aggregation(a679::Aggregate);\n                        ScopedBoundInputs scopedInputs(state, boundInputs, row);\n\t\t\t\t\t\tif (countOnlyAggregate)')
])
