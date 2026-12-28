#pragma once
#include "graph/query/logical/operators/LogicalFilter.hpp"
#include <string_view>
#include "graph/storage/relocatable/schema/ConstraintDefinition.hpp"
#include <functional>
#include <optional>
namespace graph::query::logical {
class MandatoryStandaloneMatchFilter final : public LogicalFilter {
public:
    using LogicalFilter::LogicalFilter;
    [[nodiscard]] std::unique_ptr<LogicalOperator> clone() const override {
        const auto children = getChildren();
        auto predicate = getPredicate() ? getPredicate()->clone() : nullptr;
        return std::make_unique<MandatoryStandaloneMatchFilter>(
            children.front() ? children.front()->clone() : nullptr,
            utils::shareOwned(std::move(predicate)));
    }
};
}
namespace graph::storage {
struct A808CachedUniqueRequest {
    std::string_view label;
    const std::string &property;
    std::function<void()> checkpoint;
    mutable const void *proofSnapshot = nullptr;
    mutable std::optional<ConstraintDefinition> proof;
    mutable bool attempted = false;
};
extern thread_local const A808CachedUniqueRequest *a808_cached_unique_request;
struct A822ProbeDepthBound {};
extern thread_local const std::function<void()> *a822_catalog_checkpoint;
}
