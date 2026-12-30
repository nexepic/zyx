		[[nodiscard]] bool visitOperator(const logical::LogicalOperator &op, ExecutionState &state,
										 const InternalVisitor &visitor,
										 const ChargedRowVisitor *chargedReceiver = nullptr,
										 const NodeColumnReceiver *columnReceiver = nullptr);

		struct BatchableEntityPropertyPredicate {
			std::string variable;
			std::string key;
		};

		struct BatchableEntityMetadataPredicate {
			std::string variable;
			std::string function;
		};

		void appendBatchableEntityPropertyPredicate(std::vector<BatchableEntityPropertyPredicate> &result,
													BatchableEntityPropertyPredicate candidate) {
			const bool duplicate = std::ranges::any_of(result, [&](const auto &existing) {
				return existing.variable == candidate.variable && existing.key == candidate.key;
			});
			if (!duplicate) {
				result.push_back(std::move(candidate));
			}
		}

		void appendBatchableEntityMetadataPredicate(std::vector<BatchableEntityMetadataPredicate> &result,
													BatchableEntityMetadataPredicate candidate) {
			const bool duplicate = std::ranges::any_of(result, [&](const auto &existing) {
				return existing.variable == candidate.variable && existing.function == candidate.function;
			});
			if (!duplicate) {
				result.push_back(std::move(candidate));
			}
		}

		void appendCompleteEntityVariable(std::vector<std::string> &result, std::string_view variable) {
			if (variable.empty() || std::ranges::find(result, variable) != result.end()) {
				return;
			}
			result.emplace_back(variable);
		}

		// Scoped list bindings only shadow outer entities inside their bodies;
		// source lists and REDUCE initializers still evaluate in the outer scope.
		// Track exclusions separately from allowed pattern bindings, since the
		// latter also enforce selected-only shape safety for properties()/keys().
		// Identify expression shapes that require the complete Entity payload.  This
		// is deliberately separate from selected-column discovery: a Sort or Project
		// may contain both a safe scalar Property and `properties(n)`/`n{.*}`.  The
		// caller can then materialize the complete bindings once per bounded batch
		// without disabling the selected-column work for sibling expressions.
		[[nodiscard]] bool
		collectCompleteEntityVariables(const expressions::Expression &expression, std::vector<std::string> &result,
									   const std::unordered_set<std::string> *allowedVariables = nullptr,
									   const std::unordered_set<std::string> *shadowedVariables = nullptr) {
			using ExpressionType = expressions::ExpressionType;
			const auto collectNested = [&](const expressions::Expression *nested) {
				return nested == nullptr ||
					   collectCompleteEntityVariables(*nested, result, allowedVariables, shadowedVariables);
			};
			switch (expression.getExpressionType()) {
				case ExpressionType::LITERAL:
				case ExpressionType::VARIABLE_REFERENCE:
				case ExpressionType::PROPERTY_ACCESS:
				case ExpressionType::PARAMETER:
				case ExpressionType::SHORTEST_PATH:
					return true;
				case ExpressionType::EXPR_LIST_LITERAL: {
					const auto &list = static_cast<const expressions::ListLiteralExpression &>(expression);
					if (list.isStatic()) {
						return true;
					}
					bool complete = true;
					for (const auto &element: list.getElements()) {
						complete = collectNested(element.get()) && complete;
					}
					return complete;
				}
				case ExpressionType::LIST_COMPREHENSION: {
					const auto &comprehension =
							static_cast<const expressions::ListComprehensionExpression &>(expression);
					const bool listComplete = collectNested(comprehension.getListExpr());
					auto scopedVariables =
							shadowedVariables == nullptr ? std::unordered_set<std::string>{} : *shadowedVariables;
					scopedVariables.insert(comprehension.getVariable());
					const auto collectScoped = [&](const expressions::Expression *nested) {
						return nested == nullptr ||
							   collectCompleteEntityVariables(*nested, result, allowedVariables, &scopedVariables);
					};
					const bool whereComplete = collectScoped(comprehension.getWhereExpr());
					const bool mapComplete = collectScoped(comprehension.getMapExpr());
					return listComplete && whereComplete && mapComplete;
				}
				case ExpressionType::EXPR_REDUCE: {
					const auto &reduce = static_cast<const expressions::ReduceExpression &>(expression);
					const bool initialComplete = collectNested(reduce.getInitialExpr());
					const bool listComplete = collectNested(reduce.getListExpr());
					auto scopedVariables =
							shadowedVariables == nullptr ? std::unordered_set<std::string>{} : *shadowedVariables;
					scopedVariables.insert(reduce.getVariable());
					scopedVariables.insert(reduce.getAccumulator());
					const bool bodyComplete = reduce.getBodyExpr() == nullptr ||
											  collectCompleteEntityVariables(*reduce.getBodyExpr(), result,
																			 allowedVariables, &scopedVariables);
					return initialComplete && listComplete && bodyComplete;
				}
				case ExpressionType::EXPR_QUANTIFIER_FUNCTION: {
					const auto &quantifier = static_cast<const expressions::QuantifierFunctionExpression &>(expression);
					const bool listComplete = collectNested(quantifier.getListExpression());
					auto scopedVariables =
							shadowedVariables == nullptr ? std::unordered_set<std::string>{} : *shadowedVariables;
					scopedVariables.insert(quantifier.getVariable());
					const bool whereComplete = quantifier.getWhereExpression() == nullptr ||
											   collectCompleteEntityVariables(*quantifier.getWhereExpression(), result,
																			  allowedVariables, &scopedVariables);
					return listComplete && whereComplete;
				}
				case ExpressionType::BINARY_OP: {
					const auto &binary = static_cast<const expressions::BinaryOpExpression &>(expression);
					if (binary.getLeft() == nullptr || binary.getRight() == nullptr) {
						return false;
					}
					const bool leftComplete = collectNested(binary.getLeft());
					const bool rightComplete = collectNested(binary.getRight());
					return leftComplete && rightComplete;
				}
				case ExpressionType::UNARY_OP: {
					const auto &unary = static_cast<const expressions::UnaryOpExpression &>(expression);
					return unary.getOperand() != nullptr && collectNested(unary.getOperand());
				}
				case ExpressionType::FUNCTION_CALL: {
					const auto &function = static_cast<const expressions::FunctionCallExpression &>(expression);
					const std::string functionName = lowerCase(function.getFunctionName());
					if (functionName == "properties" || functionName == "keys") {
						if (function.getArguments().size() != 1U) {
							return false;
						}
						const auto *reference = dynamic_cast<const expressions::VariableReferenceExpression *>(
								function.getArguments().front().get());
						if (reference == nullptr || reference->hasProperty() || reference->getVariableName().empty()) {
							return false;
						}
						if ((allowedVariables == nullptr || allowedVariables->contains(reference->getVariableName())) &&
							(shadowedVariables == nullptr ||
							 !shadowedVariables->contains(reference->getVariableName()))) {
							appendCompleteEntityVariable(result, reference->getVariableName());
						}
						return true;
					}
					bool complete = true;
					for (const auto &argument: function.getArguments()) {
						complete = collectNested(argument.get()) && complete;
					}
					return complete;
				}
				case ExpressionType::IN_LIST: {
					const auto &in = static_cast<const expressions::InExpression &>(expression);
					const bool valueComplete = collectNested(in.getValue());
					const bool listComplete = !in.hasDynamicList() || collectNested(in.getListExpression());
					return valueComplete && listComplete;
				}
				case ExpressionType::IS_NULL: {
					const auto &isNullExpression = static_cast<const expressions::IsNullExpression &>(expression);
					return collectNested(isNullExpression.getExpression());
				}
				case ExpressionType::MAP_PROJECTION: {
					const auto &projection = static_cast<const expressions::MapProjectionExpression &>(expression);
					if (projection.isMapLiteral()) {
						bool complete = true;
						for (const auto &item: projection.getItems()) {
							if (item.type == expressions::MapProjectionItemType::MPROP_PROPERTY ||
								item.type == expressions::MapProjectionItemType::MPROP_ALL_PROPERTIES) {
								complete = false;
								continue;
							}
							complete = collectNested(item.expression.get()) && complete;
						}
						return complete;
					}
					if (projection.getVariable().empty()) {
						return false;
					}
					const bool variableAllowed =
							(allowedVariables == nullptr || allowedVariables->contains(projection.getVariable())) &&
							(shadowedVariables == nullptr || !shadowedVariables->contains(projection.getVariable()));
					bool complete = true;
					for (const auto &item: projection.getItems()) {
						if (item.type == expressions::MapProjectionItemType::MPROP_ALL_PROPERTIES) {
							if (variableAllowed) {
								appendCompleteEntityVariable(result, projection.getVariable());
							}
							continue;
						}
						if (item.type == expressions::MapProjectionItemType::MPROP_LITERAL) {
							complete = collectNested(item.expression.get()) && complete;
						}
					}
					return complete;
				}
				case ExpressionType::CASE_EXPRESSION: {
					const auto &caseExpression = static_cast<const expressions::CaseExpression &>(expression);
					bool complete = collectNested(caseExpression.getComparisonExpression());
					for (const auto &branch: caseExpression.getBranches()) {
						const bool whenComplete = collectNested(branch.whenExpression.get());
						const bool thenComplete = collectNested(branch.thenExpression.get());
						complete = whenComplete && thenComplete && complete;
					}
					return collectNested(caseExpression.getElseExpression()) && complete;
				}
				case ExpressionType::LIST_SLICE: {
					const auto &slice = static_cast<const expressions::ListSliceExpression &>(expression);
					const bool listComplete = collectNested(slice.getList());
					const bool startComplete = collectNested(slice.getStart());
					const bool endComplete = collectNested(slice.getEnd());
					return listComplete && startComplete && endComplete;
				}
				case ExpressionType::EXPR_PATTERN_COMPREHENSION: {
					const auto &pattern = static_cast<const expressions::PatternComprehensionExpression &>(expression);
					if (pattern.getMapExpression() == nullptr)
						return false;
					auto scopedVariables =
							shadowedVariables == nullptr ? std::unordered_set<std::string>{} : *shadowedVariables;
					if (!pattern.getTargetVar().empty())
						scopedVariables.insert(pattern.getTargetVar());
					if (!pattern.getRelationshipVar().empty())
						scopedVariables.insert(pattern.getRelationshipVar());
					const bool whereComplete = pattern.getWhereExpression() == nullptr ||
											   collectCompleteEntityVariables(*pattern.getWhereExpression(), result,
																			  allowedVariables, &scopedVariables);
					const bool mapComplete = collectCompleteEntityVariables(*pattern.getMapExpression(), result,
																			allowedVariables, &scopedVariables);
					return whereComplete && mapComplete;
				}
				case ExpressionType::EXPR_EXISTS: {
					const auto &exists = static_cast<const expressions::ExistsExpression &>(expression);
					auto scopedVariables =
							shadowedVariables == nullptr ? std::unordered_set<std::string>{} : *shadowedVariables;
					if (!exists.getTargetVar().empty())
						scopedVariables.insert(exists.getTargetVar());
					return exists.getWhereExpression() == nullptr ||
						   collectCompleteEntityVariables(*exists.getWhereExpression(), result, allowedVariables,
														  &scopedVariables);
				}
			}
			return false;
		}

		// Keep complete-Entity prefetch for safe expression fragments when another
		// fragment owns a nested graph scope that this outer-row collector cannot
		// analyze. The recursive collector never enters those scopes, so partial
		// discoveries from supported siblings remain safe to batch.
		[[nodiscard]] std::vector<std::string>
		selectBatchableCompleteEntityVariables(const std::vector<const expressions::Expression *> &candidates,
											   const std::unordered_set<std::string> *allowedVariables = nullptr) {
			std::vector<std::string> result;
			for (const expressions::Expression *candidate: candidates) {
				if (candidate == nullptr) {
					return {};
				}
				std::vector<std::string> expressionVariables;
				static_cast<void>(collectCompleteEntityVariables(*candidate, expressionVariables, allowedVariables));
				for (const std::string &variable: expressionVariables) {
					appendCompleteEntityVariable(result, variable);
				}
			}
			return result;
		}

		[[nodiscard]] bool collectBatchableEntityPropertyPredicates(
				const expressions::Expression &expression, std::vector<BatchableEntityPropertyPredicate> &result,
				const std::unordered_set<std::string> *allowedVariables = nullptr,
				std::vector<BatchableEntityMetadataPredicate> *metadataResult = nullptr,
				const std::unordered_set<std::string> *shadowedVariables = nullptr) {
			using ExpressionType = expressions::ExpressionType;
			const auto collectNested = [&](const expressions::Expression *nested) {
				return nested == nullptr || collectBatchableEntityPropertyPredicates(*nested, result, allowedVariables,
																					 metadataResult, shadowedVariables);
			};
			if (expression.getExpressionType() == ExpressionType::PROPERTY_ACCESS) {
				const auto &reference = static_cast<const expressions::VariableReferenceExpression &>(expression);
				if (!reference.hasProperty() || reference.getVariableName().empty() ||
					reference.getPropertyName().empty()) {
					return false;
				}
				if ((allowedVariables != nullptr && !allowedVariables->contains(reference.getVariableName())) ||
					(shadowedVariables != nullptr && shadowedVariables->contains(reference.getVariableName()))) {
					// Pattern-local target/relationship bindings are populated only while
					// visiting a candidate. They remain on the semantic evaluator path;
					// outer-row properties can still be prefetched safely.
					return true;
				}
				appendBatchableEntityPropertyPredicate(result,
													   {reference.getVariableName(), reference.getPropertyName()});
				return true;
			}
			if (expression.getExpressionType() == ExpressionType::VARIABLE_REFERENCE) {
				// A scalar binding does not require a storage read. Treat it as a
				// batchable leaf so comprehensions can still prefetch outer entity
				// properties used alongside the scoped scalar.
				const auto &reference = static_cast<const expressions::VariableReferenceExpression &>(expression);
				return !reference.hasProperty();
			}
			if (expression.getExpressionType() == ExpressionType::SHORTEST_PATH)
				return true;
			if (expression.getExpressionType() == ExpressionType::LITERAL ||
				expression.getExpressionType() == ExpressionType::PARAMETER) {
				return true;
			}
			if (expression.getExpressionType() == ExpressionType::EXPR_LIST_LITERAL) {
				const auto &list = static_cast<const expressions::ListLiteralExpression &>(expression);
				if (list.isStatic()) {
					return true;
				}
				for (const auto &element: list.getElements()) {
					if (!collectNested(element.get())) {
						return false;
					}
				}
				return true;
			}
			if (expression.getExpressionType() == ExpressionType::LIST_COMPREHENSION) {
				const auto &comprehension = static_cast<const expressions::ListComprehensionExpression &>(expression);
				auto scopedVariables =
						shadowedVariables == nullptr ? std::unordered_set<std::string>{} : *shadowedVariables;
				scopedVariables.insert(comprehension.getVariable());
				const auto collectScoped = [&](const expressions::Expression *nested) {
					return nested == nullptr ||
						   collectBatchableEntityPropertyPredicates(*nested, result, allowedVariables, metadataResult,
																	&scopedVariables);
				};
				return collectNested(comprehension.getListExpr()) && collectScoped(comprehension.getWhereExpr()) &&
					   collectScoped(comprehension.getMapExpr());
			}
			if (expression.getExpressionType() == ExpressionType::EXPR_REDUCE) {
				const auto &reduce = static_cast<const expressions::ReduceExpression &>(expression);
				auto scopedVariables =
						shadowedVariables == nullptr ? std::unordered_set<std::string>{} : *shadowedVariables;
				scopedVariables.insert(reduce.getVariable());
				scopedVariables.insert(reduce.getAccumulator());
				return collectNested(reduce.getInitialExpr()) && collectNested(reduce.getListExpr()) &&
					   (reduce.getBodyExpr() == nullptr ||
						collectBatchableEntityPropertyPredicates(*reduce.getBodyExpr(), result, allowedVariables,
																 metadataResult, &scopedVariables));
			}
			if (expression.getExpressionType() == ExpressionType::EXPR_QUANTIFIER_FUNCTION) {
				const auto &quantifier = static_cast<const expressions::QuantifierFunctionExpression &>(expression);
				auto scopedVariables =
						shadowedVariables == nullptr ? std::unordered_set<std::string>{} : *shadowedVariables;
				scopedVariables.insert(quantifier.getVariable());
				return collectNested(quantifier.getListExpression()) &&
					   (quantifier.getWhereExpression() == nullptr ||
						collectBatchableEntityPropertyPredicates(*quantifier.getWhereExpression(), result,
																 allowedVariables, metadataResult, &scopedVariables));
			}
			if (expression.getExpressionType() == ExpressionType::EXPR_PATTERN_COMPREHENSION) {
				const auto &pattern = static_cast<const expressions::PatternComprehensionExpression &>(expression);
				if (pattern.getMapExpression() == nullptr)
					return false;
				auto scopedVariables =
						shadowedVariables == nullptr ? std::unordered_set<std::string>{} : *shadowedVariables;
				if (!pattern.getTargetVar().empty())
					scopedVariables.insert(pattern.getTargetVar());
				if (!pattern.getRelationshipVar().empty())
					scopedVariables.insert(pattern.getRelationshipVar());
				const auto collectScoped = [&](const expressions::Expression *nested) {
					return nested == nullptr ||
						   collectBatchableEntityPropertyPredicates(*nested, result, allowedVariables, metadataResult,
																	&scopedVariables);
				};
				return collectScoped(pattern.getWhereExpression()) && collectScoped(pattern.getMapExpression());
			}
			if (expression.getExpressionType() == ExpressionType::EXPR_EXISTS) {
				const auto &exists = static_cast<const expressions::ExistsExpression &>(expression);
				auto scopedVariables =
						shadowedVariables == nullptr ? std::unordered_set<std::string>{} : *shadowedVariables;
				if (!exists.getTargetVar().empty())
					scopedVariables.insert(exists.getTargetVar());
				return exists.getWhereExpression() == nullptr ||
					   collectBatchableEntityPropertyPredicates(*exists.getWhereExpression(), result, allowedVariables,
																metadataResult, &scopedVariables);
			}
			if (expression.getExpressionType() == ExpressionType::BINARY_OP) {
				const auto &binary = static_cast<const expressions::BinaryOpExpression &>(expression);
				return binary.getLeft() != nullptr && binary.getRight() != nullptr && collectNested(binary.getLeft()) &&
					   collectNested(binary.getRight());
			}
			if (expression.getExpressionType() == ExpressionType::UNARY_OP) {
				const auto &unary = static_cast<const expressions::UnaryOpExpression &>(expression);
				return unary.getOperand() != nullptr && collectNested(unary.getOperand());
			}
			if (expression.getExpressionType() == ExpressionType::FUNCTION_CALL) {
				const auto &function = static_cast<const expressions::FunctionCallExpression &>(expression);
				const std::string functionName = lowerCase(function.getFunctionName());
				if (metadataResult != nullptr && (functionName == "labels" || functionName == "type") &&
					function.getArguments().size() == 1U) {
					const auto *reference = dynamic_cast<const expressions::VariableReferenceExpression *>(
							function.getArguments().front().get());
					if (reference != nullptr && !reference->hasProperty() && !reference->getVariableName().empty() &&
						(allowedVariables == nullptr || allowedVariables->contains(reference->getVariableName())) &&
						(shadowedVariables == nullptr || !shadowedVariables->contains(reference->getVariableName()))) {
						appendBatchableEntityMetadataPredicate(*metadataResult,
															   {reference->getVariableName(), functionName});
					}
				}
				// `properties(entity)` and `keys(entity)` observe the complete map;
				// a selected-column pattern shape must not silently turn them into a
				// partial map.  Other scalar/entity metadata functions are safe because
				// pattern reads always retain labels and relationship type metadata.
				if (allowedVariables != nullptr && (functionName == "properties" || functionName == "keys") &&
					function.getArguments().size() == 1U) {
					const auto *reference = dynamic_cast<const expressions::VariableReferenceExpression *>(
							function.getArguments().front().get());
					if (reference != nullptr && !reference->hasProperty() &&
						allowedVariables->contains(reference->getVariableName()) &&
						(shadowedVariables == nullptr || !shadowedVariables->contains(reference->getVariableName()))) {
						return false;
					}
				}
				for (const auto &argument: function.getArguments()) {
					if (!collectNested(argument.get())) {
						return false;
					}
				}
				return true;
			}
			if (expression.getExpressionType() == ExpressionType::IN_LIST) {
				const auto &in = static_cast<const expressions::InExpression &>(expression);
				if (!collectNested(in.getValue())) {
					return false;
				}
				return !in.hasDynamicList() ||
					   (in.getListExpression() != nullptr && collectNested(in.getListExpression()));
			}
			if (expression.getExpressionType() == ExpressionType::IS_NULL) {
				const auto &isNullExpression = static_cast<const expressions::IsNullExpression &>(expression);
				return collectNested(isNullExpression.getExpression());
			}
			if (expression.getExpressionType() == ExpressionType::MAP_PROJECTION) {
				const auto &projection = static_cast<const expressions::MapProjectionExpression &>(expression);
				if (projection.isMapLiteral()) {
					for (const auto &item: projection.getItems()) {
						if (item.type == expressions::MapProjectionItemType::MPROP_PROPERTY ||
							item.type == expressions::MapProjectionItemType::MPROP_ALL_PROPERTIES) {
							// A map literal cannot select entity properties. Returning false
							// preserves the normal evaluator's validation and NULL semantics.
							return false;
						}
						if (!collectNested(item.expression.get())) {
							return false;
						}
					}
					return true;
				}
				if (projection.getVariable().empty()) {
					return false;
				}
				const bool variableIsBatchable =
						(allowedVariables == nullptr || allowedVariables->contains(projection.getVariable())) &&
						(shadowedVariables == nullptr || !shadowedVariables->contains(projection.getVariable()));
				for (const auto &item: projection.getItems()) {
					switch (item.type) {
						case expressions::MapProjectionItemType::MPROP_PROPERTY:
							if (item.key.empty()) {
								return false;
							}
							if (variableIsBatchable) {
								appendBatchableEntityPropertyPredicate(result, {projection.getVariable(), item.key});
							}
							break;
						case expressions::MapProjectionItemType::MPROP_LITERAL:
							if (!collectNested(item.expression.get())) {
								return false;
							}
							break;
						case expressions::MapProjectionItemType::MPROP_ALL_PROPERTIES:
							// `.*` requires the complete Property map and cannot use a
							// selected-column batch without changing its contract.
							if (variableIsBatchable) {
								return false;
							}
							break;
					}
				}
				return true;
			}
			if (expression.getExpressionType() == ExpressionType::CASE_EXPRESSION) {
				const auto &caseExpression = static_cast<const expressions::CaseExpression &>(expression);
				if (!collectNested(caseExpression.getComparisonExpression())) {
					return false;
				}
				for (const auto &branch: caseExpression.getBranches()) {
					if (!collectNested(branch.whenExpression.get()) || !collectNested(branch.thenExpression.get())) {
						return false;
					}
				}
				return collectNested(caseExpression.getElseExpression());
			}
			if (expression.getExpressionType() == ExpressionType::LIST_SLICE) {
				const auto &slice = static_cast<const expressions::ListSliceExpression &>(expression);
				return collectNested(slice.getList()) && collectNested(slice.getStart()) &&
					   collectNested(slice.getEnd());
			}
			return false;
		}

		// A logical operator may combine storage-backed expressions with shapes that
		// intentionally require complete entities or scoped path evaluation.  Keep
		// the safe subset batched instead of disabling batching for the whole operator.
		[[nodiscard]] std::vector<const expressions::Expression *>
		selectBatchableExpressions(const std::vector<const expressions::Expression *> &expressions) {
			std::vector<const expressions::Expression *> selected;
			selected.reserve(expressions.size());
			for (const expressions::Expression *expression: expressions) {
				if (expression == nullptr) {
					continue;
				}
				std::vector<BatchableEntityPropertyPredicate> properties;
				std::vector<BatchableEntityMetadataPredicate> metadata;
				if (collectBatchableEntityPropertyPredicates(*expression, properties, nullptr, &metadata) &&
					(!properties.empty() || !metadata.empty())) {
					selected.push_back(expression);
				}
			}
			return selected;
		}

		// A read-only correlated subquery executes once for each outer row, but a
		// simple unary body can still share its imported Entity Property reads.  Walk
		// only the expression-bearing unary operators here; anything more complex
		// keeps the normal per-row evaluator so nested scope and cardinality semantics
		// remain authoritative.
		[[nodiscard]] std::vector<const expressions::Expression *>
		collectCorrelatedSubqueryExpressions(const logical::LogicalOperator &body) {
			std::vector<const expressions::Expression *> expressions;
			const logical::LogicalOperator *current = &body;
			while (current != nullptr) {
				switch (current->getType()) {
					case logical::LogicalOpType::LOP_PROJECT: {
						const auto &project = dynamic_cast<const logical::LogicalProject &>(*current);
						for (const logical::LogicalProjectItem &item: project.getItems()) {
							expressions.push_back(item.expression.get());
						}
						break;
					}
					case logical::LogicalOpType::LOP_FILTER: {
						const auto &filter = dynamic_cast<const logical::LogicalFilter &>(*current);
						expressions.push_back(filter.getPredicate().get());
						break;
					}
					case logical::LogicalOpType::LOP_SORT: {
						const auto &sort = dynamic_cast<const logical::LogicalSort &>(*current);
						for (const logical::LogicalSortItem &item: sort.getSortItems()) {
							expressions.push_back(item.expression.get());
						}
						break;
					}
					case logical::LogicalOpType::LOP_AGGREGATE: {
						const auto &aggregate = dynamic_cast<const logical::LogicalAggregate &>(*current);
						for (const auto &expression: aggregate.getGroupByExprs()) {
							expressions.push_back(expression.get());
						}
						for (const logical::LogicalAggItem &item: aggregate.getAggregations()) {
							expressions.push_back(item.argument.get());
							expressions.push_back(item.extraArg.get());
						}
						break;
					}
					case logical::LogicalOpType::LOP_SKIP:
					case logical::LogicalOpType::LOP_LIMIT:
						break;
					case logical::LogicalOpType::LOP_UNWIND: {
						const auto &unwind = dynamic_cast<const logical::LogicalUnwind &>(*current);
						if (!unwind.hasLiteralList() && unwind.getListExpr() != nullptr) {
							expressions.push_back(unwind.getListExpr().get());
						}
						break;
					}
					case logical::LogicalOpType::LOP_SINGLE_ROW:
						return expressions;
					default:
						return {};
				}
				const std::vector<logical::LogicalOperator *> children = current->getChildren();
				if (children.size() != 1U || children.front() == nullptr) {
					return {};
				}
				current = children.front();
			}
			return {};
		}

		// Collect direct property accesses from side-effect-free expression shapes;
		// the original evaluator remains authoritative after the batch is filled.
		[[nodiscard]] std::optional<PatternBindingReadShape>
		inspectPatternBindingReadShape(const expressions::Expression *whereExpression,
									   const expressions::Expression *mapExpression, std::string_view targetVariable,
									   std::string_view relationshipVariable,
									   storage::LogicalGraphReadSnapshot &snapshot) {
			std::unordered_set<std::string> allowedVariables;
			if (!targetVariable.empty()) {
				allowedVariables.emplace(targetVariable);
			}
			if (!relationshipVariable.empty()) {
				allowedVariables.emplace(relationshipVariable);
			}
			std::vector<std::string> completeVariables;
			for (const auto *expression: {whereExpression, mapExpression}) {
				if (expression != nullptr &&
					!collectCompleteEntityVariables(*expression, completeVariables, &allowedVariables)) {
					return std::nullopt;
				}
			}
			auto selectedVariables = allowedVariables;
			for (const auto &variable: completeVariables)
				selectedVariables.erase(variable);
			std::vector<BatchableEntityPropertyPredicate> requests;
			for (const auto *expression: {whereExpression, mapExpression}) {
				if (expression != nullptr &&
					!collectBatchableEntityPropertyPredicates(*expression, requests, &selectedVariables)) {
					return std::nullopt;
				}
			}
			PatternBindingReadShape shape;
			shape.target.include_labels = !targetVariable.empty();
			shape.relationship.include_type = !relationshipVariable.empty();
			shape.target.all_properties =
					std::ranges::find(completeVariables, targetVariable) != completeVariables.end();
			shape.relationship.all_properties =
					std::ranges::find(completeVariables, relationshipVariable) != completeVariables.end();
			for (const BatchableEntityPropertyPredicate &request: requests) {
				const std::optional<uint32_t> token = snapshot.findPropertyToken(request.key);
				storage::EntityReadShape *destination = nullptr;
				std::vector<std::string> *namedProperties = nullptr;
				if (request.variable == targetVariable) {
					destination = &shape.target;
					namedProperties = &shape.target_named_properties;
				} else if (request.variable == relationshipVariable) {
					destination = &shape.relationship;
					namedProperties = &shape.relationship_named_properties;
				} else {
					throw std::logic_error("logical-plan pattern shape resolved an unknown scoped Entity variable");
				}
				if (token)
					destination->property_tokens.push_back(*token);
				else
					namedProperties->push_back(request.key);
			}
			const auto normalize = [](storage::EntityReadShape &entityShape) {
				std::ranges::sort(entityShape.property_tokens);
				entityShape.property_tokens.erase(
						std::unique(entityShape.property_tokens.begin(), entityShape.property_tokens.end()),
						entityShape.property_tokens.end());
				validateEntityReadShape(entityShape);
			};
			normalize(shape.target);
			normalize(shape.relationship);
			for (auto *keys: {&shape.target_named_properties, &shape.relationship_named_properties}) {
				std::ranges::sort(*keys);
				keys->erase(std::unique(keys->begin(), keys->end()), keys->end());
			}
			return shape;
		}

		// Prefetch selected Properties for any storage-neutral row producer.  Keeping
		// this boundary independent of a particular logical operator lets filters,
		// projections, and aggregates share the same bounded page-grouped read path.
		[[nodiscard]] std::optional<bool>
		tryVisitBatchedPropertyExpressions(const logical::LogicalOperator &child,
										   const std::vector<const expressions::Expression *> &expressions,
										   ExecutionState &state, const InternalVisitor &visitor,
										   const BatchSelectionPredicate &selectionPredicate = {},
										   const std::vector<std::string> &completeEntityVariables = {},
										   const ChargedRowVisitor *chargedReceiver = nullptr,
										   bool borrowRepeatedNodeColumns = false, bool discardUnusedBindings = false) {
			if (!state.shared.allow_deferred_entity_refs ||
				(!state.shared.snapshot.supportsNativeNodeRefScans() && !state.shared.snapshot.supportsNativeEdgeRefScans())) {
				return std::nullopt;
			}
			std::vector<BatchableEntityPropertyPredicate> requests;
			std::vector<BatchableEntityMetadataPredicate> metadataRequests;
			for (const expressions::Expression *expression: expressions) {
				if (expression == nullptr) {
					return std::nullopt;
				}
				std::vector<BatchableEntityPropertyPredicate> nestedRequests;
				if (!collectBatchableEntityPropertyPredicates(*expression, nestedRequests, nullptr,
															  &metadataRequests)) {
					return std::nullopt;
				}
				for (const auto &candidate: nestedRequests) {
					if (!std::ranges::any_of(requests, [&](const auto &existing) {
							return existing.variable == candidate.variable && existing.key == candidate.key;
						})) {
						requests.push_back(candidate);
					}
				}
			}
			if (requests.empty() && metadataRequests.empty() && completeEntityVariables.empty()) {
				return std::nullopt;
			}
			// A property expression can outlive the entity binding that produced it
			// (for example, an outer projection over `WITH DISTINCT n.value`).  In
			// that shape the child row intentionally contains only the projected
			// scalar, so this batch helper must defer to the normal evaluator rather
			// than treating the missing binding as a corrupt storage result.
			const std::vector<std::string> childOutputs = child.getOutputVariables();
			for (const BatchableEntityPropertyPredicate &request: requests) {
				if (std::ranges::find(childOutputs, request.variable) == childOutputs.end()) {
					return std::nullopt;
				}
			}
			for (const BatchableEntityMetadataPredicate &request: metadataRequests) {
				if (std::ranges::find(childOutputs, request.variable) == childOutputs.end()) {
					return std::nullopt;
				}
			}
			for (const std::string &variable: completeEntityVariables) {
				if (std::ranges::find(childOutputs, variable) == childOutputs.end()) {
					return std::nullopt;
				}
			}

            // The continuation belongs to this prefetch invocation, not to a
            // reusable transaction snapshot. Private completed cells may only be
            // combined while the source view still matches this operation's fence.
            const auto propertySourceFence = state.shared.snapshot.mutationFence();
            const auto verifyPropertySource = [&] {
                if (propertySourceFence && state.shared.snapshot.mutationFence() != propertySourceFence)
                    throw std::runtime_error("transaction changed during resumable Property prefetch");
            };
			struct PropertyGroup {
				std::string variable;
				std::vector<std::string> keys;
			};
			std::vector<PropertyGroup> groups;
			for (const auto &request: requests) {
				auto group = std::ranges::find(groups, request.variable, &PropertyGroup::variable);
				if (group == groups.end()) {
					groups.push_back({request.variable, {request.key}});
				} else if (std::ranges::find(group->keys, request.key) == group->keys.end()) {
					group->keys.push_back(request.key);
				}
			}
			struct MetadataGroup {
				std::string variable;
				bool labels = false;
				bool type = false;
			};
			std::vector<MetadataGroup> metadataGroups;
			for (const BatchableEntityMetadataPredicate &request: metadataRequests) {
				auto group = std::ranges::find(metadataGroups, request.variable, &MetadataGroup::variable);
				if (group == metadataGroups.end()) {
					metadataGroups.push_back(
							{request.variable, request.function == "labels", request.function == "type"});
				} else if (request.function == "labels") {
					group->labels = true;
				} else if (request.function == "type") {
					group->type = true;
				}
			}

			// Reserve only a fraction of the working allowance for pending row
            // carriers. Split retries must retain their unprocessed siblings;
            // filling a tiny budget with carriers can starve even one payload.
            const size_t carrierCapacity = std::max<size_t>(1U,
                state.shared.materialized_budget.available() / 8U /
                    (sizeof(LogicalPlanReadRow)+detail::executionBindingNodeBytes<decltype(LogicalPlanReadRow::values)>()));
            const size_t batchCapacity = std::min({DEFAULT_PROPERTY_BATCH_ROWS,
                state.shared.bounds.maximum_rows, carrierCapacity});
			if (batchCapacity == 0U) {
				return std::nullopt;
			}
			const bool coordinatedStorage = state.shared.context && state.shared.context->resource_account;
            MaterializedByteReservation legacyBufferedRowsBytes(&state.shared.materialized_budget);
            detail::BudgetMemoryResource selectionMemory(state.shared.materialized_budget);
            BoundedBatch<LogicalPlanReadRow> rows(
                batchCapacity, state.shared.bounds.maximum_materialized_bytes,
                [&state](const LogicalPlanReadRow &row) { return logicalReadRowBytes(row, state.shared.context); },
                coordinatedStorage ? &state.shared.materialized_budget : nullptr, true, sizeof(LogicalPlanReadRow));
            auto &bufferedRowsBytes = coordinatedStorage ? rows.enrichmentReservation() : legacyBufferedRowsBytes;
            rows.reserve(batchCapacity);
			bool stoppedByVisitor = false;
			size_t largestInputRowBytes = 0U;
			std::function<bool()> flush;
			struct PrefetchBytePressure { unsigned line; bool propertySource = false; };
            const auto cacheMetadataBytes = [&](const auto &cache, const std::string &variable,
                                                  const std::string &key) {
                using Cache = std::remove_cvref_t<decltype(cache)>;
                using Values = typename Cache::mapped_type;
                const auto alias = cache.find(variable);
                size_t metadata = 0U;
                if (alias == cache.end()) metadata = checkedSizeAdd(
                    detail::executionBindingNodeBytes<Cache>(),
                    (std::max)(variable.size(), utils::detail::standardFreshStringHeapUpper(variable.size())),
                    "logical-plan prefetch alias bytes overflowed");
                if (alias == cache.end() || !alias->second.contains(key))
                    metadata = checkedSizeAdd(metadata, checkedSizeAdd(
                        detail::executionBindingNodeBytes<Values>(),
                        (std::max)(key.size(), utils::detail::standardFreshStringHeapUpper(key.size())),
                        "logical-plan prefetch key bytes overflowed"),
                        "logical-plan prefetch cache bytes overflowed");
                return metadata;
            };
			const auto putCacheValue = [&](auto &cache, const std::string &variable, const std::string &key,
										   auto &&value, const size_t transferredPayloadCredit = 0U) {
				const size_t previousBytes = bufferedRowsBytes.bytes();
                if (transferredPayloadCredit > previousBytes)
                    throw std::logic_error("Property payload transfer exceeds its row reservation");
				size_t nextBytes = previousBytes - transferredPayloadCredit;
                const auto alias = cache.find(variable);
                const bool newAlias = alias == cache.end();
                const bool newKey = newAlias || !alias->second.contains(key);
                // Producer payload and destination metadata credit share this
                // query budget. Other callers pre-admit metadata here.
                const size_t metadata = cacheMetadataBytes(cache, variable, key);
                nextBytes = checkedSizeAdd(nextBytes, metadata,
                    "logical-plan prefetch cache bytes overflowed");
                // On replacement the old value remains live until insertion
                // commits. Its reservation is refunded only afterwards.
                const size_t replacedPayload = newKey ? 0U :
                    retainedExpressionValueBytes(alias->second.at(key), state);
                size_t requestedPayloadBytes = retainedExpressionValueBytes(value, state);
                if constexpr (std::is_lvalue_reference_v<decltype(value)>) {
                    const std::function<void()> checkpoint = [&] { checkGuardNow(state); };
                    requestedPayloadBytes = (std::max)(requestedPayloadBytes,
                        storage::CanonicalPropertyValueCodec::guardedCopyHeapUpper(value, checkpoint));
                }
				nextBytes = checkedSizeAdd(nextBytes, requestedPayloadBytes,
										   "logical-plan prefetch cache size overflowed");
				const size_t withSelection =
						checkedSizeAdd(nextBytes, selectionPredicate ? SelectionVector::requiredStorageBytes(rows.size()) : 0U,
									   "logical-plan prefetch selection size overflowed");
				if (nextBytes > state.shared.bounds.maximum_materialized_bytes ||
					bufferedRowsBytes.wouldExceed(withSelection)) {
					throw PrefetchBytePressure{__LINE__};
				}
				bufferedRowsBytes.set(nextBytes);
				try {
					if constexpr (std::is_lvalue_reference_v<decltype(value)>) {
                        const auto checkpoint = [&] { checkGuardNow(state); };
                        // The local manual reservation already funds this copy.
                        // An enabled procedure handoff transfers it to the caller;
                        // do not fund the same heap again through its decode scope.
                        PropertyValue copy = state.shared.materialized_budget.transfersReservations()
                            ? graph::property_copy::copyPropertyValueGuarded(value, checkpoint)
                            : detail::copyPropertyValueGuarded(value, checkpoint);
						cache[variable].insert_or_assign(key, std::move(copy));
					} else {
						cache[variable].insert_or_assign(key, std::forward<decltype(value)>(value));
					}
                } catch (...) {
                    if (newAlias) cache.erase(variable);
                    bufferedRowsBytes.set(previousBytes);
                    throw;
                }
				// Copying a container can change its capacity. Reconcile the owned
				// value before a pressure-driven split transfers charges to rows.
				const size_t retainedBytes = retainedExpressionValueBytes(cache.at(variable).at(key), state);
				const size_t actualBytes = checkedSizeAdd(nextBytes - requestedPayloadBytes - replacedPayload, retainedBytes,
					"logical-plan copied cache size overflowed");
				// If a copy unexpectedly grows beyond admission, fail closed rather
				// than entering a split with an undercharged, already-mutated row.
				bufferedRowsBytes.set(actualBytes);
				if (debug::PerfTrace::areValuesEnabled()) {
					// Diagnose row-cache scatter separately from storage reads. A diagnostic
					// allocation failure must not reject an already admitted cache value.
					try {
						constexpr bool copied = std::is_lvalue_reference_v<decltype(value)>;
						debug::PerfTrace::addValue(copied ? "logical_plan.prefetch.copied_values" : "logical_plan.prefetch.moved_values", 1);
						debug::PerfTrace::addValue(copied ? "logical_plan.prefetch.copied_retained_bytes" : "logical_plan.prefetch.moved_retained_bytes",
							static_cast<int64_t>(std::min(retainedBytes,static_cast<size_t>((std::numeric_limits<int64_t>::max)()))));
					} catch (...) {}
				}
			};
			const auto hasMetadata = [](const LogicalPlanReadRow &row, const std::string &variable,
										const std::string &key) {
				const auto found = row.entity_metadata_cache.find(variable);
				return found != row.entity_metadata_cache.end() && found->second.contains(key);
			};
			const auto splitBufferedRowsAndFlush = [&]() {
                rows.recalculateBytes();
                if (!coordinatedStorage) bufferedRowsBytes.set(rows.bytes());
				MaterializedByteReservation pendingBytes(std::move(bufferedRowsBytes));
				bufferedRowsBytes = MaterializedByteReservation(&state.shared.materialized_budget);
				auto bufferedRows = std::move(rows.values());
				rows.clear();
				const size_t splitCapacity = std::max<size_t>(1U, bufferedRows.size() / 2U);
				std::reverse(bufferedRows.begin(), bufferedRows.end());
				while (!bufferedRows.empty()) {
					if (!rows.empty() && rows.wouldExceedBytes(bufferedRows.back()) && !flush())
						return false;
					const size_t rowBytes = logicalReadRowBytes(bufferedRows.back(), state.shared.context);
					LogicalPlanReadRow row = std::move(bufferedRows.back());
					bufferedRows.pop_back();
					MaterializedByteReservation rowCharge = coordinatedStorage
                        ? pendingBytes.splitOffAccounting(rowBytes, sizeof(LogicalPlanReadRow))
                        : pendingBytes.splitOff(rowBytes);
                    if (coordinatedStorage) rows.appendCharged(std::move(row), std::move(rowCharge));
                    else {
                        rows.append(std::move(row));
                        bufferedRowsBytes.absorb(std::move(rowCharge));
                    }
					if (rows.size() == splitCapacity && !flush())
						return false;
				}
				return rows.empty() || flush();
			};
			flush = [&]() {
                verifyPropertySource();
				if (rows.empty()) {
					return true;
				}
				checkGuard(state);
				try {
					std::optional<ScopedPropertyColumns> ownedColumns;
					MaterializedByteReservation ownedColumnBytes(&state.shared.materialized_budget);
					if (!completeEntityVariables.empty()) {
						MaterializedByteReservation referenceWorkspaceBytes(&state.shared.materialized_budget);
						size_t maximumNodeReferences = 0U;
						size_t maximumEdgeReferences = 0U;
						for (const LogicalPlanReadRow &row: rows.values()) {
							for (const std::string &variable: completeEntityVariables) {
								const auto found = row.values.find(variable);
								if (found == row.values.end()) {
									throw std::runtime_error("logical-plan complete Entity batch lost its binding");
								}
								if (const auto *reference = std::get_if<storage::EntityRef>(&found->second)) {
									validateEntityRef(*reference);
									size_t &count = reference->is_edge ? maximumEdgeReferences : maximumNodeReferences;
									count = checkedSizeAdd(count, 1U,
												  "logical-plan complete Entity reference count overflowed");
								}
							}
						}
						const auto referenceBytes = [](size_t nodeCount, size_t edgeCount) {
							return checkedSizeAdd(
								checkedSizeMul(nodeCount, sizeof(storage::EntityRef),
											  "logical-plan complete Entity reference buffer size overflowed"),
								checkedSizeMul(edgeCount, sizeof(storage::EntityRef),
											  "logical-plan complete Entity reference buffer size overflowed"),
								"logical-plan complete Entity reference buffer size overflowed");
						};
						const size_t maximumReferenceBytes =
							referenceBytes(maximumNodeReferences, maximumEdgeReferences);
						if (referenceWorkspaceBytes.wouldExceed(maximumReferenceBytes))
							throw PrefetchBytePressure{__LINE__};
						referenceWorkspaceBytes.set(maximumReferenceBytes);
						std::vector<storage::EntityRef> nodeReferences;
						std::vector<storage::EntityRef> edgeReferences;
						nodeReferences.reserve(maximumNodeReferences);
						edgeReferences.reserve(maximumEdgeReferences);
						const size_t actualReferenceBytes =
							referenceBytes(nodeReferences.capacity(), edgeReferences.capacity());
						if (referenceWorkspaceBytes.wouldExceed(actualReferenceBytes))
							throw PrefetchBytePressure{__LINE__};
						referenceWorkspaceBytes.set(actualReferenceBytes);
						for (const LogicalPlanReadRow &row: rows.values()) {
							for (const std::string &variable: completeEntityVariables) {
								const auto found = row.values.find(variable);
								if (found == row.values.end()) {
									throw std::runtime_error("logical-plan complete Entity batch lost its binding");
								}
								if (const auto *reference = std::get_if<storage::EntityRef>(&found->second)) {
									validateEntityRef(*reference);
									(reference->is_edge ? edgeReferences : nodeReferences).push_back(*reference);
								}
							}
						}
						const auto materializeForPrefetch = [](auto &&materialize) {
							try {
								materialize();
							} catch (const std::runtime_error &error) {
								if (std::string_view(error.what()) != "shared materialization exceeded its byte bound")
									throw;
								throw PrefetchBytePressure{__LINE__};
							}
						};
						if (!nodeReferences.empty()) {
							materializeForPrefetch([&] {
								static_cast<void>(materializeNodeReferences(nodeReferences, state, false));
							});
						}
						if (!edgeReferences.empty()) {
							materializeForPrefetch([&] {
								static_cast<void>(materializeEdgeReferences(edgeReferences, state, false));
							});
						}
					}
					if (!metadataGroups.empty()) {
						MaterializedByteReservation metadataWorkspaceBytes(&state.shared.materialized_budget);
						size_t maximumNodeIds = 0U;
						size_t maximumEdgeIds = 0U;
						for (const MetadataGroup &group: metadataGroups) {
							for (const LogicalPlanReadRow &row: rows.values()) {
								const auto found = row.values.find(group.variable);
								if (found == row.values.end()) {
									throw std::runtime_error("logical-plan metadata batch lost its Entity binding");
								}
								const auto *reference = std::get_if<storage::EntityRef>(&found->second);
								if (reference == nullptr)
									continue;
								validateEntityRef(*reference);
								const auto cached = row.entity_metadata_cache.find(group.variable);
								if (!reference->is_edge && group.labels &&
									(cached == row.entity_metadata_cache.end() || !cached->second.contains("labels")) &&
									!state.shared.node_cache.contains(reference->entity_id)) {
									maximumNodeIds = checkedSizeAdd(maximumNodeIds, 1U,
																	"logical-plan metadata Node ID count overflowed");
								}
								if (reference->is_edge && group.type &&
									(cached == row.entity_metadata_cache.end() || !cached->second.contains("type")) &&
									!state.shared.edge_cache.contains(reference->entity_id)) {
									maximumEdgeIds = checkedSizeAdd(maximumEdgeIds, 1U,
																	"logical-plan metadata Edge ID count overflowed");
								}
							}
						}
						const size_t maximumIdBytes =
								checkedSizeAdd(checkedSizeMul(maximumNodeIds, sizeof(uint64_t),
															  "logical-plan metadata ID scratch size overflowed"),
											   checkedSizeMul(maximumEdgeIds, sizeof(uint64_t),
															  "logical-plan metadata ID scratch size overflowed"),
											   "logical-plan metadata ID scratch size overflowed");
						metadataWorkspaceBytes.set(maximumIdBytes);
						std::vector<uint64_t> nodeIds;
						std::vector<uint64_t> edgeIds;
						nodeIds.reserve(maximumNodeIds);
						edgeIds.reserve(maximumEdgeIds);
						metadataWorkspaceBytes.set(
								checkedSizeAdd(checkedSizeMul(nodeIds.capacity(), sizeof(uint64_t),
															  "logical-plan metadata Node ID capacity overflowed"),
											   checkedSizeMul(edgeIds.capacity(), sizeof(uint64_t),
															  "logical-plan metadata Edge ID capacity overflowed"),
											   "logical-plan metadata ID capacity overflowed"));
						for (const MetadataGroup &group: metadataGroups) {
							for (const LogicalPlanReadRow &row: rows.values()) {
								const auto found = row.values.find(group.variable);
								if (found == row.values.end()) {
									throw std::runtime_error("logical-plan metadata batch lost its Entity binding");
								}
								const auto cached = row.entity_metadata_cache.find(group.variable);
								const auto *reference = std::get_if<storage::EntityRef>(&found->second);
								if (reference == nullptr) {
									continue;
								}
								validateEntityRef(*reference);
								if (!reference->is_edge && group.labels &&
									(cached == row.entity_metadata_cache.end() || !cached->second.contains("labels"))) {
									if (!state.shared.node_cache.contains(reference->entity_id)) {
										nodeIds.push_back(reference->entity_id);
									}
								}
								if (reference->is_edge && group.type &&
									(cached == row.entity_metadata_cache.end() || !cached->second.contains("type"))) {
									if (!state.shared.edge_cache.contains(reference->entity_id)) {
										edgeIds.push_back(reference->entity_id);
									}
								}
							}
						}
						std::ranges::sort(nodeIds);
						nodeIds.erase(std::unique(nodeIds.begin(), nodeIds.end()), nodeIds.end());
						std::ranges::sort(edgeIds);
						edgeIds.erase(std::unique(edgeIds.begin(), edgeIds.end()), edgeIds.end());
						if (nodeIds.size() > state.shared.bounds.maximum_node_records ||
							edgeIds.size() > state.shared.bounds.maximum_edge_records) {
							throw std::runtime_error("logical-plan metadata batch exceeded its Entity bound");
						}
						std::vector<storage::LogicalGraphNode> loadedNodes;
						std::vector<storage::LogicalGraphEdge> loadedEdges;
						const auto metadataFrameBytes = [&](const size_t nodeCapacity, const size_t edgeCapacity) {
							return checkedSizeAdd(
									checkedSizeAdd(checkedSizeMul(nodeIds.capacity(), sizeof(uint64_t),
																  "logical-plan metadata ID capacity overflowed"),
												   checkedSizeMul(edgeIds.capacity(), sizeof(uint64_t),
																  "logical-plan metadata ID capacity overflowed"),
												   "logical-plan metadata ID capacity overflowed"),
									checkedSizeAdd(checkedSizeMul(nodeCapacity, sizeof(storage::LogicalGraphNode),
																  "logical-plan metadata Node frame size overflowed"),
												   checkedSizeMul(edgeCapacity, sizeof(storage::LogicalGraphEdge),
																  "logical-plan metadata Edge frame size overflowed"),
												   "logical-plan metadata record frame size overflowed"),
									"logical-plan metadata workspace frame size overflowed");
						};
						metadataWorkspaceBytes.set(metadataFrameBytes(nodeIds.size(), edgeIds.size()));
						loadedNodes.reserve(nodeIds.size());
						loadedEdges.reserve(edgeIds.size());
						metadataWorkspaceBytes.set(metadataFrameBytes(loadedNodes.capacity(), loadedEdges.capacity()));
						for (size_t offset = 0U; offset < nodeIds.size();) {
							checkGuard(state);
							const size_t end = std::min(nodeIds.size(), offset + DEFAULT_PROPERTY_BATCH_ROWS);
							MaterializedByteReservation sourceBytes(&state.shared.materialized_budget);
							std::vector<storage::LogicalGraphNode> batch = readNodesShapedSortedBudgeted(
									state, std::span<const uint64_t>(nodeIds).subspan(offset, end - offset),
									{.include_labels = true}, &sourceBytes);
							if (batch.size() != end - offset) {
								throw std::runtime_error(
										"logical graph backend changed metadata Node batch cardinality");
							}
							for (size_t index = 0U; index < batch.size(); ++index) {
								validateNode(batch[index], state);
								if (batch[index].node_id != nodeIds[offset + index]) {
									throw std::runtime_error(
											"logical graph metadata Node batch changed logical ID order");
								}
							}
							retainShapedBatchBytes(batch, sourceBytes, state.shared.context);
							size_t batchPayloadBytes = 0U;
							for (const storage::LogicalGraphNode &node: batch) {
								batchPayloadBytes =
										checkedSizeAdd(batchPayloadBytes, logicalNodeCacheBytes(node, state.shared.context) - sizeof(node),
													   "logical-plan metadata Node payload size overflowed");
							}
							for (storage::LogicalGraphNode &node: batch)
								loadedNodes.push_back(std::move(node));
							metadataWorkspaceBytes.absorb(sourceBytes.splitOff(batchPayloadBytes));
							offset = end;
						}
						for (size_t offset = 0U; offset < edgeIds.size();) {
							checkGuard(state);
							const size_t end = std::min(edgeIds.size(), offset + DEFAULT_PROPERTY_BATCH_ROWS);
							MaterializedByteReservation sourceBytes(&state.shared.materialized_budget);
							std::vector<storage::LogicalGraphEdge> batch = readEdgesShapedSortedBudgeted(
									state, std::span<const uint64_t>(edgeIds).subspan(offset, end - offset),
									{.include_type = true}, &sourceBytes);
							if (batch.size() != end - offset) {
								throw std::runtime_error(
										"logical graph backend changed metadata Edge batch cardinality");
							}
							for (size_t index = 0U; index < batch.size(); ++index) {
								validateEdge(batch[index]);
								if (batch[index].edge_id != edgeIds[offset + index]) {
									throw std::runtime_error(
											"logical graph metadata Edge batch changed logical ID order");
								}
							}
							retainShapedBatchBytes(batch, sourceBytes, state.shared.context);
							size_t batchPayloadBytes = 0U;
							for (const storage::LogicalGraphEdge &edge: batch) {
								batchPayloadBytes =
										checkedSizeAdd(batchPayloadBytes, logicalEdgeCacheBytes(edge, state.shared.context) - sizeof(edge),
													   "logical-plan metadata Edge payload size overflowed");
							}
							for (storage::LogicalGraphEdge &edge: batch)
								loadedEdges.push_back(std::move(edge));
							metadataWorkspaceBytes.absorb(sourceBytes.splitOff(batchPayloadBytes));
							offset = end;
						}
						const auto putLabels = [&](LogicalPlanReadRow &row, const std::string &variable,
												   const std::vector<std::string> &labels) {
							std::vector<PropertyValue> values;
							values.reserve(labels.size());
							for (const std::string &label: labels) {
								values.emplace_back(label);
							}
							putCacheValue(row.entity_metadata_cache, variable, "labels",
										  PropertyValue(std::move(values)));
						};
						const auto putType = [&](LogicalPlanReadRow &row, const std::string &variable,
												 const std::string &type) {
							putCacheValue(row.entity_metadata_cache, variable, "type", PropertyValue(type));
						};
						for (LogicalPlanReadRow &row: rows.values()) {
							for (const MetadataGroup &group: metadataGroups) {
								const auto found = row.values.find(group.variable);
								if (found == row.values.end()) {
									throw std::runtime_error("logical-plan metadata batch lost its Entity binding");
								}
								if (const auto *node = std::get_if<storage::LogicalGraphNode>(&found->second)) {
									if (group.labels && !hasMetadata(row, group.variable, "labels")) {
										putLabels(row, group.variable, node->labels);
									}
									continue;
								}
								if (const auto *edge = std::get_if<storage::LogicalGraphEdge>(&found->second)) {
									if (group.type && !hasMetadata(row, group.variable, "type")) {
										putType(row, group.variable, edge->type);
									}
									continue;
								}
								const auto *reference = std::get_if<storage::EntityRef>(&found->second);
								if (reference == nullptr) {
									continue;
								}
								validateEntityRef(*reference);
								if (!reference->is_edge && group.labels &&
									!hasMetadata(row, group.variable, "labels")) {
									const auto position = std::ranges::lower_bound(
											loadedNodes, reference->entity_id, {}, &storage::LogicalGraphNode::node_id);
									if (position != loadedNodes.end() && position->node_id == reference->entity_id) {
										putLabels(row, group.variable, position->labels);
									} else {
										const auto cached = state.shared.node_cache.find(reference->entity_id);
										if (cached == state.shared.node_cache.end()) {
											throw std::runtime_error(
													"logical-plan metadata batch lost a requested Node");
										}
										putLabels(row, group.variable, cached->second.labels);
									}
								}
								if (reference->is_edge && group.type && !hasMetadata(row, group.variable, "type")) {
									const auto position = std::ranges::lower_bound(
											loadedEdges, reference->entity_id, {}, &storage::LogicalGraphEdge::edge_id);
									if (position != loadedEdges.end() && position->edge_id == reference->entity_id) {
										validateEdgeReferenceRecord(*reference, *position, state,
																	"logical-plan metadata batch relationship");
										putType(row, group.variable, position->type);
									} else {
										const auto cached = state.shared.edge_cache.find(reference->entity_id);
										if (cached == state.shared.edge_cache.end()) {
											throw std::runtime_error(
													"logical-plan metadata batch lost a requested relationship");
										}
										validateEdgeReferenceRecord(*reference, cached->second, state,
																	"logical-plan metadata batch relationship");
										putType(row, group.variable, cached->second.type);
									}
								}
							}
						}
					}
					for (const PropertyGroup &group: groups) {
						// Predicate scans can already own every requested cell in the
						// row cache. No ID/key gather is needed for such a group.
						// Keep reference validation even when no snapshot read follows.
						const bool cachedGroup = std::ranges::all_of(rows.values(), [&](const LogicalPlanReadRow &row) {
							checkGuardNow(state);
							const auto value = row.values.find(group.variable);
							if (value == row.values.end()) return false;
							const auto *reference = std::get_if<storage::EntityRef>(&value->second);
							if (!reference) return false;
							validateEntityRef(*reference);
							const auto cached = row.property_cache.find(group.variable);
							return cached != row.property_cache.end() &&
								std::ranges::all_of(group.keys, [&](const std::string &key) { return cached->second.contains(key); });
						});
						if (cachedGroup) continue;
						// IDs can contain at most one binding per buffered row. Reserve that
						// temporary gather space before either vector starts growing.
						MaterializedByteReservation propertyReadBytes(&state.shared.materialized_budget);
						const size_t maximumIdScratch = checkedSizeMul(
								checkedSizeMul(rows.size(), 2U, "logical-plan Property ID scratch size overflowed"),
								sizeof(uint64_t), "logical-plan Property ID scratch size overflowed");
						const size_t maximumKeyViewScratch =
								checkedSizeMul(group.keys.size(), sizeof(std::string_view),
											   "logical-plan Property key-view size overflowed");
						propertyReadBytes.set(checkedSizeAdd(maximumIdScratch, maximumKeyViewScratch,
															 "logical-plan Property gather scratch size overflowed"));
						std::vector<uint64_t> nodeIds;
						std::vector<uint64_t> edgeIds;
						for (LogicalPlanReadRow &row: rows.values()) {
							const auto found = row.values.find(group.variable);
							if (found == row.values.end()) {
								throw std::runtime_error("logical-plan Property batch lost its Entity binding");
							}
							if (const auto *reference = std::get_if<storage::EntityRef>(&found->second)) {
								validateEntityRef(*reference);
								if (reference->is_edge) {
									if (const auto cached = state.shared.edge_cache.find(reference->entity_id);
										cached != state.shared.edge_cache.end()) {
										for (const std::string &key: group.keys) {
											const auto property =
													std::ranges::find(cached->second.properties, key,
																	  &storage::LogicalGraphPropertyEntry::key);
											const PropertyValue *value = property == cached->second.properties.end()
																				 ? nullptr
																				 : &property->value;
											if (value == nullptr)
												putCacheValue(row.property_cache, group.variable, key, PropertyValue());
											else
												putCacheValue(row.property_cache, group.variable, key, *value);
										}
										continue;
									}
								} else if (const auto cached = state.shared.node_cache.find(reference->entity_id);
										   cached != state.shared.node_cache.end()) {
									for (const std::string &key: group.keys) {
										const auto property =
												std::ranges::find(cached->second.properties, key,
																  &storage::LogicalGraphPropertyEntry::key);
										const PropertyValue *value = property == cached->second.properties.end()
																			 ? nullptr
																			 : &property->value;
										if (value == nullptr)
											putCacheValue(row.property_cache, group.variable, key, PropertyValue());
										else
											putCacheValue(row.property_cache, group.variable, key, *value);
									}
									continue;
								}
								const auto cached = row.property_cache.find(group.variable);
								const bool complete = cached != row.property_cache.end() &&
													  std::ranges::all_of(group.keys, [&](const std::string &key) {
														  return cached->second.contains(key);
													  });
								if (!complete) {
									(reference->is_edge ? edgeIds : nodeIds).push_back(reference->entity_id);
								}
							}
						}
						std::ranges::sort(nodeIds);
						nodeIds.erase(std::unique(nodeIds.begin(), nodeIds.end()), nodeIds.end());
						std::ranges::sort(edgeIds);
						edgeIds.erase(std::unique(edgeIds.begin(), edgeIds.end()), edgeIds.end());
#if ZYX_BUILD_COMPACT_JOIN_PATH
                        if(std::getenv("ZYX_A976_ORDER")&&child.getType()==logical::LogicalOpType::LOP_JOIN&&groups.size()==2U&&selectionPredicate){
                            std::fprintf(stderr,"A976 ORDER %s %zu %zu",group.variable.c_str(),rows.size(),nodeIds.size());
                            for(auto id:nodeIds)std::fprintf(stderr," %llu",static_cast<unsigned long long>(id));
                            std::fprintf(stderr,"\n");
                        }
#endif

						std::vector<std::string_view> keys;
						keys.reserve(group.keys.size());
						for (const std::string &key: group.keys) {
							keys.push_back(key);
						}
						const auto columnFrameBytes = [&](const size_t idCount) {
							if (idCount == 0U)
								return size_t{0U};
							return checkedSizeAdd(
									checkedSizeMul(keys.size(), sizeof(std::vector<PropertyValue>),
												   "logical-plan Property column frame size overflowed"),
									checkedSizeMul(checkedSizeMul(keys.size(), idCount,
																  "logical-plan Property column frame size overflowed"),
												   sizeof(PropertyValue),
												   "logical-plan Property column frame size overflowed"),
									"logical-plan Property column frame size overflowed");
						};
						const size_t idStorageBytes =
								checkedSizeAdd(checkedSizeMul(nodeIds.capacity(), sizeof(uint64_t),
															  "logical-plan Property ID storage size overflowed"),
											   checkedSizeMul(edgeIds.capacity(), sizeof(uint64_t),
															  "logical-plan Property ID storage size overflowed"),
											   "logical-plan Property ID storage size overflowed");
						const size_t columnStructures = checkedSizeAdd(
								checkedSizeAdd(idStorageBytes,
											   checkedSizeMul(keys.capacity(), sizeof(std::string_view),
															  "logical-plan Property key-view size overflowed"),
											   "logical-plan Property gather structure size overflowed"),
								checkedSizeAdd(columnFrameBytes(nodeIds.size()), columnFrameBytes(edgeIds.size()),
											   "logical-plan Property column frame size overflowed"),
								"logical-plan Property gather structure size overflowed");
                        // Admit the storage representation actually used below.
                        // Direct cells do not allocate a rectangular value matrix.
                        propertyReadBytes.set(checkedSizeAdd(idStorageBytes,
                            keys.capacity() * sizeof(std::string_view), "Property cell gather overflowed"));
                        MaterializedByteReservation columnMetadata(&state.shared.materialized_budget);
                        size_t columnMetadataUpper = 0U;
                        bool columnMetadataAdmitted = false;
                        const auto admitColumnMetadata = [&] {
                            if (columnMetadataAdmitted) return;
                            if (columnMetadata.wouldExceed(columnMetadataUpper))
                                throw PrefetchBytePressure{__LINE__};
                            columnMetadata.set(columnMetadataUpper);
                            columnMetadataAdmitted = true;
                        };
						const std::function<void(size_t)> admitProperty = [&](size_t bytes) {
                            admitColumnMetadata();
							const size_t next = checkedSizeAdd(propertyReadBytes.bytes(), bytes,
															   "logical-plan Property source size overflowed");
							if (propertyReadBytes.wouldExceed(next))
								throw PrefetchBytePressure{__LINE__, true};
							propertyReadBytes.set(next);
							debug::PerfTrace::addValue(
									"logical_plan.property_source.admitted_bytes",
									static_cast<int64_t>(
											std::min(bytes, static_cast<size_t>(std::numeric_limits<int64_t>::max()))));
						};
						const bool sourceAdmission = state.shared.snapshot.supportsPropertyReadAdmission();
						if (!sourceAdmission && (!nodeIds.empty() || !edgeIds.empty()))
							throw std::logic_error("bounded Property prefetch requires source admission");
                        // A synchronous owner-cell producer can hand completed values
                        // directly to private, query-charged rows. On our own admission
                        // refusal those rows survive subdivision; no value is copied to
                        // the snapshot's longer-lived cache merely to make retry work.
                        // Repeated bindings retain the matrix route. Unique owners
                        // are grouped by their still-missing key set: normal batches
                        // decode all selected tokens together, while a partial retry
                        // never asks storage for an already retained cell.
                        const auto &cellIds = nodeIds.empty() ? edgeIds : nodeIds;
                        const bool edgeCells = nodeIds.empty();
                        if (groups.size() == 1U && !group.keys.empty() &&
                            (nodeIds.empty() != edgeIds.empty()) &&
                            cellIds.size() == rows.size() && !cellIds.empty() &&
                            (edgeCells ? state.shared.snapshot.supportsResumableEdgePropertyCells()
                                       : state.shared.snapshot.supportsResumableNodePropertyCells())) {
                            const size_t ordinalBytes = cellIds.size()==1U ? 0U : detail::CellScratchVector<size_t>::workingSetUpper(cellIds.size());
                            const size_t selectionBytes = detail::CellKeySelection::workingSetUpper(keys.size());
                            const size_t cellStructures = checkedSizeAdd(
                                checkedSizeAdd(idStorageBytes, keys.capacity() * sizeof(std::string_view), "Property cell ID storage overflowed"),
                                checkedSizeAdd(ordinalBytes, selectionBytes, "Property cell state overflowed"),
                                "Property cell workspace overflowed");
                            propertyReadBytes.set(cellStructures);
                            detail::CellScratchVector<size_t> rowOrdinals;
                            if(cellIds.size()>1U) {
                                rowOrdinals.reserve(cellIds.size());
                                for(size_t ordinal=0U;ordinal<cellIds.size();++ordinal)rowOrdinals.push_back(rows.size());
                            }
                            const auto rowForOrdinal=[&](size_t ordinal) {
                                if(ordinal>=cellIds.size())throw std::out_of_range("Property cell owner ordinal is invalid");
                                return cellIds.size()==1U ? size_t{0U} : rowOrdinals[ordinal];
                            };
                            detail::CellKeySelection selectedKeys(keys);
                            for (size_t rowIndex = 0U; rowIndex < rows.size(); ++rowIndex) {
                                const auto &reference = std::get<storage::EntityRef>(rows.values()[rowIndex].values.at(group.variable));
                                const auto position = std::ranges::lower_bound(cellIds, reference.entity_id);
                                if (position == cellIds.end() || *position != reference.entity_id)
                                    throw std::runtime_error("Property cell batch lost its owner binding");
                                if(cellIds.size()>1U)rowOrdinals[static_cast<size_t>(position - cellIds.begin())] = rowIndex;
                            }
                            const auto hasCell = [&](size_t ordinal, size_t column) {
                                const auto &cache = rows.values()[rowForOrdinal(ordinal)].property_cache;
                                const auto alias = cache.find(group.variable);
                                return alias != cache.end() && alias->second.contains(group.keys[column]);
                            };
                            for (size_t first = 0U; first < cellIds.size();) {
                                selectedKeys.clear();
                                for (size_t column = 0U; column < keys.size(); ++column) if (!hasCell(first, column)) {
                                    selectedKeys.append(column);
                                }
                                size_t last = first + 1U;
                                for (; last < cellIds.size(); ++last) {
                                    bool same = true;
                                    for (size_t column = 0U; column < keys.size(); ++column)
                                        if (hasCell(first, column) != hasCell(last, column)) { same = false; break; }
                                    if (!same) break;
                                }
                                if (selectedKeys.empty()) { first = last; continue; }
                                // Reserve every destination node/key before any
                                // selected payload is decoded. A metadata denial
                                // can then split without rereading a decoded cell.
                                MaterializedByteReservation pendingMetadata(&state.shared.materialized_budget);
                                size_t metadataUpper = 0U;
                                for (size_t ordinal = first; ordinal < last; ++ordinal) {
                                    const auto &cache = rows.values()[rowForOrdinal(ordinal)].property_cache;
                                    bool chargedNewAlias = false;
                                    for (size_t selected = 0U; selected < selectedKeys.size(); ++selected) {
                                        const size_t column = selectedKeys.column(selected);
                                        size_t bytes = cacheMetadataBytes(cache, group.variable, group.keys[column]);
                                        if (!cache.contains(group.variable)) {
                                            using Cache = std::remove_cvref_t<decltype(cache)>;
                                            const size_t aliasBytes = checkedSizeAdd(detail::executionBindingNodeBytes<Cache>(),
                                                (std::max)(group.variable.size(), utils::detail::standardFreshStringHeapUpper(group.variable.size())),
                                                "Property cell cache alias overflowed");
                                            if (chargedNewAlias) bytes -= aliasBytes;
                                            chargedNewAlias = true;
                                        }
                                        metadataUpper = checkedSizeAdd(metadataUpper, bytes,
                                            "Property cell destination metadata overflowed");
                                    }
                                }
                                if (pendingMetadata.wouldExceed(metadataUpper)) throw PrefetchBytePressure{__LINE__};
                                pendingMetadata.set(metadataUpper);
#ifdef ZYX_ENABLE_STORAGE_TEST_HOOKS
                                static std::atomic<unsigned> cellReports{0U};
                                if (std::getenv("ZYX_CI_BUDGET_TRACE") && cellReports.fetch_add(1U, std::memory_order_relaxed) < 20U) {
                                    std::fprintf(stderr, "CI_PREFETCH_CELL_OWNERS edge=%u rows=%zu selected_keys=%zu id_storage=%zu key_views=%zu ordinal_storage=%zu selection_storage=%zu source_charge=%zu destination_metadata=%zu buffered_rows=%zu used=%zu available=%zu reports_limit=20\n",
                                        edgeCells ? 1U : 0U, last-first, selectedKeys.size(), idStorageBytes,
                                        keys.capacity()*sizeof(std::string_view), ordinalBytes, selectionBytes,
                                        propertyReadBytes.bytes(), pendingMetadata.bytes(), bufferedRowsBytes.bytes(),
                                        state.shared.materialized_budget.used(), state.shared.materialized_budget.available());
                                    std::fflush(stderr);
                                }
#endif
                                const auto receiveValue = [&](size_t relative, size_t selected, std::optional<PropertyValue> value) {
                                    verifyPropertySource();
                                    if (relative >= last - first || selected >= selectedKeys.size())
                                        throw std::runtime_error("logical graph backend changed Property cell cardinality");
                                    const size_t ordinal = first + relative, column = selectedKeys.column(selected);
                                    if (rowForOrdinal(ordinal) == rows.size() || hasCell(ordinal, column))
                                        throw std::runtime_error("logical graph backend repeated a Property cell");
                                    PropertyValue decoded = value ? std::move(*value) : PropertyValue();
                                    const size_t prior = propertyReadBytes.bytes();
                                    const size_t payload = retainedExpressionValueBytes(decoded, state);
                                    const size_t transfer = value ? (std::min)(payload, prior - (std::min)(prior, cellStructures)) : 0U;
                                    auto &cache = rows.values()[rowForOrdinal(ordinal)].property_cache;
                                    const size_t metadata = cacheMetadataBytes(cache, group.variable, group.keys[column]);
                                    bufferedRowsBytes.absorb(pendingMetadata.splitOff(metadata));
                                    bufferedRowsBytes.absorb(propertyReadBytes.splitOff(transfer));
                                    try {
                                        putCacheValue(cache, group.variable, group.keys[column], std::move(decoded),
                                            checkedSizeAdd(transfer, metadata, "Property cell credit overflowed"));
                                    } catch (...) {
                                        propertyReadBytes.absorb(bufferedRowsBytes.splitOff(transfer));
                                        pendingMetadata.absorb(bufferedRowsBytes.splitOff(metadata));
                                        throw;
                                    }
                                };
                                const storage::LogicalGraphReadSnapshot::PropertyCellSink receive = std::ref(receiveValue);
                                const auto owners = std::span<const uint64_t>(cellIds).subspan(first, last - first);
                                const auto selection = selectedKeys.keys();
                                if (edgeCells) state.shared.snapshot.readEdgePropertyCellsSortedWithAdmission(owners, selection, receive, admitProperty);
                                else state.shared.snapshot.readNodePropertyCellsSortedWithAdmission(owners, selection, receive, admitProperty);
                                verifyPropertySource();
                                // Omitted cells become NULL only after this whole run
                                // completed; a failed run leaves unproduced keys pending.
                                for (size_t ordinal = first; ordinal < last; ++ordinal)
                                    for (size_t column = 0U; column < selectedKeys.size(); ++column)
                                        if (!hasCell(ordinal, selectedKeys.column(column))) receive(ordinal - first, column, std::nullopt);
                                // Producer-local encoded/token staging has died;
                                // owning payload credit is already in the private rows.
                                propertyReadBytes.set(cellStructures);
                                first = last;
                            }
                            continue;
                        }
                        const bool borrowColumns = borrowRepeatedNodeColumns && groups.size() == 1U &&
                            metadataGroups.empty() && completeEntityVariables.empty() && edgeIds.empty() &&
                            !nodeIds.empty() && nodeIds.size() < rows.size();
                        if (!borrowColumns) {
                            // Reserve destination nodes before the first payload admission.
                            // Malformed producers that return without admission still have
                            // their shape checked before any pressure-driven subdivision.
                            for (const auto &row : rows.values()) {
                                const auto binding = row.values.find(group.variable);
                                if (binding == row.values.end() ||
                                    !std::holds_alternative<storage::EntityRef>(binding->second)) continue;
                                bool newAliasCharged = false;
                                for (const auto &key : group.keys) {
                                    size_t bytes = cacheMetadataBytes(row.property_cache, group.variable, key);
                                    if (!row.property_cache.contains(group.variable)) {
                                        using Cache = std::remove_cvref_t<decltype(row.property_cache)>;
                                        const size_t aliasBytes = checkedSizeAdd(detail::executionBindingNodeBytes<Cache>(),
                                            (std::max)(group.variable.size(), utils::detail::standardFreshStringHeapUpper(group.variable.size())),
                                            "Property column cache alias overflowed");
                                        if (newAliasCharged) bytes -= aliasBytes;
                                        newAliasCharged = true;
                                    }
                                    columnMetadataUpper = checkedSizeAdd(columnMetadataUpper, bytes,
                                        "Property column destination metadata overflowed");
                                }
                            }
                        }
                        columnMetadataAdmitted = false;
						propertyReadBytes.set(columnStructures);
						auto nodeColumns = nodeIds.empty() ? std::vector<std::vector<PropertyValue>>{}
										   : state.shared.snapshot.readNodePropertyColumnsSortedWithAdmission(nodeIds, keys, admitProperty);
						auto edgeColumns = edgeIds.empty() ? std::vector<std::vector<PropertyValue>>{}
										   : state.shared.snapshot.readEdgePropertyColumnsSortedWithAdmission(edgeIds, keys, admitProperty);
						// Invalid storage output must fail before budget retries. Otherwise
						// smaller reads could conceal corruption in the original batch.
						const auto validateColumns = [&](const std::vector<uint64_t> &ids,
														 const std::vector<std::vector<PropertyValue>> &columns) {
							const size_t expectedColumns = ids.empty() ? 0U : group.keys.size();
							if (columns.size() != expectedColumns ||
								std::ranges::any_of(columns,
													[&](const auto &column) { return column.size() != ids.size(); })) {
								throw std::runtime_error("logical graph backend changed Property batch cardinality");
							}
						};
						validateColumns(nodeIds, nodeColumns);
						validateColumns(edgeIds, edgeColumns);
                        admitColumnMetadata();
						const auto columnPayloadBytes = [&](const auto &columns, const char *message) {
							size_t bytes = 0U;
							for (const auto &column: columns) {
								for (const PropertyValue &value: column) {
									bytes = checkedSizeAdd(bytes, property_utils::getPropertyValueSize(value), message);
								}
							}
							return bytes;
						};
						const size_t nodeColumnBytes =
								columnPayloadBytes(nodeColumns, "logical-plan Node Property batch size overflowed");
						const size_t edgeColumnBytes =
								columnPayloadBytes(edgeColumns, "logical-plan Edge Property batch size overflowed");
						const size_t retainedColumns = checkedSizeAdd(nodeColumnBytes, edgeColumnBytes,
																	  "logical-plan Property batch size overflowed");
						const size_t retainedWorkingSet = checkedSizeAdd(
								columnStructures, retainedColumns, "logical-plan Property working set size overflowed");
#ifdef ZYX_ENABLE_STORAGE_TEST_HOOKS
                        static thread_local unsigned readsReported = 0;
                        if (readsReported < 40U && std::getenv("ZYX_CI_BUDGET_TRACE") != nullptr) {
                            ++readsReported;
                            std::fprintf(stderr, "CI_PREFETCH_READ rows=%zu nodes=%zu edges=%zu structures=%zu payload=%zu working_set=%zu admitted=%zu used=%zu available=%zu source_admission=%d\n", rows.size(), nodeIds.size(), edgeIds.size(), columnStructures, retainedColumns, retainedWorkingSet, propertyReadBytes.bytes(), state.shared.materialized_budget.used(), state.shared.materialized_budget.available(), int(sourceAdmission));
                            std::fflush(stderr);
                        }
#endif
						if (retainedWorkingSet > state.shared.bounds.maximum_materialized_bytes) {
							if (rows.size() > 1U) {
								throw PrefetchBytePressure{__LINE__};
							}
							throw std::runtime_error("logical-plan Property batch exceeded its byte bound");
						}
						// Rebase source wire admission to the existing retained-column
						// estimate once the complete shape has been authenticated. Readers
						// without source admission only gain this post-read reservation.
						if (propertyReadBytes.wouldExceed(retainedWorkingSet))
							throw PrefetchBytePressure{__LINE__};
						propertyReadBytes.set(retainedWorkingSet);
						if (borrowRepeatedNodeColumns && groups.size() == 1U && metadataGroups.empty() &&
							completeEntityVariables.empty() && edgeIds.empty() && !nodeIds.empty() && nodeIds.size() < rows.size()) {
							ownedColumns.emplace(ScopedPropertyColumns{&group.variable, &group.keys, std::move(nodeIds), std::move(nodeColumns)});
							ownedColumnBytes.absorb(std::move(propertyReadBytes));
						} else {
							const auto fill = [&](const bool isEdge, const std::vector<uint64_t> &ids,
												  std::vector<std::vector<PropertyValue>> &columns) {
								if (ids.empty()) {
									return;
								}
								// Earlier duplicate bindings keep independent copies; the final
								// consumer takes ownership of the decoded column payload.
								std::vector<size_t> lastRow(ids.size(), rows.size());
								for (size_t rowIndex = 0U; rowIndex < rows.size(); ++rowIndex) {
									const auto found = rows.values()[rowIndex].values.find(group.variable);
									if (found == rows.values()[rowIndex].values.end())
										continue;
									const auto *reference = std::get_if<storage::EntityRef>(&found->second);
									if (reference == nullptr || reference->is_edge != isEdge)
										continue;
									const auto position = std::ranges::lower_bound(ids, reference->entity_id);
									if (position != ids.end() && *position == reference->entity_id) {
										lastRow[static_cast<size_t>(position - ids.begin())] = rowIndex;
									}
								}
								for (size_t rowIndex = 0U; rowIndex < rows.size(); ++rowIndex) {
									LogicalPlanReadRow &row = rows.values()[rowIndex];
									const auto found = row.values.find(group.variable);
									if (found == row.values.end()) {
										throw std::runtime_error("logical-plan Property batch lost its Entity binding");
									}
									const auto *reference = std::get_if<storage::EntityRef>(&found->second);
									if (reference == nullptr || reference->is_edge != isEdge) {
										continue;
									}
									const auto position = std::ranges::lower_bound(ids, reference->entity_id);
									if (position == ids.end() || *position != reference->entity_id) {
										continue;
									}
									const size_t ordinal = static_cast<size_t>(position - ids.begin());
									for (size_t column = 0U; column < group.keys.size(); ++column) {
										if (lastRow[ordinal] == rowIndex) {
											const size_t transferred =
													property_utils::getPropertyValueSize(columns[column][ordinal]);
                                            const size_t metadata = cacheMetadataBytes(row.property_cache, group.variable, group.keys[column]);
                                            bufferedRowsBytes.absorb(columnMetadata.splitOff(metadata));
                                            bufferedRowsBytes.absorb(propertyReadBytes.splitOff(transferred));
											try {
												putCacheValue(row.property_cache, group.variable, group.keys[column],
															  std::move(columns[column][ordinal]),
                                                        checkedSizeAdd(transferred, metadata, "Property column credit overflowed"));
											} catch (...) {
                                                propertyReadBytes.absorb(bufferedRowsBytes.splitOff(transferred));
                                                columnMetadata.absorb(bufferedRowsBytes.splitOff(metadata));
												throw;
											}
										} else {
                                            const size_t metadata = cacheMetadataBytes(row.property_cache, group.variable, group.keys[column]);
                                            bufferedRowsBytes.absorb(columnMetadata.splitOff(metadata));
                                            try {
                                                putCacheValue(row.property_cache, group.variable, group.keys[column],
                                                    std::as_const(columns[column][ordinal]), metadata);
                                            } catch (...) {
                                                columnMetadata.absorb(bufferedRowsBytes.splitOff(metadata));
                                                throw;
                                            }
										}
									}
								}
							};
							fill(false, nodeIds, nodeColumns);
							fill(true, edgeIds, edgeColumns);
                            if (columnMetadata.bytes() != 0U)
                                throw std::logic_error("Property column destination metadata was not transferred");
							// The output rows now own the selected values. Drop the temporary
							// column matrices and gather vectors before charging downstream row
							// enrichment; retaining their empty/moved-from slots would inflate the
							// true peak and could reject a batch that fits after transfer.
							std::vector<std::vector<PropertyValue>>().swap(nodeColumns);
							std::vector<std::vector<PropertyValue>>().swap(edgeColumns);
							std::vector<uint64_t>().swap(nodeIds);
							std::vector<uint64_t>().swap(edgeIds);
							std::vector<std::string_view>().swap(keys);
							propertyReadBytes.set(0U);
						}
					}
					// Selected columns are attached to the buffered rows during the flush;
					// recompute the byte budget after that enrichment so LargeValue payloads
					// are covered by the same bound as the input rows.
					const size_t bitmapBytes = selectionPredicate ? SelectionVector::requiredStorageBytes(rows.size()) : 0U;
					const size_t sharedAvailable =
							checkedSizeAdd(state.shared.materialized_budget.available(), bufferedRowsBytes.bytes(),
										   "logical-plan prefetch allowance overflowed");
					const size_t enrichedLimit = std::min(state.shared.bounds.maximum_materialized_bytes,
														  sharedAvailable - std::min(sharedAvailable, bitmapBytes));
					size_t enrichedBytes = 0U;
					size_t largestEnrichedRowBytes = 0U;
					for (const LogicalPlanReadRow &row: rows.values()) {
						const size_t rowBytes = logicalReadRowBytes(row, state.shared.context);
						if (rowBytes > enrichedLimit - std::min(enrichedBytes, enrichedLimit)) {
							if (rows.size() > 1U) {
								throw PrefetchBytePressure{__LINE__};
							}
							throw std::runtime_error("bounded batch exceeded its byte limit");
						}
						enrichedBytes += rowBytes;
						largestEnrichedRowBytes = std::max(largestEnrichedRowBytes, rowBytes);
					}
					rows.recalculateBytes();
					debug::PerfTrace::addValue("logical_plan.batch.flushes", 1);
					debug::PerfTrace::addValue("logical_plan.batch.rows", static_cast<int64_t>(rows.size()));
					debug::PerfTrace::addValue("logical_plan.batch.materialized_bytes",
											   static_cast<int64_t>(rows.bytes()));
					bufferedRowsBytes.set(rows.bytes());
					// Borrowed columns remain resident during downstream callbacks. Keep
					// the same two-row headroom used by input admission after enrichment,
					// before publishing any row; split pressure must never replay effects.
					if (ownedColumns && rows.size() > 1U) {
						const size_t handoffHeadroom = checkedSizeAdd(bitmapBytes,
							checkedSizeMul(largestEnrichedRowBytes, 2U, "logical-plan prefetch handoff headroom overflowed"),
							"logical-plan prefetch handoff headroom overflowed");
						if (handoffHeadroom > state.shared.materialized_budget.available())
							throw PrefetchBytePressure{__LINE__};
					}
					struct ColumnScope {
						ExecutionState &state; const ScopedPropertyColumns *previous;
						~ColumnScope() { state.task.property_columns = previous; }
					} columnScope{state, state.task.property_columns};
					if (ownedColumns) state.task.property_columns = &*ownedColumns;
					// A projection with no predicate selects every row implicitly.
                    // Do not allocate a bitmap whose bits can never change.
                    std::optional<SelectionVector> selection;
                    if(selectionPredicate)selection.emplace(rows.size(), &selectionMemory);
                    const auto includes=[&](size_t index){return !selection || selection->includes(index);};
					if (selectionPredicate) {
						for (size_t index = 0U; index < rows.size(); ++index) {
							checkGuard(state);
							ScopedAdmittedPropertyRow admittedRow(state, rows.values()[index],
                                logicalReadRowBytes(rows.values()[index], state.shared.context));
                            if (!selectionPredicate(rows.values()[index], state)) {
								selection->reject(index);
							}
						}
					}
					debug::PerfTrace::addValue("logical_plan.selection.selected_rows",
											   static_cast<int64_t>((selection ? selection->selectedCount() : rows.size())));
					debug::PerfTrace::addValue("logical_plan.selection.rejected_rows",
											   static_cast<int64_t>(rows.size() - (selection ? selection->selectedCount() : rows.size())));
					if (ownedColumns && selectionPredicate) {
						// Filter rows may outlive this flush in downstream batching. Keep
						// independent caches for selected rows only; rejected rows never
						// receive the repeated property payload. Release columns before
						// handing any row to a downstream owner.
						auto &columns = *ownedColumns;
						const size_t scratchBytes = checkedSizeMul(columns.ids.size(), sizeof(size_t),
							"logical-plan selected scatter size overflowed");
						if (scratchBytes > state.shared.materialized_budget.available()) throw PrefetchBytePressure{__LINE__};
						detail::BudgetMemoryResource scatterMemory(state.shared.materialized_budget);
						utils::AdmissionPmrVector<size_t> lastSelected(columns.ids.size(), rows.size(), &scatterMemory);
						const auto ordinalFor = [&](const LogicalPlanReadRow &row) -> std::optional<size_t> {
							const auto *reference = std::get_if<storage::EntityRef>(&row.values.at(*columns.variable));
							if (reference == nullptr || reference->is_edge) return std::nullopt;
							const auto position = std::ranges::lower_bound(columns.ids, reference->entity_id);
							if (position == columns.ids.end() || *position != reference->entity_id)
								throw std::runtime_error("logical-plan selected column lost its Node binding");
							return static_cast<size_t>(position - columns.ids.begin());
						};
						for (size_t index = 0U; index < rows.size(); ++index) {
							if (!includes(index)) continue;
							if (const auto ordinal = ordinalFor(rows.values()[index])) lastSelected[*ordinal] = index;
						}
						for (size_t index = 0U; index < rows.size(); ++index) {
							if (!includes(index)) continue;
							auto &row = rows.values()[index];
							const auto selectedOrdinal = ordinalFor(row);
							if (!selectedOrdinal) continue;
							const size_t ordinal = *selectedOrdinal;
							for (size_t column = 0U; column < columns.keys->size(); ++column) {
								if (lastSelected[ordinal] == index) {
									const size_t previous = ownedColumnBytes.bytes();
									const size_t transferred = property_utils::getPropertyValueSize(columns.columns[column][ordinal]);
									ownedColumnBytes.set(previous - transferred);
									try {
										putCacheValue(row.property_cache, *columns.variable, (*columns.keys)[column],
											std::move(columns.columns[column][ordinal]));
									} catch (...) { ownedColumnBytes.set(previous); throw; }
								} else {
									putCacheValue(row.property_cache, *columns.variable, (*columns.keys)[column],
										std::as_const(columns.columns[column][ordinal]));
								}
							}
						}
						state.task.property_columns = columnScope.previous;
						ownedColumns.reset();
						ownedColumnBytes.reset();
					}
					// Predicates can populate additional caches. Reconcile those before
					// removing rows so each handoff refunds the current payload size.
					rows.recalculateBytes();
					bufferedRowsBytes.set(rows.bytes());
					std::reverse(rows.values().begin(), rows.values().end());
					bool keepGoing = true;
					const size_t rowCount = rows.size();
					for (size_t index = 0U; index < rowCount; ++index) {
						checkGuard(state);
                        if (coordinatedStorage) {
                            if (!includes(index)) { rows.discardBack(); continue; }
                            auto charged = rows.popBackCharged();
                            const bool accepted = chargedReceiver
                                ? (*chargedReceiver)(std::move(charged.value), std::move(charged.reservation))
                                : visitor(std::move(charged.value));
                            if (!accepted) { keepGoing = false; break; }
                            continue;
                        }
						LogicalPlanReadRow row = rows.popBack();
						if (includes(index)) {
							if (chargedReceiver != nullptr) {
								MaterializedByteReservation rowCharge =
										bufferedRowsBytes.splitOff(logicalReadRowBytes(row, state.shared.context));
								if (!(*chargedReceiver)(std::move(row), std::move(rowCharge))) {
									keepGoing = false;
									break;
								}
							} else {
								bufferedRowsBytes.set(rows.bytes());
								if (!visitor(std::move(row))) {
									keepGoing = false;
									break;
								}
							}
						} else {
							bufferedRowsBytes.set(rows.bytes());
						}
					}
					rows.clear();
					bufferedRowsBytes.reset();
					largestInputRowBytes = 0U;
					return keepGoing;
				} catch (const PrefetchBytePressure &pressure) {
#ifdef ZYX_ENABLE_STORAGE_TEST_HOOKS
                    static thread_local unsigned reported = 0;
                    if (reported < 40U && std::getenv("ZYX_CI_BUDGET_TRACE") != nullptr) {
                        ++reported;
                        std::fprintf(stderr, "CI_PREFETCH pressure_line=%u rows=%zu buffered=%zu used=%zu available=%zu\n",
                            pressure.line, rows.size(), bufferedRowsBytes.bytes(),
                            state.shared.materialized_budget.used(), state.shared.materialized_budget.available());
                        std::fflush(stderr);
                    }
#else
                    (void)pressure;
#endif
					if (rows.size() > 1U) {
						debug::PerfTrace::addValue("logical_plan.property_prefetch_split_batches", 1);
						return splitBufferedRowsAndFlush();
					}
					throw std::runtime_error(pressure.propertySource
						? "logical-plan Property batch exceeded its byte bound"
						: "bounded batch exceeded its byte limit");
				}
			};

			const auto acceptInput = [&](LogicalPlanReadRow row, MaterializedByteReservation charge) {
                if (discardUnusedBindings) {
                    const auto needed = [&](const std::string &name) {
                        return std::ranges::any_of(groups, [&](const auto &group) { return group.variable == name; }) ||
                            std::ranges::any_of(metadataRequests, [&](const auto &request) { return request.variable == name; }) ||
                            std::ranges::find(completeEntityVariables, name) != completeEntityVariables.end();
                    };
                    const auto prune = [&](auto &entries) { detail::eraseExecutionBindingsIf(entries, [&](const auto &entry) { return !needed(entry.first); }); };
                    prune(row.values); prune(row.property_cache); prune(row.entity_metadata_cache); prune(row.path_cache);
                    detail::eraseExecutionBindingsIf(row.complete_entity_property_cache, [&](const auto &name) { return !needed(name); });
                    if (charge.bytes()) charge.set((std::min)(charge.bytes(), logicalReadRowBytes(row, state.shared.context)));
                }
				// Leave room for cache enrichment rather than filling the entire
				// allowance with input references before their payload sizes are known.
				const size_t rowBytes = logicalReadRowBytes(row, state.shared.context);
#ifdef ZYX_ENABLE_STORAGE_TEST_HOOKS
                if (std::getenv("ZYX_CI_BUDGET_TRACE") && state.shared.bounds.maximum_materialized_bytes <= 6000U) {
                    static thread_local unsigned inputReports = 0U;
                    if (inputReports++ < 20U) std::fprintf(stderr, "CI_PREFETCH_INPUT row_bytes=%zu bindings=%zu metadata=%zu properties=%zu charge=%zu used=%zu available=%zu\n", rowBytes, row.values.size(), row.entity_metadata_cache.size(), row.property_cache.size(), charge.bytes(), state.shared.materialized_budget.used(), state.shared.materialized_budget.available());
                }
#endif
                const size_t batchAllowance =
						checkedSizeAdd(checkedSizeAdd(state.shared.materialized_budget.available(), bufferedRowsBytes.bytes(),
													  "logical-plan prefetch input allowance overflowed"),
									   charge.bytes(), "logical-plan prefetch input allowance overflowed");
				const size_t headroom = checkedSizeMul(std::max(largestInputRowBytes, rowBytes), 2U,
													   "logical-plan prefetch input headroom overflowed");
				const size_t inputAllowance = batchAllowance - std::min(batchAllowance, headroom);
				if (!rows.empty() && (rows.wouldExceedBytes(row) ||
									  rowBytes > inputAllowance - std::min(rows.bytes(), inputAllowance))) {
					if (!flush()) {
						stoppedByVisitor = true;
						return false;
					}
				}
                if (coordinatedStorage) {
                    if (charge.bytes() == 0U) rows.append(std::move(row));
                    else rows.appendCharged(std::move(row), std::move(charge));
                } else {
                    rows.append(std::move(row));
                    if (charge.bytes() == 0U) bufferedRowsBytes.set(rows.bytes());
                    else bufferedRowsBytes.absorb(std::move(charge));
                }
				largestInputRowBytes = std::max(largestInputRowBytes, rowBytes);
				// A first cache-enriched row can already consume the headroom. Flush
				// it now so the upstream source can admit the next selected payload.
				if (rows.size() == batchCapacity || rows.bytes() > inputAllowance) {
					const bool keepGoing = flush();
					if (!keepGoing) {
						stoppedByVisitor = true;
					}
					return keepGoing;
				}
				return true;
			};
#if ZYX_BUILD_COMPACT_JOIN_PATH
            // A975 isolated narrow candidate: exact simple, complete direct
            // non-equality Filter over independent native NodeScans.
            using Op = expressions::BinaryOperatorType;
            using L = logical::LogicalOpType;
            const auto *compactJoin=dynamic_cast<const logical::LogicalJoin*>(&child);
            const auto *compactBin=expressions.size()==1?dynamic_cast<const expressions::BinaryOpExpression*>(expressions.front()):nullptr;
            const auto *compactLeftExpr=compactBin?dynamic_cast<const expressions::VariableReferenceExpression*>(compactBin->getLeft()):nullptr;
            const auto *compactRightExpr=compactBin?dynamic_cast<const expressions::VariableReferenceExpression*>(compactBin->getRight()):nullptr;
            const auto *compactL=compactJoin?dynamic_cast<const logical::LogicalNodeScan*>(compactJoin->getLeft()):nullptr;
            const auto *compactR=compactJoin?dynamic_cast<const logical::LogicalNodeScan*>(compactJoin->getRight()):nullptr;
            const auto plain=[](const logical::LogicalNodeScan *s){return s&&s->getPropertyPredicates().empty()&&s->getParameterPropertyPredicates().empty()&&s->getRangePredicates().empty()&&!s->getCompositeEquality();};
            bool compactEligible=std::getenv("ZYX_A976_JOIN") && std::string_view(std::getenv("ZYX_A976_JOIN"))=="1" &&
                coordinatedStorage && selectionPredicate && borrowRepeatedNodeColumns && !discardUnusedBindings &&
                !state.task.injected_row && !state.task.borrowed_pattern_node && !state.shared.mutation_selection &&
                state.shared.allow_cross_row_entity_batches && state.shared.bound_program &&
                state.shared.snapshot.hasImmutableReadIdentity() && state.shared.snapshot.supportsNativeNodeRefScans() &&
                state.shared.snapshot.supportsPropertyReadAdmission() && state.shared.snapshot.supportsNodePropertyCellBatches() &&
                state.shared.bounds.maximum_materialized_bytes>=1024U*1024U-64U && groups.size()==2U && groups[0].keys.size()==1U &&
                groups[1].keys.size()==1U && metadataGroups.empty()&&completeEntityVariables.empty()&&plain(compactL)&&plain(compactR)&&
                compactBin&&(compactBin->getOperator()==Op::BOP_LESS||compactBin->getOperator()==Op::BOP_GREATER)&&
                compactLeftExpr&&compactRightExpr&&compactLeftExpr->hasProperty()&&compactRightExpr->hasProperty()&&
                compactL->getVariable()!=compactR->getVariable()&&compactLeftExpr->getVariableName()!=compactRightExpr->getVariableName();
            bool compactSkipCache=false;
            bool compactCountRoot=false;
            const logical::LogicalOperator *compactFilterOwner=nullptr;
            if(compactEligible){
                compactSkipCache=true;
                const auto usedKey=[&](const expressions::VariableReferenceExpression &v){return v.hasProperty()&&((v.getVariableName()==groups[0].variable&&v.getPropertyName()==groups[0].keys.front())||(v.getVariableName()==groups[1].variable&&v.getPropertyName()==groups[1].keys.front()));};
                const auto &program=*state.shared.bound_program;
                auto cursor=program.root();auto view=program.view(cursor);bool rootOk=false;
                if(view.source->getType()==L::LOP_AGGREGATE){
                    const auto &agg=static_cast<const logical::LogicalAggregate&>(*view.source);const auto &items=agg.getAggregations();
                    rootOk=agg.getGroupByExprs().empty()&&items.size()==1&&!items[0].distinct&&!items[0].argument&&!items[0].extraArg&&
                        aggregateFunctionType(items[0].functionName)==AggregateFunctionType::AGG_COUNT;
                    compactCountRoot=rootOk;
                }else if(view.source->getType()==L::LOP_PROJECT){
                    const auto &proj=static_cast<const logical::LogicalProject&>(*view.source);
                    rootOk=!proj.isDistinct()&&!proj.getItems().empty();
                    for(const auto &item:proj.getItems()){
                        const auto *ref=dynamic_cast<const expressions::VariableReferenceExpression*>(item.expression.get());
                        if(!ref||!ref->hasProperty()||(ref->getVariableName()!=compactL->getVariable()&&ref->getVariableName()!=compactR->getVariable()))rootOk=false;
                        if(ref&&usedKey(*ref))compactSkipCache=false;
                    }
                }
                compactEligible=false;
                if(rootOk&&view.children.size()==1U){
                    cursor=view.children[0];view=program.view(cursor);
                    if(view.source->getType()==L::LOP_SORT){
                        const auto &sort=static_cast<const logical::LogicalSort&>(*view.source);bool sortOk=true;
                        for(const auto &item:sort.getSortItems()){
                            const auto *ref=dynamic_cast<const expressions::VariableReferenceExpression*>(item.expression.get());
                            if(!ref)sortOk=false;else if(usedKey(*ref))compactSkipCache=false;
                        }
                        if(sortOk&&view.children.size()==1U){cursor=view.children[0];view=program.view(cursor);}
                    }
                    if(view.source->getType()==L::LOP_FILTER&&view.children.size()==1U&&program.view(view.children[0]).source==&child&&view.inputs.size()==2U){
                        const auto &f=static_cast<const logical::LogicalFilter&>(*view.source);
                        const auto j=program.view(program.id(child)),l=program.view(program.id(*compactL)),rr=program.view(program.id(*compactR));
                        const auto ls=program.input(cursor,compactLeftExpr->getVariableName()),rs=program.input(cursor,compactRightExpr->getVariableName());
                        compactFilterOwner=view.source;
                        compactEligible=f.getPredicate().get()==compactBin&&j.children.size()==2U&&j.inputs.size()==2U&&j.outputs.size()==2U&&
                            l.inputs.size()==1U&&l.outputs.size()==1U&&rr.inputs.size()==1U&&rr.outputs.size()==1U&&
                            program.name(l.inputs[0])==compactL->getVariable()&&program.name(l.outputs[0])==compactL->getVariable()&&
                            program.name(rr.inputs[0])==compactR->getVariable()&&program.name(rr.outputs[0])==compactR->getVariable()&&ls&&rs&&*ls!=*rs;
                    }
                }
            }
            struct CompactPair {uint32_t left,right;};
            detail::BudgetMemoryResource compactMemory(state.shared.materialized_budget);
            utils::AdmissionPmrVector<CompactPair> compactPairs(&compactMemory);
            utils::AdmissionPmrVector<storage::EntityRef> compactLefts(&compactMemory),compactRights(&compactMemory);
            size_t compactRightCount=0,compactStartRight=0,compactCurrentLeft=0,compactNextRight=0;
            bool compactUsed=false;
            const std::string *physicalLeft=nullptr,*physicalRight=nullptr;
            struct RightEntry {uint64_t id;int64_t value;};
            utils::AdmissionPmrVector<RightEntry> rightSet(&compactMemory);
            bool workingSetActive=false;
            size_t r2NativeGroups=0,r2HitGroups=0,r2HitValues=0,r2FillValues=0;
            const bool t3Enabled=compactCountRoot && std::getenv("ZYX_RECOVERY_T3") &&
                std::string_view(std::getenv("ZYX_RECOVERY_T3"))=="1";
            size_t t3Comparisons=0;
            const bool rangeEnabled=t3Enabled && std::getenv("ZYX_RECOVERY_ORDERED_RANGE") &&
                std::string_view(std::getenv("ZYX_RECOVERY_ORDERED_RANGE"))=="1";
            std::span<const uint64_t> rangeDomain;
            bool rangeMode=false,rangeSkipRest=false;
            size_t rangeRows=0,rangeSelected=0,rangeSkipped=0,rangeRestored=0;
            const auto setRightDomain=[&](std::span<const uint64_t> ids){rangeDomain=ids;};
            const auto takeSkipRest=[&]{return std::exchange(rangeSkipRest,false);};


            const auto activateWorkingSet=[&](size_t rightCount,size_t saved){
                if(!std::getenv("ZYX_RECOVERY_R2") || std::string_view(std::getenv("ZYX_RECOVERY_R2"))!="1" ||
                    rightCount>2048U || rightCount<32U ||
                    checkedSizeMul(rightCount,sizeof(RightEntry),"R2 workset overflow")>saved)return;
                try{rightSet.reserve(rightCount);workingSetActive=true;}
                catch(const MaterializedByteLimitExceeded&){decltype(rightSet)(&compactMemory).swap(rightSet);}
                catch(const detail::ResourceAdmissionDenied&){decltype(rightSet)(&compactMemory).swap(rightSet);}
            };
            const auto findRight=[&](uint64_t id){return std::ranges::lower_bound(rightSet,id,{},&RightEntry::id);};

            const auto compactPrepare=[&](size_t rightCount,const std::string &left,const std::string &right){
                // No additional scan or key read for qualification. Keep original
                // small-input behavior, and sufficient real headroom for carrier.
                const size_t maximumRight=std::getenv("ZYX_RECOVERY_LARGE_RIGHT") && std::string_view(std::getenv("ZYX_RECOVERY_LARGE_RIGHT"))=="1" ? 2048U : 512U;
                if(rightCount<32||rightCount>maximumRight||batchCapacity<32||state.shared.materialized_budget.availableWithParent()<768U*1024U)return false;
                if(left!=compactL->getVariable()||right!=compactR->getVariable())return false;
                compactRightCount=rightCount;physicalLeft=&compactL->getVariable();physicalRight=&compactR->getVariable();
                return true;
            };
            const auto compactFlush=[&]() -> bool {
                if(compactPairs.empty())return true;
                verifyPropertySource();checkGuardNow(state);
                debug::PerfTrace::addValue("a975.windows",1);
                debug::PerfTrace::addValue("a975.pairs",static_cast<int64_t>(compactPairs.size()));
                struct GroupCells {
                    MaterializedByteReservation source;
                    utils::AdmissionPmrVector<uint64_t> ids;
                    utils::AdmissionPmrVector<uint16_t> ord;
                    std::vector<std::vector<PropertyValue>> matrix;
                    bool borrowedRight=false;
                    bool rangeRight=false;
                    GroupCells(MaterializedByteBudget &budget,detail::BudgetMemoryResource &mem):source(&budget),ids(&mem),ord(&mem){}
                    const PropertyValue &at(size_t pos) const {return matrix[0][ord[pos]];}
                };
                GroupCells first(state.shared.materialized_budget,compactMemory),second(state.shared.materialized_budget,compactMemory);
                const auto readGroup=[&](const PropertyGroup &group,GroupCells &out){
                    const bool left=group.variable==*physicalLeft;
                    const auto &owners=left?compactLefts:compactRights;
                    out.ids.reserve(owners.size());
                    for(const auto &r:owners){checkGuard(state);validateEntityRef(r);out.ids.push_back(r.entity_id);}
                    std::ranges::sort(out.ids);out.ids.erase(std::unique(out.ids.begin(),out.ids.end()),out.ids.end());
                    if(std::getenv("ZYX_A976_ORDER")){
                        std::fprintf(stderr,"A976 ORDER %s %zu %zu",group.variable.c_str(),compactPairs.size(),out.ids.size());
                        for(auto id:out.ids)std::fprintf(stderr," %llu",static_cast<unsigned long long>(id));
                        std::fprintf(stderr,"\n");
                    }
                    out.ord.resize(owners.size());
                    for(size_t i=0;i<owners.size();++i){
                        const auto pos=std::ranges::lower_bound(out.ids,owners[i].entity_id);
                        if(pos==out.ids.end()||*pos!=owners[i].entity_id)throw std::logic_error("compact join owner ordinal");
                        out.ord[i]=static_cast<uint16_t>(pos-out.ids.begin());
                    }
                    // No speculative read: only reuse entire windows whose
                    // exact right values were previously obtained by this native
                    // group producer against the same immutable snapshot.
                    if(!left && workingSetActive){
                        if(rangeMode){
                            // All domain values have already been certified.
                            // The sorted-by-value workset will serve this window;
                            // an actual mixed left can restore the original IDs.
                            out.borrowedRight=true;out.rangeRight=true;
                            ++r2HitGroups;r2HitValues+=out.ids.size();
                            verifyPropertySource();return;
                        }
                        bool all=true;
                        for(const auto id:out.ids){
                            checkGuard(state);const auto it=findRight(id);
                            if(it==rightSet.end()||it->id!=id){all=false;break;}
                        }
                        if(all){
                            for(size_t i=0;i<owners.size();++i){
                                checkGuard(state);
                                const auto it=findRight(owners[i].entity_id);
                                out.ord[i]=static_cast<uint16_t>(it-rightSet.begin());
                            }
                            out.borrowedRight=true;
                            ++r2HitGroups;r2HitValues+=out.ids.size();
                            verifyPropertySource();return;
                        }
                        ++r2NativeGroups;
                    }
                    const std::array<std::string_view,1> keys{group.keys.front()};
                    out.source.set(sizeof(std::vector<PropertyValue>)+out.ids.size()*sizeof(PropertyValue));
                    out.matrix=state.shared.snapshot.readNodePropertyColumnsSortedWithAdmission(out.ids,keys,[&](size_t bytes){
                        checkGuardNow(state);out.source.set(checkedSizeAdd(out.source.bytes(),bytes,"compact join source overflow"));
                    });
                    if(out.matrix.size()!=1U||out.matrix[0].size()!=out.ids.size())throw std::runtime_error("logical graph backend changed Property batch cardinality");
                    size_t retained=out.matrix.capacity()*sizeof(std::vector<PropertyValue>)+out.matrix[0].capacity()*sizeof(PropertyValue);
                    for(const auto &v:out.matrix[0]){checkGuard(state);retained=checkedSizeAdd(retained,property_utils::getPropertyValueSize(v),"compact join payload overflow");}
                    out.source.set(retained);verifyPropertySource();
                    if(!left && workingSetActive){
                        for(size_t i=0;i<out.ids.size();++i){
                            checkGuard(state);
                            const auto *v=std::get_if<int64_t>(&out.matrix[0][i].getVariant());
                            if(!v)continue;
                            const auto pos=findRight(out.ids[i]);
                            if(pos==rightSet.end()||pos->id!=out.ids[i]){
                                if(rightSet.size()<rightSet.capacity()){
                                    rightSet.insert(pos,RightEntry{out.ids[i],*v});++r2FillValues;
                                }
                            }else if(pos->value!=*v)throw std::logic_error("immutable right value changed");
                        }
                    }
                    debug::PerfTrace::addValue("a975.groups",1);debug::PerfTrace::addValue("a975.unique",out.ids.size());
                };
                // Same actual request group ordering, no read outside this input window.
                readGroup(groups[0],first);readGroup(groups[1],second);
                const bool group0left=groups[0].variable==*physicalLeft;
                const bool expression0first=compactLeftExpr->getVariableName()==groups[0].variable;
                const auto restoreRange=[&]{
                    if(!rangeMode)return;
                    if(rangeDomain.size()!=rightSet.size())throw std::logic_error("ordered right domain lost");
                    for(auto &entry:rightSet){
                        checkGuard(state);
                        if(entry.id>=rangeDomain.size())throw std::logic_error("ordered right ordinal invalid");
                        entry.id=rangeDomain[entry.id];
                    }
                    std::ranges::sort(rightSet,{},&RightEntry::id);
                    rangeMode=false;++rangeRestored;
                };
                const auto releaseGroups=[&]{
                    for(auto *g:{&first,&second}){
                        std::vector<std::vector<PropertyValue>>().swap(g->matrix);
                        g->source.reset();
                        decltype(g->ids)(&compactMemory).swap(g->ids);
                        decltype(g->ord)(&compactMemory).swap(g->ord);
                    }
                };
                const bool firstWindow=compactLefts.size()==1U &&
                    compactStartRight==0U && compactPairs.size()==batchCapacity &&
                    rangeDomain.size()==compactRightCount && compactRightCount>batchCapacity &&
                    compactRightCount%batchCapacity==0U;
                const bool rangeShape=rangeEnabled && firstWindow && compactCountRoot && compactSkipCache &&
                    state.task.compact_count_handoff && state.task.compact_count_handoff->owner==compactFilterOwner &&
                    workingSetActive && rightSet.size()==rangeDomain.size() &&
                    compactPairs.capacity()>=(rangeDomain.size()+31U)/32U;
                auto &leftGroup=group0left?first:second;
                auto &rightGroup=group0left?second:first;
                // Original first-window source has completed in its original
                // group order. Do not classify an unobserved left property.
                const int64_t *leftInteger=rangeShape?std::get_if<int64_t>(&leftGroup.at(0).getVariant()):nullptr;
                if(rangeShape && leftInteger){
                    bool usable=rangeMode;
                    if(!rangeMode){
                        usable=true;
                        for(size_t i=0;i<rangeDomain.size();++i){
                            checkGuard(state);
                            if(rightSet[i].id!=rangeDomain[i] ||
                                (i>0U&&rangeDomain[i]<=rangeDomain[i-1U])){usable=false;break;}
                        }
                        if(usable){
                            const auto before=state.shared.materialized_budget.used();
                            const auto parent=state.shared.context->resource_account->used();
                            for(size_t i=0;i<rightSet.size();++i)rightSet[i].id=i;
                            std::ranges::sort(rightSet,{},&RightEntry::value);
                            if(before!=state.shared.materialized_budget.used()||parent!=state.shared.context->resource_account->used())
                                throw std::logic_error("ordered right domain unexpectedly allocated storage");
                            rangeMode=true;
                        }
                    }
                    if(usable){
                        checkGuardNow(state);
                        const int64_t value=*leftInteger;
                        const bool leftFirst=compactLeftExpr->getVariableName()==*physicalLeft;
                        const bool greater=(compactBin->getOperator()==Op::BOP_LESS&&leftFirst)||
                            (compactBin->getOperator()==Op::BOP_GREATER&&!leftFirst);
                        const auto firstMatch=greater?std::ranges::upper_bound(rightSet,value,{},&RightEntry::value):rightSet.begin();
                        const auto lastMatch=greater?rightSet.end():std::ranges::lower_bound(rightSet,value,{},&RightEntry::value);
                        const auto before=state.shared.materialized_budget.used();
                        const auto parent=state.shared.context->resource_account->used();
                        // Reuse real already-admitted pair carrier capacity as
                        // an ordinal bitmap. No new persistent workset.
                        compactPairs.clear();
                        compactPairs.resize((rangeDomain.size()+31U)/32U,CompactPair{});
                        for(auto it=firstMatch;it!=lastMatch;++it){
                            checkGuard(state);
                            if(it->id>=rangeDomain.size())throw std::logic_error("ordered ordinal out of domain");
                            compactPairs[it->id/32U].left|=(uint32_t{1}<<(it->id%32U));
                        }
                        if(before!=state.shared.materialized_budget.used()||parent!=state.shared.context->resource_account->used())
                            throw std::logic_error("ordered bitmap unexpectedly allocated storage");
                        releaseGroups();
                        for(size_t i=0;i<compactPairs.size();++i){
                            checkGuard(state);
                            auto bits=compactPairs[i].left;
                            while(bits){
                                checkGuard(state);
                                const size_t ordinal=i*32U+static_cast<size_t>(std::countr_zero(bits));
                                if(ordinal>=rangeDomain.size())throw std::logic_error("ordered selection out of domain");
                                state.task.compact_count_handoff->consume();
                                ++rangeSelected;
                                bits&=bits-1U;
                            }
                        }
                        ++rangeRows;rangeSkipped+=compactRightCount-batchCapacity;
                        compactPairs.clear();compactLefts.clear();compactRights.clear();
                        compactNextRight=0U;rangeSkipRest=true;return true;
                    }
                }
                if(rangeMode){
                    // A real mixed left, or any ineligible shape after prior
                    // range use: restore the exact ID domain without rereading
                    // either already-authenticated first-window group.
                    restoreRange();
                    if(rightGroup.rangeRight){
                        for(size_t i=0;i<compactRights.size();++i){
                            checkGuard(state);
                            const auto it=findRight(compactRights[i].entity_id);
                            if(it==rightSet.end()||it->id!=compactRights[i].entity_id)
                                throw std::logic_error("restored ordered right value missing");
                            rightGroup.ord[i]=static_cast<uint16_t>(it-rightSet.begin());
                        }
                        rightGroup.rangeRight=false;
                    }
                }
                SelectionVector selected(compactPairs.size(),&compactMemory);
                for(size_t pos=0;pos<compactPairs.size();++pos){
                    checkGuard(state);const auto &pair=compactPairs[pos];
                    const auto comparePair=[&](const PropertyValue &v0,const PropertyValue &v1){
                        const auto &x=expression0first?v0:v1;
                        const auto &y=expression0first?v1:v0;
                        if(booleanOrNull(comparison(compactBin->getOperator(),x,y))!=true)selected.reject(pos);
                    };
                    const auto compareInts=[&](int64_t v0,int64_t v1){
                        const int64_t x=expression0first?v0:v1;
                        const int64_t y=expression0first?v1:v0;
                        const bool match=compactBin->getOperator()==Op::BOP_LESS?x<y:x>y;
                        if(!match)selected.reject(pos);
                        ++t3Comparisons;
                    };
                    if(first.borrowedRight){
                        const auto v=rightSet[first.ord[pair.right]].value;
                        const auto &left=second.at(pair.left);
                        const auto *integer=std::get_if<int64_t>(&left.getVariant());
                        if(t3Enabled&&integer)compareInts(v,*integer);
                        else comparePair(PropertyValue(v),left);
                    }else if(second.borrowedRight){
                        const auto v=rightSet[second.ord[pair.right]].value;
                        const auto &left=first.at(pair.left);
                        const auto *integer=std::get_if<int64_t>(&left.getVariant());
                        if(t3Enabled&&integer)compareInts(*integer,v);
                        else comparePair(left,PropertyValue(v));
                    }else comparePair(first.at(group0left?pair.left:pair.right),
                                      second.at(group0left?pair.right:pair.left));
                }
                if(compactSkipCache){
                    releaseGroups();
                    debug::PerfTrace::addValue("a976.skip_unused_cache_windows",1);
                }
                for(size_t pos=0;pos<compactPairs.size();++pos){
                    checkGuard(state);if(!selected.includes(pos))continue;
                    const auto &pair=compactPairs[pos];
                    debug::PerfTrace::addValue("a975.selected",1);
                    if(compactCountRoot && compactSkipCache && state.task.compact_count_handoff &&
                        state.task.compact_count_handoff->owner==compactFilterOwner){
                        // The original per-selected position guard was just
                        // executed. The original aggregate consumes each row
                        // through its own guard and exact bound, in physical order.
                        state.task.compact_count_handoff->consume();
                        continue;
                    }
                    MaterializedByteReservation charge(&state.shared.materialized_budget);
                    charge.set(sizeof(LogicalPlanReadRow)+2*detail::executionBindingNodeBytes<decltype(LogicalPlanReadRow::values)>());
                    LogicalPlanReadRow row;
                    row.values.emplace(*physicalLeft,compactLefts[pair.left]);row.values.emplace(*physicalRight,compactRights[pair.right]);
                    if(!compactSkipCache){
                        const auto &v0=first.at(group0left?pair.left:pair.right);
                        const auto &v1=second.at(group0left?pair.right:pair.left);
                        const auto attach=[&](const PropertyGroup &group,const PropertyValue &value){
                            const auto &key=group.keys.front();
                            const auto checkpoint=[&]{checkGuardNow(state);};
                            const size_t payload=std::max(retainedExpressionValueBytes(value,state),
                                storage::CanonicalPropertyValueCodec::guardedCopyHeapUpper(value,checkpoint));
                            const size_t extra=checkedSizeAdd(cacheMetadataBytes(row.property_cache,group.variable,key),payload,"compact join result overflow");
                            charge.set(checkedSizeAdd(charge.bytes(),extra,"compact join result overflow"));
                            PropertyValue copy=state.shared.materialized_budget.transfersReservations()
                                ? graph::property_copy::copyPropertyValueGuarded(value,checkpoint)
                                : detail::copyPropertyValueGuarded(value,checkpoint);
                            row.property_cache[group.variable].emplace(key,std::move(copy));
                            charge.set(logicalReadRowBytes(row,state.shared.context));
                        };
                        attach(groups[0],v0);attach(groups[1],v1);
                    }
                    if(chargedReceiver){if(!(*chargedReceiver)(std::move(row),std::move(charge)))return false;}
                    else{charge.reset();if(!visitor(std::move(row)))return false;}
                }
                compactPairs.clear();compactLefts.clear();compactRights.clear();
                return true;
            };
            const auto releaseTransport=[&]{
                decltype(compactPairs)(&compactMemory).swap(compactPairs);
                decltype(compactLefts)(&compactMemory).swap(compactLefts);
                decltype(compactRights)(&compactMemory).swap(compactRights);
            };
            const auto reserveTransport=[&]()->bool {
                try{
                    compactPairs.reserve(batchCapacity);
                    compactLefts.reserve(std::min(batchCapacity,(batchCapacity+compactRightCount-2U)/compactRightCount+1U));
                    compactRights.reserve(std::min(batchCapacity,compactRightCount));
                }catch(const MaterializedByteLimitExceeded&){releaseTransport();return false;}
                catch(const detail::ResourceAdmissionDenied&){releaseTransport();return false;}
                return true;
            };
            const auto compactAccept=[&](storage::EntityRef left,storage::EntityRef right,size_t ordinal,bool firstOfLeft)->std::optional<bool>{
                if(!compactUsed){
                    // For R1, already-admitted transport is reused without any
                    // new allocation. Otherwise preserve the original decline.
                    if(!reserveTransport())return std::nullopt;
                    compactUsed=true;debug::PerfTrace::addValue("a975.route",1);
                    compactNextRight=ordinal;
                }
                if(ordinal!=compactNextRight)throw std::logic_error("compact join physical ordinal changed");
                compactNextRight=(ordinal+1U)%compactRightCount;
                if(compactPairs.empty())compactStartRight=ordinal;
                if(compactPairs.empty()||firstOfLeft){compactCurrentLeft=compactLefts.size();compactLefts.push_back(left);}
                else if(compactLefts[compactCurrentLeft]!=left)throw std::logic_error("compact join left identity changed");
                const auto slot=(ordinal+compactRightCount-compactStartRight)%compactRightCount;
                if(slot==compactRights.size())compactRights.push_back(right);
                else if(slot>=compactRights.size()||compactRights[slot]!=right)throw std::logic_error("compact join right identity changed");
                compactPairs.push_back({static_cast<uint32_t>(compactCurrentLeft),static_cast<uint32_t>(slot)});
                if(compactPairs.size()==batchCapacity)return compactFlush();
                return true;
            };
            const bool r1Enabled=compactCountRoot && std::getenv("ZYX_RECOVERY_R1") &&
                std::string_view(std::getenv("ZYX_RECOVERY_R1"))=="1";
            const bool replaceWithIds=r1Enabled && std::getenv("ZYX_RECOVERY_R2") &&
                std::string_view(std::getenv("ZYX_RECOVERY_R2"))=="1" && std::getenv("ZYX_RECOVERY_R2_IDS") &&
                std::string_view(std::getenv("ZYX_RECOVERY_R2_IDS"))=="1";
            CompactJoinReceiver compactReceiver{&child,std::ref(compactPrepare),r1Enabled,replaceWithIds,
                std::ref(reserveTransport),std::ref(releaseTransport),std::ref(activateWorkingSet),
                std::ref(setRightDomain),std::ref(takeSkipRest),std::ref(compactAccept)};
            struct CompactReceiverScope {ExecutionState &s;const CompactJoinReceiver *prev;~CompactReceiverScope(){s.task.compact_join_receiver=prev;}} compactScope{state,state.task.compact_join_receiver};
            if(compactEligible)state.task.compact_join_receiver=&compactReceiver;
#endif
			const ChargedRowVisitor chargedInput = acceptInput;
			const bool childCompleted = visitOperator(
					child, state,
					[&](LogicalPlanReadRow row) {
						return acceptInput(std::move(row), MaterializedByteReservation(&state.shared.materialized_budget));
					},
					supportsChargedRowHandoff(child.getType()) ? &chargedInput : nullptr);
#if ZYX_BUILD_COMPACT_JOIN_PATH
            if(compactUsed && !stoppedByVisitor && !compactFlush()) return false;
#if defined(ZYX_ENABLE_STORAGE_TEST_HOOKS)
            if(rangeEnabled){
                debug::PerfTrace::addValue("a1041.ordered_rows",static_cast<int64_t>(rangeRows));
                debug::PerfTrace::addValue("a1041.ordered_selected",static_cast<int64_t>(rangeSelected));
                debug::PerfTrace::addValue("a1041.ordered_skipped_pairs",static_cast<int64_t>(rangeSkipped));
                debug::PerfTrace::addValue("a1041.ordered_restores",static_cast<int64_t>(rangeRestored));
            }
#endif
            if(rangeEnabled&&std::getenv("ZYX_RECOVERY_RANGE_TRACE"))
                std::fprintf(stderr,"ORDERED_RANGE rows=%zu selected=%zu skipped_pairs=%zu restored=%zu\n",
                    rangeRows,rangeSelected,rangeSkipped,rangeRestored);
            if(t3Enabled&&std::getenv("ZYX_RECOVERY_T3D1_TRACE"))
                std::fprintf(stderr,"T3_COMPARISONS %zu\n",t3Comparisons);
            if(workingSetActive && std::getenv("ZYX_RECOVERY_R2_TRACE"))
                std::fprintf(stderr,"R2_WORKSET native_groups=%zu hit_groups=%zu hit_values=%zu filled=%zu capacity=%zu bytes=%zu\n",
                    r2NativeGroups,r2HitGroups,r2HitValues,r2FillValues,rightSet.capacity(),rightSet.capacity()*sizeof(RightEntry));

#endif
			if (stoppedByVisitor || !flush()) {
				return false;
			}
			return childCompleted;
		}

