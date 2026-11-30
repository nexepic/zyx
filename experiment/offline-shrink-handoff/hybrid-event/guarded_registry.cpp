/**
 * @file MetadataSnapshotRegistry.cpp
 * @brief Runtime lifetime tracking for relocatable copy-on-write metadata roots.
 *
 * @copyright Copyright (c) 2026 Nexepic
 * @license Apache-2.0
 **/

#include "graph/storage/relocatable/metadata/MetadataSnapshotRegistry.hpp"

#include <limits>
#include <map>
#include <mutex>
#include <stdexcept>
#include <tuple>
#include <utility>
#include <vector>
#include "graph/utils/OwnedPmrAllocator.hpp"

#include "graph/storage/relocatable/metadata/MetadataPagePool.hpp"
#include "graph/storage/relocatable/metadata/MetadataPageReadContext.hpp"

namespace graph::storage {

    // Link-time, single-file laboratory guard. Never a public engine setting.
    bool testRetainPreviousMetadata = false;

	namespace {

		[[noreturn]] void throwSnapshotRegistryError(FormatError error, const char *message) {
			throw FormatException(error, message);
		}

		[[nodiscard]] bool sameSuperblock(const Superblock &left, const Superblock &right) { return left == right; }

		void releaseSnapshot(const std::shared_ptr<MetadataSnapshotRegistryState> &state, const Superblock &superblock);

	} // namespace

	struct MetadataSnapshotRegistryState {
        std::shared_ptr<MetadataSnapshotCoordination> coordination;
		SuperblockFile *bootstrap = nullptr;
		MetadataSnapshotRegistryLimits limits;
		uint64_t owned_snapshot_count = 0U; // guarded by coordination->snapshots_mutex
		std::shared_ptr<std::pmr::memory_resource> memory_owner;
        std::shared_ptr<std::pmr::memory_resource> control_owner;

		MetadataSnapshotRegistryState(SuperblockFile &configuredBootstrap,
									  MetadataSnapshotRegistryLimits configuredLimits,
                                      std::shared_ptr<std::pmr::memory_resource> memoryOwner,
                                      std::shared_ptr<std::pmr::memory_resource> controlOwner,
                                      std::shared_ptr<MetadataSnapshotCoordination> sharedCoordination) :
            coordination(sharedCoordination ? std::move(sharedCoordination) : makeMetadataSnapshotCoordination(controlOwner ? controlOwner : memoryOwner)), bootstrap(&configuredBootstrap), limits(configuredLimits), memory_owner(std::move(memoryOwner)), control_owner(controlOwner ? std::move(controlOwner) : memory_owner) {}
	};

	namespace {

		void releaseSnapshot(const std::shared_ptr<MetadataSnapshotRegistryState> &state,
							 const Superblock &superblock) {
			std::lock_guard lock(state->coordination->snapshots_mutex);
			--state->owned_snapshot_count;
			auto &snapshot = state->coordination->snapshots.at(superblock.generation.value());
			if (--snapshot.second == 0U) {
				state->coordination->snapshots.erase(superblock.generation.value());
			}
		}

		[[nodiscard]] std::pmr::vector<Superblock> activeSuperblocks(const MetadataSnapshotRegistryState &state) {
			std::lock_guard lock(state.coordination->snapshots_mutex);
			std::pmr::vector<Superblock> activeSnapshots(size_t{0U}, state.control_owner ? state.control_owner.get() : std::pmr::get_default_resource());
			activeSnapshots.reserve(state.coordination->snapshots.size());
			for (const auto &[generation, snapshot]: state.coordination->snapshots) {
				static_cast<void>(generation);
				activeSnapshots.push_back(snapshot.first);
			}
			return activeSnapshots;
		}

	} // namespace

