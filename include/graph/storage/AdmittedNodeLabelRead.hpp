/**
 * @file AdmittedNodeLabelRead.hpp
 * @brief Optional native label lookup with a bounded source reservation.
 */
#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <span>
#include <string>
#include <vector>

namespace graph::storage {

	class AdmittedNodeLabelRead {
	public:
		virtual ~AdmittedNodeLabelRead() = default;

		// IDs are nonzero and strictly increasing. Admission receives the
		// absolute source working set including the returned bit vector.
		[[nodiscard]] virtual std::vector<bool> readNodeLabelsWithAdmission(
				std::span<const uint64_t> nodeIds, const std::vector<std::string> &labels,
				const std::function<void(size_t)> &admission) const = 0;
	};

} // namespace graph::storage