    MetadataSnapshotCoordination::MetadataSnapshotCoordination(std::shared_ptr<std::pmr::memory_resource> owner)
        : memory_owner(std::move(owner)), snapshots(memory_owner ? memory_owner.get() : std::pmr::get_default_resource()) {}
    std::shared_ptr<MetadataSnapshotCoordination> makeMetadataSnapshotCoordination(
        std::shared_ptr<std::pmr::memory_resource> owner) {
        return std::allocate_shared<MetadataSnapshotCoordination>(
            utils::OwnedPmrAllocator<MetadataSnapshotCoordination>(owner), owner);
    }
    void MetadataSnapshotRegistry::recoverAllocatorUnderWrite(const MetadataWriteGuard &guard,
        MetadataPagePoolAllocator &allocator, const Superblock &current) {
        if (!guard.isValid() || guard.state_.get() != state_.get() || state_->bootstrap->recover() != current)
            throw std::invalid_argument("metadata rebase requires its current writer domain");
        auto retain = activeSuperblocks(*state_);
        if(testRetainPreviousMetadata) {
            const auto a=SuperblockCodec::decode(state_->bootstrap->readSlot(0));
            const auto b=SuperblockCodec::decode(state_->bootstrap->readSlot(1));
            if ((a==current)==(b==current))
                throwSnapshotRegistryError(FormatError::FERR_INVALID_STATE,"test recovery roots are ambiguous");
            const auto &prior=a==current?b:a;
            if(prior.database_id!=current.database_id || prior.generation.value()+1!=current.generation.value())
                throwSnapshotRegistryError(FormatError::FERR_INVALID_STATE,"test guard requires exact predecessor");
            retain.push_back(prior);
        }
        allocator.recoverWithSnapshots(current, retain);
    }
    MetadataWriteGuard MetadataSnapshotRegistry::adoptWriteLock(std::unique_lock<std::shared_mutex> lock) {
        if (!lock.owns_lock() || lock.mutex() != &state_->coordination->publication_mutex)
            throw std::invalid_argument("metadata open requires its coordination writer lock");
        return MetadataWriteGuard(state_, std::move(lock));
    }

	MetadataSnapshotPin::MetadataSnapshotPin(std::shared_ptr<MetadataSnapshotRegistryState> state,
											 Superblock superblock, std::shared_ptr<MetadataPageReadContext> readContext) noexcept :
		state_(std::move(state)), superblock_(superblock), read_context_(std::move(readContext)) {}

	MetadataSnapshotPin::~MetadataSnapshotPin() { release(); }

	MetadataSnapshotPin::MetadataSnapshotPin(MetadataSnapshotPin &&other) noexcept :
		state_(std::move(other.state_)), superblock_(other.superblock_), read_context_(std::move(other.read_context_)) {
		other.superblock_ = {};
	}

	MetadataSnapshotPin &MetadataSnapshotPin::operator=(MetadataSnapshotPin &&other) noexcept {
		if (this != &other) {
			release();
			state_ = std::move(other.state_);
			superblock_ = other.superblock_;
			read_context_ = std::move(other.read_context_);
			other.superblock_ = {};
		}
		return *this;
	}

	void MetadataSnapshotPin::release() {
		if (state_) {
			releaseSnapshot(state_, superblock_);
			read_context_.reset();
			state_.reset();
			superblock_ = {};
		}
	}

	MetadataWriteGuard::MetadataWriteGuard(std::shared_ptr<MetadataSnapshotRegistryState> state,
										   std::unique_lock<std::shared_mutex> lock,
        const std::function<void(MetadataWriteGuard &)> &initialize) :
		state_(std::move(state)), lock_(std::move(lock)) { if (initialize) initialize(*this); }

	void MetadataWriteGuard::release() {
		if (lock_.owns_lock()) {
            if (release_observer_) { release_observer_(); release_observer_ = {}; }
			lock_.unlock();
		}
		state_.reset();
	}

	MetadataSnapshotRegistry::MetadataSnapshotRegistry(SuperblockFile &bootstrap,
													   MetadataSnapshotRegistryLimits limits,
                                                       std::shared_ptr<std::pmr::memory_resource> memoryOwner,
                                                       std::shared_ptr<std::pmr::memory_resource> controlOwner,
                                                       std::shared_ptr<MetadataSnapshotCoordination> coordination) :
        state_(std::allocate_shared<MetadataSnapshotRegistryState>(
            utils::OwnedPmrAllocator<MetadataSnapshotRegistryState>(controlOwner ? controlOwner : memoryOwner), bootstrap, limits, memoryOwner, controlOwner, std::move(coordination))) {
		if (limits.maximum_pins_per_generation == 0U) {
			throw std::invalid_argument("relocatable metadata snapshot registry needs a positive per-generation pin limit");
		}
	}

	MetadataSnapshotRegistry::~MetadataSnapshotRegistry() = default;

    MetadataSnapshotCoordination &MetadataSnapshotRegistry::coordinationUnderWrite() const noexcept {
        return *state_->coordination;
    }

	MetadataSnapshotPin MetadataSnapshotRegistry::openSnapshot() const {
		std::shared_lock lock(state_->coordination->publication_mutex);
		const Superblock snapshot = state_->bootstrap->recover();
		SuperblockCodec::validate(snapshot);
		// Allocate before registration so an allocation failure cannot leak a pin.
		auto readContext = std::allocate_shared<MetadataPageReadContext>(utils::OwnedPmrAllocator<MetadataPageReadContext>(state_->control_owner), snapshot, MetadataPageReadContext::MAXIMUM_CHARGED_BYTES, state_->memory_owner);
		{
			std::lock_guard snapshotsLock(state_->coordination->snapshots_mutex);
			if (state_->owned_snapshot_count == std::numeric_limits<uint64_t>::max())
				throwSnapshotRegistryError(FormatError::FERR_ARITHMETIC_OVERFLOW, "owned snapshot count overflows");
			auto [position, inserted] =
					state_->coordination->snapshots.emplace(snapshot.generation.value(), std::make_pair(snapshot, 0U));
			static_cast<void>(inserted);
			if (position->second.second >= state_->limits.maximum_pins_per_generation) {
				throwSnapshotRegistryError(FormatError::FERR_ARITHMETIC_OVERFLOW,
										   "relocatable metadata snapshot reference count overflows");
			}
			++position->second.second;
			++state_->owned_snapshot_count;
		}
		return MetadataSnapshotPin(state_, snapshot, std::move(readContext));
	}

	MetadataWriteGuard MetadataSnapshotRegistry::beginWrite() {
		return MetadataWriteGuard(state_, std::unique_lock(state_->coordination->publication_mutex));
	}

    MetadataWriteGuard MetadataSnapshotRegistry::beginWriteWithAdmission(
        const std::function<void(const Superblock &)> &admission,
        const std::function<void(MetadataWriteGuard &)> &initialize) {
        std::unique_lock lock(state_->coordination->publication_mutex);
        if (admission) admission(state_->bootstrap->recover());
        return MetadataWriteGuard(state_, std::move(lock), initialize);
    }

	std::shared_ptr<MetadataPageReadContext> MetadataSnapshotRegistry::createWriterReadContext(const MetadataWriteGuard &guard,
																	   const Superblock &current) const {
		if (!guard.isValid() || guard.state_.get() != state_.get() ||
			!sameSuperblock(state_->bootstrap->recover(), current)) {
			throwSnapshotRegistryError(
					FormatError::FERR_INVALID_STATE,
					"relocatable current snapshot pin requires this registry's active writer and durable root");
		}
		SuperblockCodec::validate(current);
		// Allocate before registration so an allocation failure cannot leak a pin.
        return std::allocate_shared<MetadataPageReadContext>(utils::OwnedPmrAllocator<MetadataPageReadContext>(state_->control_owner), current, MetadataPageReadContext::MAXIMUM_CHARGED_BYTES, state_->memory_owner);
    }

    MetadataSnapshotPin MetadataSnapshotRegistry::pinCurrentUnderWrite(const MetadataWriteGuard &guard,
        const Superblock &current) const {
        auto readContext = createWriterReadContext(guard, current);
		{
			std::lock_guard snapshotsLock(state_->coordination->snapshots_mutex);
			if (state_->owned_snapshot_count == std::numeric_limits<uint64_t>::max())
				throwSnapshotRegistryError(FormatError::FERR_ARITHMETIC_OVERFLOW, "owned snapshot count overflows");
			auto [position, inserted] =
					state_->coordination->snapshots.emplace(current.generation.value(), std::make_pair(current, 0U));
			static_cast<void>(inserted);
			if (position->second.second >= state_->limits.maximum_pins_per_generation) {
				throwSnapshotRegistryError(FormatError::FERR_ARITHMETIC_OVERFLOW,
										   "relocatable metadata snapshot reference count overflows");
			}
			++position->second.second;
			++state_->owned_snapshot_count;
		}
		return MetadataSnapshotPin(state_, current, std::move(readContext));
	}

	void MetadataSnapshotRegistry::reclaimAfterPublication(const MetadataWriteGuard &guard,
														   MetadataPagePoolAllocator &allocator,
														   const Superblock &current, bool force) const {
		if (!guard.isValid() || guard.state_.get() != state_.get()) {
			throwSnapshotRegistryError(FormatError::FERR_INVALID_STATE,
									   "relocatable metadata reclamation requires this registry's active writer guard");
		}
		if (!sameSuperblock(state_->bootstrap->recover(), current)) {
			throwSnapshotRegistryError(FormatError::FERR_INVALID_STATE,
									   "relocatable metadata reclamation requires the newest durable Superblock");
		}
        auto retain = activeSuperblocks(*state_);
        if (testRetainPreviousMetadata) {
            const auto a = SuperblockCodec::decode(state_->bootstrap->readSlot(0));
            const auto b = SuperblockCodec::decode(state_->bootstrap->readSlot(1));
            if ((a==current)==(b==current))
                throwSnapshotRegistryError(FormatError::FERR_INVALID_STATE,"test recovery roots are ambiguous");
            const auto &prior = a==current ? b : a;
            if(prior.database_id!=current.database_id || prior.generation.value()+1!=current.generation.value())
                throwSnapshotRegistryError(FormatError::FERR_INVALID_STATE,"test guard requires exact predecessor");
            retain.push_back(prior); // allocator only, not a registered reader
        }
        allocator.reclaimUnreachable(current, retain, force);
	}

	bool MetadataSnapshotRegistry::anyActiveSnapshot(
			const MetadataWriteGuard &guard, const std::function<bool(const Superblock &)> &predicate) const {
		if (!guard.isValid() || guard.state_.get() != state_.get() || !predicate) {
			throwSnapshotRegistryError(
					FormatError::FERR_INVALID_STATE,
					"relocatable active snapshot inspection requires this registry's active writer and predicate");
		}
		std::lock_guard lock(state_->coordination->snapshots_mutex);
		for (const auto &[generation, snapshot]: state_->coordination->snapshots) {
			static_cast<void>(generation);
			if (predicate(snapshot.first)) {
				return true;
			}
		}
		return false;
	}

	uint64_t MetadataSnapshotRegistry::activeSnapshotCount() const {
        return snapshotPressure().active_snapshot_count;
    }

	uint64_t MetadataSnapshotRegistry::ownedSnapshotCount() const {
		std::lock_guard lock(state_->coordination->snapshots_mutex);
		return state_->owned_snapshot_count;
	}

    MetadataSnapshotPressure MetadataSnapshotRegistry::snapshotPressure(const MetadataSnapshotPin *exclude) const {
        if (exclude && !owns(*exclude))
            throw std::invalid_argument("snapshot pressure exclusion must be a live pin from this registry");
        const auto excluded = exclude ? exclude->superblock().generation : Generation{};
        std::lock_guard lock(state_->coordination->snapshots_mutex);
        MetadataSnapshotPressure result;
        for (const auto &[generation, snapshot] : state_->coordination->snapshots) {
            const uint64_t count = snapshot.second - static_cast<uint64_t>(excluded.value() == generation);
            if (!count) continue;
            result.active_snapshot_count += count;
            if (!result.oldest_generation.isValid()) result.oldest_generation = Generation(generation);
        }
        return result;
    }

	bool MetadataSnapshotRegistry::owns(const MetadataSnapshotPin &snapshot) const {
		return snapshot.isValid() && snapshot.state_.get() == state_.get();
	}

} // namespace graph::storage
