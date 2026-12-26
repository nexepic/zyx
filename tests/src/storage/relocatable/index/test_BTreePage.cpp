/**
 * @file test_BTreePage.cpp
 * @brief Explicit codec and corruption tests for relocatable B+Tree page records.
 *
 * @copyright Copyright (c) 2026 Nexepic
 * @license Apache-2.0
 **/

#include <algorithm>
#include <array>
#include <functional>
#include <random>
#include <vector>

#include <gtest/gtest.h>

#include "graph/storage/relocatable/index/BTreePage.hpp"
#include "graph/debug/PerfTrace.hpp"
#include "graph/query/execution/MaterializedByteBudget.hpp"
#include "graph/core/PropertyDecodeAllocationScope.hpp"

using namespace graph::storage;

namespace {

	void expectFormatError(const std::function<void()> &operation, FormatError expected) {
		try {
			operation();
			FAIL() << "Expected FormatException";
		} catch (const FormatException &error) {
			EXPECT_EQ(error.error(), expected);
		}
	}

	BTreePageHeader leafHeader() {
		BTreePageHeader result;
		result.index_id = 7;
		result.page_id = PageId(11);
		result.generation = Generation(3);
		result.kind = BTreeNodeKind::BPN_LEAF;
		result.left_sibling = PageId(10);
		result.right_sibling = PageId(12);
		result.entry_count = 2;
		return result;
	}

} // namespace

TEST(RelocatableBTreePageCodecTest, DecodingBorrowsTheRetainedPredecessorInsteadOfCopyingItsKey) {
    class KeyAllocations final : public graph::utils::UnmanagedAllocationResource {
    public:
        size_t key_allocations = 0U;
        size_t proxy_allocations = 0U;
        size_t live = 0U;
        void reserveUnmanaged(size_t bytes) override {
            if (bytes == 257U) ++key_allocations;
            if (bytes != 0U && bytes == graph::utils::detail::standardContainerProxyBytes())
                ++proxy_allocations;
            live += bytes;
        }
        void releaseUnmanaged(size_t bytes) noexcept override { live -= bytes; }
    private:
        void *do_allocate(size_t bytes, size_t alignment) override {
            return std::pmr::new_delete_resource()->allocate(bytes, alignment);
        }
        void do_deallocate(void *p, size_t bytes, size_t alignment) override {
            std::pmr::new_delete_resource()->deallocate(p, bytes, alignment);
        }
        bool do_is_equal(const std::pmr::memory_resource &other) const noexcept override { return this == &other; }
    };
    BTreePageEntry input;
    input.key.resize(257U, std::byte{'k'});
    input.value_or_child = 19U;
    auto encoded = PackedBTreePageCodec::encode(BTreeNodeKind::BPN_LEAF, std::span(&input, 1U));
    auto memory = std::make_shared<KeyAllocations>();
    {
        graph::utils::OwnedAllocationScope scope(memory);
        auto decoded = PackedBTreePageCodec::decode(BTreeNodeKind::BPN_LEAF, encoded);
        ASSERT_EQ(decoded.size(), 1U);
        EXPECT_EQ(decoded.front(), input);
        EXPECT_EQ(memory->key_allocations, 1U);
        // Offsets, entries and the final key each own a proxy on MSVC.
        // Allow one non-elided return, but no temporary key/entry moves.
        EXPECT_LE(memory->proxy_allocations, 4U);
        std::fill(encoded.begin(), encoded.end(), std::byte{});
        EXPECT_EQ(decoded.front(), input);
        EXPECT_GT(memory->live, 0U);
    }
    EXPECT_EQ(memory->live, 0U);
}

TEST(RelocatableBTreePageCodecTest, ValidatesNewPageWithoutChecksumWorkAndRejectsMalformedMetadata) {
	auto header = leafHeader();
	header.entry_count = 0;
	PageOwnerHeader owner;
	owner.page_id = header.page_id;
	owner.owner_id = header.index_id;
	owner.kind = PageOwnerKind::POK_INDEX;
	owner.generation = header.generation;
	owner.committed_lsn = LogSequenceNumber(5);
	owner.payload_bytes = RSS_PAGE_OWNER_MAX_PAYLOAD_BYTES;
	const bool enabled = graph::debug::PerfTrace::areValuesEnabled();
	graph::debug::PerfTrace::reset();
	graph::debug::PerfTrace::setValueCollectionEnabled(true);
	EXPECT_NO_THROW(BTreePage::validateNewPage(owner, header));
	const auto trace = graph::debug::PerfTrace::snapshotAndReset();
	graph::debug::PerfTrace::setValueCollectionEnabled(enabled);
	EXPECT_FALSE(trace.contains("storage.checksum.bytes"));
	for (const auto change : std::vector<std::function<void(PageOwnerHeader &)>>{
		[](auto &v) { v.committed_lsn = {}; },
		[](auto &v) { v.payload_bytes = 1; },
		[](auto &v) { v.flags = UINT32_MAX; }}) {
		auto invalid = owner;
		change(invalid);
		expectFormatError([&] { BTreePage::validateNewPage(invalid, header); }, FormatError::FERR_INVALID_HEADER);
	}
	auto invalid = header;
	invalid.level = 1;
	expectFormatError([&] { BTreePage::validateNewPage(owner, invalid); }, FormatError::FERR_INVALID_HEADER);
	invalid = header;
	invalid.index_id++;
	expectFormatError([&] { BTreePage::validateNewPage(owner, invalid); }, FormatError::FERR_INVALID_STATE);
	invalid = header;
	invalid.entry_count = 1;
	expectFormatError([&] { BTreePage::validateNewPage(owner, invalid); }, FormatError::FERR_INVALID_HEADER);
}

TEST(RelocatableBTreePageCodecTest, RoundTripsLeafAndInternalPageHeaders) {
	const BTreePageHeader leaf = leafHeader();
	EXPECT_EQ(BTreePageHeaderCodec::decode(BTreePageHeaderCodec::encode(leaf)), leaf);

	BTreePageHeader internal = leaf;
	internal.page_id = PageId(20);
	internal.kind = BTreeNodeKind::BPN_INTERNAL;
	internal.level = 1;
	internal.left_sibling = {};
	internal.right_sibling = {};
	internal.leftmost_child = PageId(21);
	internal.entry_count = 1;
	EXPECT_EQ(BTreePageHeaderCodec::decode(BTreePageHeaderCodec::encode(internal)), internal);
}

TEST(RelocatableBTreePageCodecTest, RejectsMalformedPageHeaders) {
	const auto encoded = BTreePageHeaderCodec::encode(leafHeader());
	expectFormatError([&] { static_cast<void>(BTreePageHeaderCodec::decode(std::span(encoded).first(71))); },
					  FormatError::FERR_BUFFER_TOO_SMALL);
	std::vector<std::byte> oversized(encoded.begin(), encoded.end());
	oversized.push_back(std::byte{0});
	expectFormatError([&] { static_cast<void>(BTreePageHeaderCodec::decode(oversized)); },
					  FormatError::FERR_INVALID_HEADER);
	BTreePageHeader invalid = leafHeader();
	invalid.level = 1;
	expectFormatError([&] { static_cast<void>(BTreePageHeaderCodec::encode(invalid)); },
					  FormatError::FERR_INVALID_HEADER);
	invalid = leafHeader();
	invalid.kind = BTreeNodeKind::BPN_INTERNAL;
	invalid.level = 1;
	expectFormatError([&] { static_cast<void>(BTreePageHeaderCodec::encode(invalid)); },
					  FormatError::FERR_INVALID_HEADER);
	invalid = leafHeader();
	invalid.leftmost_child = PageId(99);
	expectFormatError([&] { static_cast<void>(BTreePageHeaderCodec::encode(invalid)); },
					  FormatError::FERR_INVALID_HEADER);
	invalid = leafHeader();
	invalid.kind = BTreeNodeKind::BPN_INTERNAL;
	invalid.leftmost_child = PageId(99);
	expectFormatError([&] { static_cast<void>(BTreePageHeaderCodec::encode(invalid)); },
					  FormatError::FERR_INVALID_HEADER);
	auto corrupt = encoded;
	LittleEndianCodec::writeU32(corrupt, 12, 2);
	expectFormatError([&] { static_cast<void>(BTreePageHeaderCodec::decode(corrupt)); },
					  FormatError::FERR_RESERVED_BITS);
	corrupt = encoded;
	LittleEndianCodec::writeU32(corrupt, 68, 1);
	expectFormatError([&] { static_cast<void>(BTreePageHeaderCodec::decode(corrupt)); },
					  FormatError::FERR_RESERVED_BITS);
	corrupt = encoded;
	LittleEndianCodec::writeU16(corrupt, 8, 99);
	expectFormatError([&] { static_cast<void>(BTreePageHeaderCodec::decode(corrupt)); },
					  FormatError::FERR_INVALID_HEADER);
	corrupt = encoded;
	LittleEndianCodec::writeU16(corrupt, 4, 1);
	expectFormatError([&] { static_cast<void>(BTreePageHeaderCodec::decode(corrupt)); },
					  FormatError::FERR_UNSUPPORTED_VERSION);
	corrupt = encoded;
	LittleEndianCodec::writeU32(corrupt, 0, 0U);
	expectFormatError([&] { static_cast<void>(BTreePageHeaderCodec::decode(corrupt)); },
					  FormatError::FERR_INVALID_MAGIC);
	corrupt = encoded;
	LittleEndianCodec::writeU16(corrupt, 6, 0U);
	expectFormatError([&] { static_cast<void>(BTreePageHeaderCodec::decode(corrupt)); },
					  FormatError::FERR_INVALID_HEADER);
	invalid = leafHeader();
	invalid.kind = BTreeNodeKind::BPN_INTERNAL;
	invalid.level = 1;
	invalid.leftmost_child = PageId(99);
	invalid.leaf_value_layout = BTreeLeafValueLayout::BLVL_EMPTY;
	expectFormatError([&] { static_cast<void>(BTreePageHeaderCodec::encode(invalid)); },
					  FormatError::FERR_INVALID_HEADER);
}

TEST(RelocatableBTreePageCodecTest, RoundTripsVariableKeysAndRejectsMalformedEntries) {
	const BTreePageEntry entry{{std::byte{0x00}, std::byte{0xFF}, std::byte{0x42}}, 123};
	const std::vector<std::byte> encoded = BTreePageEntryCodec::encode(entry);
	EXPECT_EQ(BTreePageEntryCodec::encodedSize(entry), encoded.size());
	EXPECT_EQ(BTreePageEntryCodec::decode(encoded), entry);
	expectFormatError([&] { static_cast<void>(BTreePageEntryCodec::decode(std::span(encoded).first(31))); },
					  FormatError::FERR_BUFFER_TOO_SMALL);
	auto corrupt = encoded;
	LittleEndianCodec::writeU32(corrupt, 8, 4);
	expectFormatError([&] { static_cast<void>(BTreePageEntryCodec::decode(corrupt)); },
					  FormatError::FERR_INVALID_HEADER);
	corrupt = encoded;
	LittleEndianCodec::writeU32(corrupt, 12, 1);
	expectFormatError([&] { static_cast<void>(BTreePageEntryCodec::decode(corrupt)); },
					  FormatError::FERR_RESERVED_BITS);
	corrupt = encoded;
	LittleEndianCodec::writeU64(corrupt, 24, 1);
	expectFormatError([&] { static_cast<void>(BTreePageEntryCodec::decode(corrupt)); },
					  FormatError::FERR_RESERVED_BITS);
	const BTreePageEntry empty{{}, 0};
	EXPECT_EQ(BTreePageEntryCodec::encodedSize(empty), BTreePageEntryCodec::encode(empty).size());
	EXPECT_EQ(BTreePageEntryCodec::decode(BTreePageEntryCodec::encode(empty)), empty);
}

TEST(RelocatableBTreePageCodecTest, StoresOrderedEntriesInPackedPayload) {
	PageOwnerHeader owner;
	owner.page_id = PageId(41);
	owner.owner_id = 17;
	owner.kind = PageOwnerKind::POK_INDEX;
	owner.payload_bytes = RSS_PAGE_OWNER_MAX_PAYLOAD_BYTES;
	owner.generation = Generation(2);
	owner.committed_lsn = LogSequenceNumber(9);
	BTreePageHeader header;
	header.index_id = owner.owner_id;
	header.page_id = owner.page_id;
	header.generation = owner.generation;
	BTreePage page = BTreePage::create(owner, header);
	page.insert({{std::byte{'b'}}, 2});
	page.insert({{std::byte{'a'}}, 1});
	ASSERT_EQ(page.header().entry_count, 2U);
	const std::vector<BTreePageEntry> entries = page.entries();
	ASSERT_EQ(entries.size(), 2U);
	EXPECT_EQ(entries[0].key, std::vector<std::byte>({std::byte{'a'}}));
	EXPECT_EQ(entries[1].key, std::vector<std::byte>({std::byte{'b'}}));
	expectFormatError([&] { page.insert({{std::byte{'a'}}, 3}); }, FormatError::FERR_INVALID_STATE);
	page.erase(std::array{std::byte{'a'}});
	EXPECT_EQ(page.header().entry_count, 1U);
	expectFormatError([&] { page.erase(std::array{std::byte{'a'}}); }, FormatError::FERR_INVALID_STATE);
	expectFormatError([&] { page.erase(std::array{std::byte{'z'}}); }, FormatError::FERR_INVALID_STATE);
	BTreePage reopened = BTreePage::open(owner, page.serialize());
	EXPECT_EQ(reopened.entries(), (std::vector<BTreePageEntry>{{{std::byte{'b'}}, 2}}));

	BTreePageHeader internal = header;
	internal.page_id = PageId(42);
	internal.kind = BTreeNodeKind::BPN_INTERNAL;
	internal.level = 1;
	internal.leftmost_child = PageId(43);
	owner.page_id = internal.page_id;
	BTreePage internalPage = BTreePage::create(owner, internal);
	expectFormatError([&] { internalPage.insert({{std::byte{'a'}}, 0}); }, FormatError::FERR_INVALID_HEADER);
	internalPage.insert({{std::byte{'a'}}, PageId(44).value()});
	EXPECT_EQ(internalPage.entries().front().value_or_child, 44U);
}

TEST(RelocatableBTreePageCodecTest, BulkMaterializesOneValidatedPackedPayload) {
	PageOwnerHeader owner;
	owner.page_id = PageId(51);
	owner.owner_id = 17;
	owner.kind = PageOwnerKind::POK_INDEX;
	owner.payload_bytes = RSS_PAGE_OWNER_MAX_PAYLOAD_BYTES;
	owner.generation = Generation(2);
	owner.committed_lsn = LogSequenceNumber(9);
	BTreePageHeader header;
	header.index_id = owner.owner_id;
	header.page_id = owner.page_id;
	header.generation = owner.generation;
	const std::vector<BTreePageEntry> entries = {
			{{std::byte{'a'}}, 1U},
			{{std::byte{'b'}}, 2U},
			{{std::byte{'c'}}, 3U},
	};

	BTreePage page = BTreePage::createWithEntries(owner, header, entries);
	EXPECT_EQ(page.header().entry_count, entries.size());
	EXPECT_EQ(page.entries(), entries);
	EXPECT_EQ(BTreePage::open(owner, page.serialize()).entries(), entries);

	header.entry_count = 1U;
	expectFormatError([&] { static_cast<void>(BTreePage::createWithEntries(owner, header, entries)); },
					  FormatError::FERR_INVALID_HEADER);
	header.entry_count = 0U;
	const std::vector<BTreePageEntry> unordered = {
			{{std::byte{'b'}}, 2U},
			{{std::byte{'a'}}, 1U},
	};
	expectFormatError([&] { static_cast<void>(BTreePage::createWithEntries(owner, header, unordered)); },
					  FormatError::FERR_INVALID_HEADER);
}

TEST(RelocatableBTreePageCodecTest, RejectsOrExactlyRoundTripsEverySingleBitIndexPageMutation) {
	PageOwnerHeader owner;
	owner.page_id = PageId(61U);
	owner.owner_id = 17U;
	owner.kind = PageOwnerKind::POK_INDEX;
	owner.payload_bytes = RSS_PAGE_OWNER_MAX_PAYLOAD_BYTES;
	owner.generation = Generation(2U);
	owner.committed_lsn = LogSequenceNumber(9U);
	BTreePageHeader header;
	header.index_id = owner.owner_id;
	header.page_id = owner.page_id;
	header.generation = owner.generation;
	std::vector<BTreePageEntry> entries;
	entries.reserve(17U);
	for (uint8_t suffix = 0U; suffix < 17U; ++suffix) {
		std::vector<std::byte> key(24U, std::byte{'p'});
		key.push_back(static_cast<std::byte>(suffix));
		entries.push_back({std::move(key), static_cast<uint64_t>(suffix) + 1U});
	}
	const std::vector<std::byte> canonical = BTreePage::createWithEntries(owner, header, entries).serialize();
	ASSERT_EQ(canonical.size(), RSS_PAGE_OWNER_MAX_PAYLOAD_BYTES);

	for (size_t byteOffset = 0U; byteOffset < canonical.size(); ++byteOffset) {
		for (uint8_t bit = 0U; bit < 8U; ++bit) {
			std::vector<std::byte> mutation = canonical;
			mutation[byteOffset] ^= std::byte{static_cast<unsigned char>(1U << bit)};
			try {
				const BTreePage decoded = BTreePage::open(owner, mutation);
				EXPECT_EQ(decoded.serialize(), mutation)
						<< "index-page mutation was normalized at byte " << byteOffset << ", bit "
						<< static_cast<unsigned>(bit);
			} catch (const FormatException &) {
				// Invalid owner, slot, packed payload, or key state must fail closed.
			}
		}
	}
}

TEST(RelocatableBTreePageCodecTest, FindsKeysAcrossPackedRestartGroups) {
	std::vector<BTreePageEntry> entries;
	entries.reserve(19U);
	for (uint8_t suffix = 0U; suffix < 19U; ++suffix) {
		std::vector<std::byte> key(48U, std::byte{'p'});
		key.push_back(static_cast<std::byte>(suffix));
		entries.push_back({std::move(key), static_cast<uint64_t>(suffix) + 100U});
	}
	const std::vector<std::byte> encoded = PackedBTreePageCodec::encode(BTreeNodeKind::BPN_LEAF, entries);
	EXPECT_EQ(PackedBTreePageCodec::entryCount(encoded), entries.size());
	for (const size_t index: {0U, 7U, 8U, 15U, 16U, 18U}) {
		const auto found = PackedBTreePageCodec::find(BTreeNodeKind::BPN_LEAF, encoded, entries[index].key);
		ASSERT_TRUE(found.has_value());
		EXPECT_EQ(*found, entries[index]);
	}
	std::vector<std::byte> missing(48U, std::byte{'p'});
	missing.push_back(std::byte{19});
	EXPECT_FALSE(PackedBTreePageCodec::find(BTreeNodeKind::BPN_LEAF, encoded, missing).has_value());
}

TEST(RelocatableBTreePageCodecTest, RestartSearchBorrowsProbeKeysButReturnsAnIndependentOwner) {
    class Keys final : public graph::utils::UnmanagedAllocationResource {
    public:
        size_t allocations = 0U, live = 0U;
        void reserveUnmanaged(size_t bytes) override {
            if (bytes == 257U) { ++allocations; live += bytes; }
        }
        void releaseUnmanaged(size_t bytes) noexcept override { if (bytes == 257U + graph::utils::detail::standardContainerProxyBytes()) live -= 257U; }
    private:
        void *do_allocate(size_t bytes, size_t alignment) override {
            return std::pmr::new_delete_resource()->allocate(bytes, alignment);
        }
        void do_deallocate(void *p, size_t bytes, size_t alignment) override {
            std::pmr::new_delete_resource()->deallocate(p, bytes, alignment);
        }
        bool do_is_equal(const std::pmr::memory_resource &other) const noexcept override { return this == &other; }
    };
    std::vector<BTreePageEntry> entries;
    for (unsigned i = 0; i < 33U; ++i) {
        BTreePageEntry entry;
        entry.key.resize(257U, std::byte{'k'});
        entry.key.back() = static_cast<std::byte>(i);
        entry.value_or_child = i + 1U;
        entries.push_back(std::move(entry));
    }
    auto encoded = PackedBTreePageCodec::encode(BTreeNodeKind::BPN_LEAF, entries);
    auto memory = std::make_shared<Keys>();
    {
        graph::utils::OwnedAllocationScope scope(memory);
        const auto found = PackedBTreePageCodec::find(BTreeNodeKind::BPN_LEAF, encoded, entries.front().key);
        ASSERT_TRUE(found.has_value());
        EXPECT_EQ(memory->allocations, 1U); // Only the selected restart-group entry.
        RecordProperty("restart_key_allocations", memory->allocations);
        EXPECT_EQ(memory->live, 257U);
        std::fill(encoded.begin(), encoded.end(), std::byte{});
        EXPECT_EQ(*found, entries.front()); // No stream borrow escapes the lookup.
    }
    EXPECT_EQ(memory->live, 0U);
}

TEST(RelocatableBTreePageCodecTest, RoundTripsAnOrderedKeyThatExtendsItsPredecessor) {
	const std::vector<BTreePageEntry> entries = {
			{{std::byte{'p'}}, 1U},
			{{std::byte{'p'}, std::byte{'r'}}, 2U},
			{{std::byte{'p'}, std::byte{'r'}, std::byte{'e'}}, 3U},
	};
	const std::vector<std::byte> encoded = PackedBTreePageCodec::encode(BTreeNodeKind::BPN_LEAF, entries);
	EXPECT_EQ(PackedBTreePageCodec::decode(BTreeNodeKind::BPN_LEAF, encoded), entries);
	EXPECT_EQ(PackedBTreePageCodec::find(BTreeNodeKind::BPN_LEAF, encoded, entries[1U].key),
			  std::optional<BTreePageEntry>(entries[1U]));
}

TEST(RelocatableBTreePageCodecTest, RejectsOrCanonicallyRoundTripsDeterministicFuzzedPackedPayloads) {
	// A deterministic corpus makes format failures reproducible on every platform.
	std::mt19937_64 random(0x5A59585F42545245ULL);
	std::vector<BTreePageEntry> entries;
	entries.reserve(17U);
	for (uint8_t suffix = 0U; suffix < 17U; ++suffix) {
		std::vector<std::byte> key(24U, std::byte{'p'});
		key.push_back(static_cast<std::byte>(suffix));
		entries.push_back({std::move(key), static_cast<uint64_t>(suffix) + 1U});
	}
	const std::vector<std::byte> canonical = PackedBTreePageCodec::encode(BTreeNodeKind::BPN_LEAF, entries);
	const auto assertRejectedOrCanonical = [](const std::vector<std::byte> &bytes, const size_t trial) {
		try {
			const std::vector<BTreePageEntry> decoded = PackedBTreePageCodec::decode(BTreeNodeKind::BPN_LEAF, bytes);
			EXPECT_EQ(PackedBTreePageCodec::encode(BTreeNodeKind::BPN_LEAF, decoded), bytes)
					<< "packed payload corpus trial " << trial;
		} catch (const FormatException &) {
			// Random on-disk bytes must be rejected through the typed codec boundary.
		}
	};

	for (size_t trial = 0U; trial < 256U; ++trial) {
		std::vector<std::byte> bytes(static_cast<size_t>(random() % RSS_PAGE_OWNER_MAX_PAYLOAD_BYTES) + 1U);
		for (std::byte &byte: bytes) {
			byte = static_cast<std::byte>(random() & 0xFFU);
		}
		assertRejectedOrCanonical(bytes, trial);
	}
	for (size_t trial = 0U; trial < 256U; ++trial) {
		std::vector<std::byte> mutated = canonical;
		const size_t offset = static_cast<size_t>(random() % mutated.size());
		mutated[offset] ^= static_cast<std::byte>((random() & 0xFFU) | 1U);
		assertRejectedOrCanonical(mutated, trial);
	}
}

TEST(RelocatableBTreePageCodecTest, StoresKeyOnlyLeafEntriesWithoutValueBytes) {
	const std::vector<BTreePageEntry> entries = {
			{{std::byte{'a'}}, 0U},
			{{std::byte{'b'}}, 0U},
			{{std::byte{'c'}}, 0U},
	};
	const std::vector<std::byte> keyOnly =
			PackedBTreePageCodec::encode(BTreeNodeKind::BPN_LEAF, entries, BTreeLeafValueLayout::BLVL_EMPTY);
	const std::vector<std::byte> valued = PackedBTreePageCodec::encode(BTreeNodeKind::BPN_LEAF, entries);
	EXPECT_LT(keyOnly.size(), valued.size());
	EXPECT_EQ(PackedBTreePageCodec::decode(BTreeNodeKind::BPN_LEAF, keyOnly, BTreeLeafValueLayout::BLVL_EMPTY),
			  entries);
	const auto found = PackedBTreePageCodec::find(BTreeNodeKind::BPN_LEAF, keyOnly, entries[1].key,
												  BTreeLeafValueLayout::BLVL_EMPTY);
	ASSERT_TRUE(found.has_value());
	EXPECT_EQ(*found, entries[1]);
	expectFormatError(
			[&] {
				static_cast<void>(PackedBTreePageCodec::encode(BTreeNodeKind::BPN_LEAF,
															   std::vector<BTreePageEntry>{{{std::byte{'a'}}, 1U}},
															   BTreeLeafValueLayout::BLVL_EMPTY));
			},
			FormatError::FERR_INVALID_HEADER);
}

TEST(RelocatableBTreePageCodecTest, RejectsCorruptPackedPayloadMetadataAndStreams) {
	const std::vector<BTreePageEntry> entries = {
			{{std::byte{'a'}}, 1U},
			{{std::byte{'b'}}, 2U},
	};
	const std::vector<std::byte> encoded = PackedBTreePageCodec::encode(BTreeNodeKind::BPN_LEAF, entries);

	expectFormatError([&] { static_cast<void>(PackedBTreePageCodec::decode(BTreeNodeKind::BPN_LEAF, {})); },
					  FormatError::FERR_BUFFER_TOO_SMALL);
	auto corrupt = encoded;
	LittleEndianCodec::writeU32(corrupt, 0U, 0U);
	expectFormatError([&] { static_cast<void>(PackedBTreePageCodec::decode(BTreeNodeKind::BPN_LEAF, corrupt)); },
					  FormatError::FERR_INVALID_MAGIC);
	corrupt = encoded;
	LittleEndianCodec::writeU16(corrupt, 4U, 0U);
	expectFormatError([&] { static_cast<void>(PackedBTreePageCodec::decode(BTreeNodeKind::BPN_LEAF, corrupt)); },
					  FormatError::FERR_UNSUPPORTED_VERSION);
	corrupt = encoded;
	LittleEndianCodec::writeU16(corrupt, 6U, 0U);
	expectFormatError([&] { static_cast<void>(PackedBTreePageCodec::decode(BTreeNodeKind::BPN_LEAF, corrupt)); },
					  FormatError::FERR_INVALID_HEADER);
	corrupt = encoded;
	LittleEndianCodec::writeU16(corrupt, 10U, 1U);
	expectFormatError([&] { static_cast<void>(PackedBTreePageCodec::decode(BTreeNodeKind::BPN_LEAF, corrupt)); },
					  FormatError::FERR_RESERVED_BITS);
	corrupt = encoded;
	LittleEndianCodec::writeU16(corrupt, 8U, 0U);
	expectFormatError([&] { static_cast<void>(PackedBTreePageCodec::decode(BTreeNodeKind::BPN_LEAF, corrupt)); },
					  FormatError::FERR_INVALID_HEADER);
	corrupt = encoded;
	LittleEndianCodec::writeU32(corrupt, 16U, 2U);
	expectFormatError([&] { static_cast<void>(PackedBTreePageCodec::decode(BTreeNodeKind::BPN_LEAF, corrupt)); },
					  FormatError::FERR_INVALID_HEADER);
	corrupt = encoded;
	LittleEndianCodec::writeU32(corrupt, 20U, LittleEndianCodec::readU32(corrupt, 20U) + 1U);
	expectFormatError([&] { static_cast<void>(PackedBTreePageCodec::decode(BTreeNodeKind::BPN_LEAF, corrupt)); },
					  FormatError::FERR_INVALID_HEADER);

	corrupt = encoded;
	const uint32_t streamBytes = LittleEndianCodec::readU32(corrupt, 20U);
	LittleEndianCodec::writeU32(corrupt, 32U, streamBytes);
	expectFormatError([&] { static_cast<void>(PackedBTreePageCodec::decode(BTreeNodeKind::BPN_LEAF, corrupt)); },
					  FormatError::FERR_INVALID_HEADER);
	corrupt = encoded;
	LittleEndianCodec::writeU32(corrupt, 32U, 1U);
	expectFormatError([&] { static_cast<void>(PackedBTreePageCodec::decode(BTreeNodeKind::BPN_LEAF, corrupt)); },
					  FormatError::FERR_INVALID_HEADER);

	const size_t streamOffset = 32U + sizeof(uint32_t);
	corrupt = encoded;
	corrupt[streamOffset] = std::byte{1U};
	expectFormatError([&] { static_cast<void>(PackedBTreePageCodec::decode(BTreeNodeKind::BPN_LEAF, corrupt)); },
					  FormatError::FERR_INVALID_HEADER);
	corrupt = encoded;
	corrupt.push_back(std::byte{0U});
	LittleEndianCodec::writeU32(corrupt, 20U, LittleEndianCodec::readU32(encoded, 20U) + 1U);
	expectFormatError([&] { static_cast<void>(PackedBTreePageCodec::decode(BTreeNodeKind::BPN_LEAF, corrupt)); },
					  FormatError::FERR_INVALID_HEADER);
}

TEST(RelocatableBTreePageCodecTest, RejectsInvalidPackedLayoutsAndTruncatedEntryValues) {
	const std::vector<BTreePageEntry> unordered = {
			{{std::byte{'b'}}, 1U},
			{{std::byte{'a'}}, 2U},
	};
	expectFormatError([&] { static_cast<void>(PackedBTreePageCodec::encode(BTreeNodeKind::BPN_LEAF, unordered)); },
					  FormatError::FERR_INVALID_HEADER);
	expectFormatError(
			[&] {
				static_cast<void>(PackedBTreePageCodec::encode(BTreeNodeKind::BPN_INTERNAL,
															   std::vector<BTreePageEntry>{{{std::byte{'a'}}, 0U}}));
			},
			FormatError::FERR_INVALID_HEADER);
	expectFormatError(
			[&] {
				static_cast<void>(PackedBTreePageCodec::encode(static_cast<BTreeNodeKind>(0xffU), {},
															   BTreeLeafValueLayout::BLVL_U64));
			},
			FormatError::FERR_INVALID_HEADER);
	expectFormatError(
			[&] {
				static_cast<void>(PackedBTreePageCodec::encode(BTreeNodeKind::BPN_LEAF, {},
															   static_cast<BTreeLeafValueLayout>(0xffU)));
			},
			FormatError::FERR_INVALID_HEADER);
	expectFormatError(
			[&] {
				static_cast<void>(PackedBTreePageCodec::encode(BTreeNodeKind::BPN_INTERNAL, {},
															   BTreeLeafValueLayout::BLVL_EMPTY));
			},
			FormatError::FERR_INVALID_HEADER);

	const std::vector<BTreePageEntry> oneEntry = {{{std::byte{'a'}}, 300U}};
	auto truncated = PackedBTreePageCodec::encode(BTreeNodeKind::BPN_LEAF, oneEntry);
	truncated.pop_back();
	LittleEndianCodec::writeU32(truncated, 20U, LittleEndianCodec::readU32(truncated, 20U) - 1U);
	expectFormatError([&] { static_cast<void>(PackedBTreePageCodec::decode(BTreeNodeKind::BPN_LEAF, truncated)); },
					  FormatError::FERR_BUFFER_TOO_SMALL);
}

TEST(RelocatableBTreePageCodecTest, RejectsPackedEntryStreamsThatDisagreeWithTheirMetadata) {
	std::vector<BTreePageEntry> restartEntries;
	for (uint8_t suffix = 0U; suffix < RSS_BTREE_PACKED_RESTART_INTERVAL + 1U; ++suffix) {
		restartEntries.push_back(
				{{std::byte{'k'}, static_cast<std::byte>(suffix)}, static_cast<uint64_t>(suffix) + 1U});
	}
	auto corrupt = PackedBTreePageCodec::encode(BTreeNodeKind::BPN_LEAF, restartEntries);
	LittleEndianCodec::writeU32(corrupt, 36U, 1U);
	expectFormatError([&] { static_cast<void>(PackedBTreePageCodec::decode(BTreeNodeKind::BPN_LEAF, corrupt)); },
					  FormatError::FERR_INVALID_HEADER);
	corrupt = PackedBTreePageCodec::encode(BTreeNodeKind::BPN_LEAF, restartEntries);
	LittleEndianCodec::writeU32(corrupt, 36U, 0U);
	expectFormatError([&] { static_cast<void>(PackedBTreePageCodec::decode(BTreeNodeKind::BPN_LEAF, corrupt)); },
					  FormatError::FERR_INVALID_HEADER);

	const std::vector<BTreePageEntry> entries = {
			{{std::byte{'a'}}, 1U},
			{{std::byte{'b'}}, 2U},
	};
	corrupt = PackedBTreePageCodec::encode(BTreeNodeKind::BPN_LEAF, entries);
	LittleEndianCodec::writeU32(corrupt, 12U, 3U);
	expectFormatError([&] { static_cast<void>(PackedBTreePageCodec::decode(BTreeNodeKind::BPN_LEAF, corrupt)); },
					  FormatError::FERR_BUFFER_TOO_SMALL);
	corrupt = PackedBTreePageCodec::encode(BTreeNodeKind::BPN_LEAF, entries);
	constexpr size_t streamOffset = 32U + sizeof(uint32_t);
	corrupt[streamOffset + 6U] = std::byte{'a'};
	expectFormatError([&] { static_cast<void>(PackedBTreePageCodec::decode(BTreeNodeKind::BPN_LEAF, corrupt)); },
					  FormatError::FERR_INVALID_HEADER);
	corrupt = PackedBTreePageCodec::encode(BTreeNodeKind::BPN_LEAF, entries);
	corrupt[streamOffset + 4U] = std::byte{2U};
	expectFormatError([&] { static_cast<void>(PackedBTreePageCodec::decode(BTreeNodeKind::BPN_LEAF, corrupt)); },
					  FormatError::FERR_INVALID_HEADER);

	const std::vector<BTreePageEntry> internalEntries = {{{std::byte{'a'}}, PageId(1U).value()}};
	const std::vector<std::byte> validInternal =
			PackedBTreePageCodec::encode(BTreeNodeKind::BPN_INTERNAL, internalEntries);
	EXPECT_EQ(PackedBTreePageCodec::find(BTreeNodeKind::BPN_INTERNAL, validInternal, internalEntries.front().key),
			  std::optional<BTreePageEntry>(internalEntries.front()));
	corrupt = PackedBTreePageCodec::encode(BTreeNodeKind::BPN_INTERNAL, internalEntries);
	corrupt.back() = std::byte{0U};
	expectFormatError([&] { static_cast<void>(PackedBTreePageCodec::decode(BTreeNodeKind::BPN_INTERNAL, corrupt)); },
					  FormatError::FERR_INVALID_HEADER);
	expectFormatError(
			[&] {
				static_cast<void>(
						PackedBTreePageCodec::find(BTreeNodeKind::BPN_INTERNAL, corrupt, internalEntries.front().key));
			},
			FormatError::FERR_INVALID_HEADER);

	corrupt = PackedBTreePageCodec::encode(BTreeNodeKind::BPN_LEAF, entries);
	LittleEndianCodec::writeU32(corrupt, 12U, 3U);
	const std::array<std::byte, 1U> missingKey = {std::byte{'z'}};
	expectFormatError(
			[&] { static_cast<void>(PackedBTreePageCodec::find(BTreeNodeKind::BPN_LEAF, corrupt, missingKey)); },
			FormatError::FERR_BUFFER_TOO_SMALL);

	const std::vector<std::byte> empty = PackedBTreePageCodec::encode(BTreeNodeKind::BPN_LEAF, {});
	EXPECT_TRUE(PackedBTreePageCodec::decode(BTreeNodeKind::BPN_LEAF, empty).empty());
	EXPECT_FALSE(PackedBTreePageCodec::find(BTreeNodeKind::BPN_LEAF, empty, missingKey).has_value());
	corrupt = PackedBTreePageCodec::encode(BTreeNodeKind::BPN_LEAF, entries);
	LittleEndianCodec::writeU16(corrupt, 8U, 1U);
	expectFormatError([&] { static_cast<void>(PackedBTreePageCodec::decode(BTreeNodeKind::BPN_LEAF, corrupt)); },
					  FormatError::FERR_INVALID_HEADER);

	const std::vector<BTreePageEntry> oneEntry = {{{std::byte{'a'}}, 1U}};
	corrupt = PackedBTreePageCodec::encode(BTreeNodeKind::BPN_LEAF, oneEntry);
	corrupt[streamOffset + 1U] = std::byte{10U};
	expectFormatError([&] { static_cast<void>(PackedBTreePageCodec::decode(BTreeNodeKind::BPN_LEAF, corrupt)); },
					  FormatError::FERR_INVALID_HEADER);

	corrupt = PackedBTreePageCodec::encode(BTreeNodeKind::BPN_LEAF, oneEntry);
	constexpr size_t overflowingVarintBytes = 10U;
	corrupt.resize(streamOffset + overflowingVarintBytes, std::byte{0x80U});
	LittleEndianCodec::writeU32(corrupt, 20U, overflowingVarintBytes);
	for (size_t index = 0U; index < overflowingVarintBytes - 1U; ++index) {
		corrupt[streamOffset + index] = std::byte{0x80U};
	}
	corrupt.back() = std::byte{0xfeU};
	expectFormatError([&] { static_cast<void>(PackedBTreePageCodec::decode(BTreeNodeKind::BPN_LEAF, corrupt)); },
					  FormatError::FERR_ARITHMETIC_OVERFLOW);

	const std::vector<BTreePageEntry> prefixEntries = {
			{{std::byte{'a'}}, 1U},
			{{std::byte{'a'}, std::byte{'b'}}, 2U},
	};
	EXPECT_EQ(PackedBTreePageCodec::decode(BTreeNodeKind::BPN_LEAF,
										   PackedBTreePageCodec::encode(BTreeNodeKind::BPN_LEAF, prefixEntries)),
			  prefixEntries);
	corrupt = PackedBTreePageCodec::encode(BTreeNodeKind::BPN_LEAF, prefixEntries);
	constexpr size_t firstEntryBytes = 4U;
	constexpr size_t suffixVarintOffset = streamOffset + firstEntryBytes + 1U;
	constexpr size_t maximumVarintBytes = 10U;
	corrupt.resize(suffixVarintOffset + maximumVarintBytes, std::byte{0U});
	LittleEndianCodec::writeU32(corrupt, 20U, static_cast<uint32_t>(corrupt.size() - streamOffset));
	for (size_t index = 0U; index + 1U < maximumVarintBytes; ++index) {
		corrupt[suffixVarintOffset + index] = std::byte{0xffU};
	}
	corrupt.back() = std::byte{0x01U};
	expectFormatError([&] { static_cast<void>(PackedBTreePageCodec::decode(BTreeNodeKind::BPN_LEAF, corrupt)); },
					  FormatError::FERR_INVALID_HEADER);
}

TEST(RelocatableBTreePageCodecTest, RebindsTypedOwnerWithoutChangingTheLogicalTreePage) {
	PageOwnerHeader sourceOwner;
	sourceOwner.page_id = PageId(41);
	sourceOwner.owner_id = 17;
	sourceOwner.kind = PageOwnerKind::POK_INDEX;
	sourceOwner.payload_bytes = RSS_PAGE_OWNER_MAX_PAYLOAD_BYTES;
	sourceOwner.generation = Generation(2);
	sourceOwner.committed_lsn = LogSequenceNumber(9);
	BTreePageHeader header;
	header.index_id = sourceOwner.owner_id;
	header.page_id = sourceOwner.page_id;
	header.generation = sourceOwner.generation;
	header.left_sibling = PageId(40);
	header.right_sibling = PageId(42);
	BTreePage source = BTreePage::create(sourceOwner, header);
	source.insert({{std::byte{'b'}}, 2});
	source.insert({{std::byte{'a'}}, 1});

	PageOwnerHeader destinationOwner = sourceOwner;
	destinationOwner.generation = Generation(3);
	destinationOwner.committed_lsn = LogSequenceNumber(10);
	const BTreePage relocated = source.rebindOwner(destinationOwner);
	EXPECT_EQ(relocated.header().page_id, sourceOwner.page_id);
	EXPECT_EQ(relocated.header().index_id, sourceOwner.owner_id);
	EXPECT_EQ(relocated.header().generation, destinationOwner.generation);
	EXPECT_EQ(relocated.header().left_sibling, header.left_sibling);
	EXPECT_EQ(relocated.header().right_sibling, header.right_sibling);
	EXPECT_EQ(relocated.entries(), source.entries());
	EXPECT_EQ(relocated.slottedPage().pageGeneration(), destinationOwner.generation);
	EXPECT_EQ(relocated.slottedPage().ownerCommittedLsn(), destinationOwner.committed_lsn);

	PageOwnerHeader invalidOwner = destinationOwner;
	invalidOwner.owner_id = 18;
	expectFormatError([&] { static_cast<void>(source.rebindOwner(invalidOwner)); }, FormatError::FERR_INVALID_STATE);
	invalidOwner = destinationOwner;
	invalidOwner.generation = {};
	expectFormatError([&] { static_cast<void>(source.rebindOwner(invalidOwner)); }, FormatError::FERR_INVALID_STATE);
	invalidOwner = destinationOwner;
	invalidOwner.committed_lsn = {};
	expectFormatError([&] { static_cast<void>(source.rebindOwner(invalidOwner)); }, FormatError::FERR_INVALID_STATE);
}

TEST(RelocatableBTreePageCodecTest, RejectsAReusedPackedPayloadSlotGeneration) {
	PageOwnerHeader owner;
	owner.page_id = PageId(61U);
	owner.owner_id = 17U;
	owner.kind = PageOwnerKind::POK_INDEX;
	owner.payload_bytes = RSS_PAGE_OWNER_MAX_PAYLOAD_BYTES;
	owner.generation = Generation(2U);
	owner.committed_lsn = LogSequenceNumber(10U);
	BTreePageHeader header;
	header.index_id = owner.owner_id;
	header.page_id = owner.page_id;
	header.generation = owner.generation;

	SlottedPage malformed = SlottedPage::create(owner);
	static_cast<void>(malformed.insert(BTreePageHeaderCodec::encode(header)));
	const std::vector<std::byte> emptyPayload = PackedBTreePageCodec::encode(BTreeNodeKind::BPN_LEAF, {});
	const SlottedSlotReference originalPayload = malformed.insert(emptyPayload);
	ASSERT_EQ(originalPayload.slot_id, 1U);
	ASSERT_EQ(originalPayload.generation, 1U);
	malformed.erase(originalPayload);
	const SlottedSlotReference reusedPayload = malformed.insert(emptyPayload);
	ASSERT_EQ(reusedPayload.slot_id, originalPayload.slot_id);
	ASSERT_EQ(reusedPayload.generation, 2U);

	expectFormatError([&] { static_cast<void>(BTreePage::open(owner, malformed.serialize())); },
					  FormatError::FERR_INVALID_HEADER);
}

TEST(RelocatableBTreePageCodecTest, RejectsAReusedHeaderSlotAndAHeaderThatDisagreesWithItsOwner) {
	PageOwnerHeader owner;
	owner.page_id = PageId(62U);
	owner.owner_id = 17U;
	owner.kind = PageOwnerKind::POK_INDEX;
	owner.payload_bytes = RSS_PAGE_OWNER_MAX_PAYLOAD_BYTES;
	owner.generation = Generation(2U);
	owner.committed_lsn = LogSequenceNumber(10U);
	BTreePageHeader header;
	header.index_id = owner.owner_id;
	header.page_id = owner.page_id;
	header.generation = owner.generation;
	const std::vector<std::byte> emptyPayload = PackedBTreePageCodec::encode(BTreeNodeKind::BPN_LEAF, {});

	SlottedPage reusedHeader = SlottedPage::create(owner);
	const SlottedSlotReference originalHeader = reusedHeader.insert(BTreePageHeaderCodec::encode(header));
	ASSERT_EQ(originalHeader.slot_id, 0U);
	reusedHeader.erase(originalHeader);
	const SlottedSlotReference replacementHeader = reusedHeader.insert(BTreePageHeaderCodec::encode(header));
	ASSERT_EQ(replacementHeader.slot_id, 0U);
	ASSERT_EQ(replacementHeader.generation, 2U);
	static_cast<void>(reusedHeader.insert(emptyPayload));
	expectFormatError([&] { static_cast<void>(BTreePage::open(owner, reusedHeader.serialize())); },
					  FormatError::FERR_INVALID_HEADER);

	SlottedPage foreignHeader = SlottedPage::create(owner);
	BTreePageHeader mismatched = header;
	mismatched.index_id = owner.owner_id + 1U;
	static_cast<void>(foreignHeader.insert(BTreePageHeaderCodec::encode(mismatched)));
	static_cast<void>(foreignHeader.insert(emptyPayload));
	expectFormatError([&] { static_cast<void>(BTreePage::open(owner, foreignHeader.serialize())); },
					  FormatError::FERR_INVALID_STATE);
}

TEST(RelocatableBTreePageCodecTest, FailsClosedForPageOwnershipAndSlottedRecordInvariants) {
	PageOwnerHeader owner;
	owner.page_id = PageId(51);
	owner.owner_id = 18;
	owner.kind = PageOwnerKind::POK_INDEX;
	owner.payload_bytes = RSS_PAGE_OWNER_MAX_PAYLOAD_BYTES;
	owner.generation = Generation(2);
	owner.committed_lsn = LogSequenceNumber(10);
	BTreePageHeader header;
	header.index_id = owner.owner_id;
	header.page_id = owner.page_id;
	header.generation = owner.generation;
	PageOwnerHeader wrongOwner = owner;
	wrongOwner.owner_id = 19;
	expectFormatError([&] { static_cast<void>(BTreePage::create(wrongOwner, header)); },
					  FormatError::FERR_INVALID_STATE);
	header.entry_count = 1;
	expectFormatError([&] { static_cast<void>(BTreePage::create(owner, header)); }, FormatError::FERR_INVALID_HEADER);
	header.entry_count = 0;

	SlottedPage mismatchedCount = SlottedPage::create(owner);
	header.entry_count = 1;
	static_cast<void>(mismatchedCount.insert(BTreePageHeaderCodec::encode(header)));
	expectFormatError([&] { static_cast<void>(BTreePage::open(owner, mismatchedCount.serialize())); },
					  FormatError::FERR_INVALID_HEADER);
	SlottedPage packedCountMismatch = SlottedPage::create(owner);
	static_cast<void>(packedCountMismatch.insert(BTreePageHeaderCodec::encode(header)));
	static_cast<void>(packedCountMismatch.insert(PackedBTreePageCodec::encode(BTreeNodeKind::BPN_LEAF, {})));
	expectFormatError([&] { static_cast<void>(BTreePage::open(owner, packedCountMismatch.serialize())); },
					  FormatError::FERR_INVALID_HEADER);

	SlottedPage duplicateKey = SlottedPage::create(owner);
	header.entry_count = 2;
	static_cast<void>(duplicateKey.insert(BTreePageHeaderCodec::encode(header)));
	static_cast<void>(duplicateKey.insert(BTreePageEntryCodec::encode({{std::byte{'a'}}, 2})));
	static_cast<void>(duplicateKey.insert(BTreePageEntryCodec::encode({{std::byte{'a'}}, 1})));
	expectFormatError([&] { static_cast<void>(BTreePage::open(owner, duplicateKey.serialize())); },
					  FormatError::FERR_INVALID_HEADER);

	SlottedPage legacyEntryPayload = SlottedPage::create(owner);
	header.kind = BTreeNodeKind::BPN_INTERNAL;
	header.level = 1;
	header.leftmost_child = PageId(52);
	header.entry_count = 1;
	static_cast<void>(legacyEntryPayload.insert(BTreePageHeaderCodec::encode(header)));
	static_cast<void>(legacyEntryPayload.insert(BTreePageEntryCodec::encode({{std::byte{'a'}}, 0})));
	// Per-entry slotted records are the retired version-1 page representation,
	// not a valid packed-payload slot in the current page format.
	expectFormatError([&] { static_cast<void>(BTreePage::open(owner, legacyEntryPayload.serialize())); },
					  FormatError::FERR_INVALID_MAGIC);

	BTreePage valid = BTreePage::create(owner, BTreePageHeader{owner.owner_id, owner.page_id, owner.generation});
	BTreePage *samePage = &valid;
	valid = std::move(*samePage);
	EXPECT_EQ(valid.header().page_id, owner.page_id);
	PageOwnerHeader mismatchedOpenOwner = owner;
	mismatchedOpenOwner.owner_id = 20;
	expectFormatError([&] { static_cast<void>(BTreePage::open(mismatchedOpenOwner, valid.serialize())); },
					  FormatError::FERR_INVALID_STATE);
}

TEST(RelocatableBTreePageCodecTest, DecodedCompressedKeysRemainIndependentAcrossRestartGroups) {
	std::vector<BTreePageEntry> expected;
	for (uint8_t suffix = 0U; suffix < 19U; ++suffix) {
		std::vector<std::byte> key(96U, std::byte{'p'});
		key.push_back(static_cast<std::byte>(suffix));
		expected.push_back({std::move(key), uint64_t{suffix} + 100U});
	}
	auto encoded = PackedBTreePageCodec::encode(BTreeNodeKind::BPN_LEAF, expected);
	auto first = PackedBTreePageCodec::decode(BTreeNodeKind::BPN_LEAF, encoded);
	const auto second = PackedBTreePageCodec::decode(BTreeNodeKind::BPN_LEAF, encoded);
	EXPECT_EQ(first, expected);
	EXPECT_EQ(second, expected);
	ASSERT_EQ(first.size(), expected.size());
	ASSERT_FALSE(first.front().key.empty());
	first.front().key.front() = std::byte{'x'};
	std::vector<std::byte>().swap(encoded);
	for (size_t index = 1U; index < first.size(); ++index) EXPECT_EQ(first[index], expected[index]);
	EXPECT_EQ(second, expected);
}

TEST(RelocatableBTreePageCodecTest, EntriesValidateAndReturnOnePackedDecode) {
	PageOwnerHeader owner{PageId(51), 17U, PageOwnerKind::POK_INDEX, 0U,
		RSS_PAGE_OWNER_MAX_PAYLOAD_BYTES, Generation(2), LogSequenceNumber(9)};
	BTreePageHeader header;
	header.index_id = owner.owner_id; header.page_id = owner.page_id; header.generation = owner.generation;
	const std::vector<BTreePageEntry> expected{{{std::byte{'a'}}, 1U}, {{std::byte{'b'}}, 2U}};
	const auto page = BTreePage::createWithEntries(owner, header, expected);
	const bool enabled = graph::debug::PerfTrace::areValuesEnabled();
	graph::debug::PerfTrace::reset(); graph::debug::PerfTrace::setValueCollectionEnabled(true);
	std::vector<BTreePageEntry> actual;
	EXPECT_NO_THROW(actual = page.entries());
	const auto trace = graph::debug::PerfTrace::snapshotAndReset();
	graph::debug::PerfTrace::setValueCollectionEnabled(enabled);
	EXPECT_EQ(actual, expected);
	ASSERT_TRUE(trace.contains("native_btree.read.packed_page_decodes"));
	EXPECT_EQ(trace.at("native_btree.read.packed_page_decodes").totalValue, 1);
}

TEST(RelocatableBTreePageCodecTest, RebindingPackedPagesDecodesOnceRegardlessOfEntryCount) {
	for (const auto layout : {BTreeLeafValueLayout::BLVL_U64, BTreeLeafValueLayout::BLVL_EMPTY}) {
		PageOwnerHeader owner{PageId(51), 17U, PageOwnerKind::POK_INDEX, 0U,
			RSS_PAGE_OWNER_MAX_PAYLOAD_BYTES, Generation(2), LogSequenceNumber(9)};
		BTreePageHeader header;
		header.index_id = owner.owner_id;
		header.page_id = owner.page_id;
		header.generation = owner.generation;
		header.leaf_value_layout = layout;
		std::vector<BTreePageEntry> expected;
		for (unsigned index = 0; index < 128; ++index) {
			expected.push_back({{std::byte{1}, static_cast<std::byte>(index)},
				layout == BTreeLeafValueLayout::BLVL_EMPTY ? 0U : index + 1U});
		}
		const auto source = BTreePage::createWithEntries(owner, header, expected);
		owner.generation = Generation(3);
		owner.committed_lsn = LogSequenceNumber(10);
		const bool enabled = graph::debug::PerfTrace::areValuesEnabled();
		graph::debug::PerfTrace::reset();
		graph::debug::PerfTrace::setValueCollectionEnabled(true);
		const auto rebound = source.rebindOwner(owner);
		const auto trace = graph::debug::PerfTrace::snapshotAndReset();
		graph::debug::PerfTrace::setValueCollectionEnabled(enabled);
		ASSERT_TRUE(trace.contains("native_btree.read.packed_page_decodes"));
		// One full source authentication and one final destination validation.
		EXPECT_EQ(trace.at("native_btree.read.packed_page_decodes").totalValue, 2);
		EXPECT_EQ(rebound.entries(), expected);
		EXPECT_EQ(rebound.header().generation, owner.generation);
		EXPECT_EQ(rebound.slottedPage().ownerCommittedLsn(), owner.committed_lsn);
	}
}

TEST(RelocatableBTreePageCodecTest, RebindingReleasesSourceKeysBeforeValidatingTheDestination) {
 class KeyWorkspace final : public graph::utils::UnmanagedAllocationResource {
 public:
  size_t live_keys = 0, peak_keys = 0;
  void reserveUnmanaged(size_t bytes) override {
   if (bytes != 257U) return;
   if (live_keys == 32U) throw std::bad_alloc();
   peak_keys = std::max(peak_keys, ++live_keys);
  }
  void releaseUnmanaged(size_t bytes) noexcept override { if (bytes == 257U + graph::utils::detail::standardContainerProxyBytes()) --live_keys; }
 private:
  void *do_allocate(size_t bytes, size_t alignment) override {
   return std::pmr::new_delete_resource()->allocate(bytes, alignment);
  }
  void do_deallocate(void *p, size_t bytes, size_t alignment) override {
   std::pmr::new_delete_resource()->deallocate(p, bytes, alignment);
  }
  bool do_is_equal(const std::pmr::memory_resource &other) const noexcept override { return this == &other; }
 };
 PageOwnerHeader owner{PageId(51), 17U, PageOwnerKind::POK_INDEX, 0U,
  RSS_PAGE_OWNER_MAX_PAYLOAD_BYTES, Generation(2), LogSequenceNumber(9)};
 BTreePageHeader header;
 header.index_id = owner.owner_id; header.page_id = owner.page_id; header.generation = owner.generation;
 std::vector<BTreePageEntry> expected;
 for (unsigned i = 0; i < 32; ++i) {
  BTreePageEntry entry; entry.key.resize(257U, std::byte{1});
  entry.key.back() = static_cast<std::byte>(i); entry.value_or_child = i + 1U;
  expected.push_back(std::move(entry));
 }
 const auto source = BTreePage::createWithEntries(owner, header, expected);
 owner.generation = Generation(3); owner.committed_lsn = LogSequenceNumber(10);
 auto memory = std::make_shared<KeyWorkspace>();
 {
  graph::utils::OwnedAllocationScope scope(memory);
  const auto destination = source.rebindOwner(owner);
  EXPECT_EQ(memory->live_keys, 0U);
  EXPECT_EQ(destination.entries(), expected);
  EXPECT_EQ(source.entries(), expected);
  EXPECT_EQ(destination.header().generation, Generation(3));
  EXPECT_EQ(source.header().generation, Generation(2));
 }
 EXPECT_EQ(memory->peak_keys, 32U);
 EXPECT_EQ(memory->live_keys, 0U);
}

TEST(RelocatableBTreePageCodecTest, MutationsReuseTheFullyAuthenticatedSourceDecode) {
 PageOwnerHeader owner{PageId(51), 17U, PageOwnerKind::POK_INDEX, 0U,
  RSS_PAGE_OWNER_MAX_PAYLOAD_BYTES, Generation(2), LogSequenceNumber(9)};
 BTreePageHeader header;
 header.index_id = owner.owner_id;
 header.page_id = owner.page_id;
 header.generation = owner.generation;
 const std::vector<BTreePageEntry> initial{{{std::byte{'a'}}, 1U}, {{std::byte{'b'}}, 2U}};
 auto page = BTreePage::createWithEntries(owner, header, initial);
 const auto checkOneDecode = [&](const std::function<void()> &operation) {
  const bool enabled = graph::debug::PerfTrace::areValuesEnabled();
  graph::debug::PerfTrace::reset();
  graph::debug::PerfTrace::setValueCollectionEnabled(true);
  EXPECT_NO_THROW(operation());
  const auto trace = graph::debug::PerfTrace::snapshotAndReset();
  graph::debug::PerfTrace::setValueCollectionEnabled(enabled);
  ASSERT_TRUE(trace.contains("native_btree.read.packed_page_decodes"));
  EXPECT_EQ(trace.at("native_btree.read.packed_page_decodes").totalValue, 1);
 };
 checkOneDecode([&] { page.insert({{std::byte{'c'}}, 3U}); });
 checkOneDecode([&] { page.erase(std::array{std::byte{'b'}}); });
 const std::vector<BTreePageEntry> expected{{{std::byte{'a'}}, 1U}, {{std::byte{'c'}}, 3U}};
 EXPECT_EQ(page.entries(), expected);
 checkOneDecode([&] {
  expectFormatError([&] { page.insert({{std::byte{'a'}}, 9U}); }, FormatError::FERR_INVALID_STATE);
 });
 EXPECT_EQ(page.entries(), expected);
}

TEST(RelocatableBTreePageCodecTest, PackedSizeMatchesCanonicalEncodingAcrossRestartsAndVarints) {
 for (const auto kind : {BTreeNodeKind::BPN_LEAF, BTreeNodeKind::BPN_INTERNAL}) {
  for (const auto layout : {BTreeLeafValueLayout::BLVL_U64, BTreeLeafValueLayout::BLVL_EMPTY}) {
   if (kind == BTreeNodeKind::BPN_INTERNAL && layout == BTreeLeafValueLayout::BLVL_EMPTY) continue;
   for (const size_t prefix : {0U, 1U, 127U, 128U, 300U}) {
    std::vector<BTreePageEntry> entries;
    EXPECT_EQ(PackedBTreePageCodec::encodedSize(kind, entries, layout),
              PackedBTreePageCodec::encode(kind, entries, layout).size());
    const std::array<uint64_t, 6> values{1U, 127U, 128U, 16383U, 16384U, UINT64_MAX};
    for (unsigned i = 0; i < 65; ++i) {
     std::vector<std::byte> key(prefix, std::byte{'a'});
     key.push_back(static_cast<std::byte>(i));
     entries.push_back({std::move(key), layout == BTreeLeafValueLayout::BLVL_EMPTY ? 0U : values[i % values.size()]});
     EXPECT_EQ(PackedBTreePageCodec::encodedSize(kind, entries, layout),
               PackedBTreePageCodec::encode(kind, entries, layout).size());
     const auto sizes = PackedBTreePageCodec::encodedBoundarySizes(kind, entries, layout);
     ASSERT_EQ(sizes.prefixes.size(), entries.size() + 1U);
     ASSERT_EQ(sizes.suffixes.size(), entries.size() + 1U);
     for (size_t split = 0U; split <= entries.size(); ++split) {
      const auto span = std::span<const BTreePageEntry>(entries);
      EXPECT_EQ(sizes.prefixes[split], PackedBTreePageCodec::encode(kind, span.first(split), layout).size());
      EXPECT_EQ(sizes.suffixes[split], PackedBTreePageCodec::encode(kind, span.subspan(split), layout).size());
     }
    }
   }
  }
 }
}

TEST(RelocatableBTreePageCodecTest, PackedSizeRejectsTheSameInvalidEntriesAsEncoding) {
 const auto reject = [](BTreeNodeKind kind, BTreeLeafValueLayout layout, const std::vector<BTreePageEntry> &entries) {
  expectFormatError([&] { static_cast<void>(PackedBTreePageCodec::encodedSize(kind, entries, layout)); }, FormatError::FERR_INVALID_HEADER);
  expectFormatError([&] { static_cast<void>(PackedBTreePageCodec::encodedBoundarySizes(kind, entries, layout)); }, FormatError::FERR_INVALID_HEADER);
  expectFormatError([&] { static_cast<void>(PackedBTreePageCodec::encode(kind, entries, layout)); }, FormatError::FERR_INVALID_HEADER);
 };
 reject(BTreeNodeKind::BPN_LEAF, BTreeLeafValueLayout::BLVL_U64, {{{std::byte{'b'}}, 1U}, {{std::byte{'a'}}, 2U}});
 reject(BTreeNodeKind::BPN_LEAF, BTreeLeafValueLayout::BLVL_U64, {{{std::byte{'a'}}, 1U}, {{std::byte{'a'}}, 2U}});
 reject(BTreeNodeKind::BPN_LEAF, BTreeLeafValueLayout::BLVL_EMPTY, {{{std::byte{'a'}}, 1U}});
 reject(BTreeNodeKind::BPN_INTERNAL, BTreeLeafValueLayout::BLVL_U64, {{{std::byte{'a'}}, 0U}});
}

TEST(RelocatableBTreePageCodecTest, BoundarySizesHandleChangingPrefixLengthsAndEmptyPayloads) {
 const auto empty = PackedBTreePageCodec::encodedBoundarySizes(BTreeNodeKind::BPN_LEAF, {});
 EXPECT_EQ(empty.prefixes, std::vector<size_t>{RSS_BTREE_PACKED_HEADER_BYTES});
 EXPECT_EQ(empty.suffixes, empty.prefixes);
 std::vector<BTreePageEntry> entries;
 for (unsigned i = 0; i < 97U; ++i) {
  std::vector<std::byte> key{static_cast<std::byte>(i / 17U)};
  key.insert(key.end(), (i % 17U) * 19U, std::byte{'x'});
  key.push_back(static_cast<std::byte>(i));
  entries.push_back({std::move(key), i % 2U ? UINT64_MAX : 128U});
 }
 std::ranges::sort(entries, {}, &BTreePageEntry::key);
 const auto sizes = PackedBTreePageCodec::encodedBoundarySizes(BTreeNodeKind::BPN_LEAF, entries);
 const auto span = std::span<const BTreePageEntry>(entries);
 for (size_t split = 0; split <= entries.size(); ++split) {
  EXPECT_EQ(sizes.prefixes[split], PackedBTreePageCodec::encode(BTreeNodeKind::BPN_LEAF, span.first(split)).size());
  EXPECT_EQ(sizes.suffixes[split], PackedBTreePageCodec::encode(BTreeNodeKind::BPN_LEAF, span.subspan(split)).size());
 }
}

TEST(RelocatableBTreePageCodecTest, TransfersFullyValidatedEntriesWithIndependentOwnership) {
 for (const auto layout : {BTreeLeafValueLayout::BLVL_U64, BTreeLeafValueLayout::BLVL_EMPTY}) {
  PageOwnerHeader owner;
  owner.page_id=PageId(61);owner.owner_id=17;owner.kind=PageOwnerKind::POK_INDEX;
  owner.payload_bytes=RSS_PAGE_OWNER_MAX_PAYLOAD_BYTES;owner.generation=Generation(2);owner.committed_lsn=LogSequenceNumber(9);
  BTreePageHeader header;header.index_id=owner.owner_id;header.page_id=owner.page_id;header.generation=owner.generation;header.leaf_value_layout=layout;
  const std::vector<BTreePageEntry> expected{{{std::byte{'a'}},layout==BTreeLeafValueLayout::BLVL_EMPTY?0U:1U},{{std::byte{'b'}},layout==BTreeLeafValueLayout::BLVL_EMPTY?0U:2U}};
  const auto original=BTreePage::createWithEntries(owner,header,expected).serialize();
  std::vector<BTreePageEntry> decoded;
  auto page=BTreePage::openDecoded(owner,original,decoded);
  EXPECT_EQ(decoded,expected);EXPECT_EQ(page.serialize(),original);
  page.insert({{std::byte{'c'}},layout==BTreeLeafValueLayout::BLVL_EMPTY?0U:3U});
  EXPECT_EQ(decoded,expected);EXPECT_EQ(page.entries().size(),3U);
  auto malformed=SlottedPage::open(owner,original);
  malformed.erase({owner.page_id,1U,1U});
  EXPECT_THROW(static_cast<void>(BTreePage::openDecoded(owner,malformed.serialize(),decoded)),FormatException);
  EXPECT_EQ(decoded,expected);
  EXPECT_THROW(static_cast<void>(BTreePage::openDecoded(owner,std::span(original).first(original.size()-1),decoded)),FormatException);
  EXPECT_EQ(decoded,expected);
  const auto adopted=BTreePage::open(SlottedPage::open(owner,original));
  EXPECT_EQ(adopted.serialize(),original); EXPECT_EQ(adopted.entries(),expected);
  const auto adoptedDecoded=BTreePage::openDecoded(SlottedPage::open(owner,original),decoded);
  EXPECT_EQ(adoptedDecoded.serialize(),original); EXPECT_EQ(decoded,expected);
  EXPECT_THROW(static_cast<void>(BTreePage::open(SlottedPage::open(owner,malformed.serialize()))),FormatException);
  EXPECT_THROW(static_cast<void>(BTreePage::openDecoded(SlottedPage::open(owner,malformed.serialize()),decoded)),FormatException);
  EXPECT_EQ(decoded,expected);
 }
}

TEST(RelocatableBTreePageCodecTest, AdoptedSlottedPageKeepsItsSourceMemoryAuthorityUntilDestruction) {
    PageOwnerHeader owner;
    owner.page_id = PageId(61); owner.owner_id = 17; owner.kind = PageOwnerKind::POK_INDEX;
    owner.payload_bytes = RSS_PAGE_OWNER_MAX_PAYLOAD_BYTES;
    owner.generation = Generation(2); owner.committed_lsn = LogSequenceNumber(9);
    BTreePageHeader header;
    header.index_id = owner.owner_id; header.page_id = owner.page_id; header.generation = owner.generation;
    const std::vector<BTreePageEntry> entries{{{std::byte{'a'}}, 11U}};
    const auto encoded = BTreePage::createWithEntries(owner, header, entries).serialize();
    auto memory = std::make_shared<graph::query::execution::MaterializedByteBudget>(65536U);
    std::weak_ptr<std::pmr::memory_resource> authority = memory;
    std::optional<SlottedPage> source;
    std::optional<BTreePage> adopted;
    source.emplace(SlottedPage::open(owner, encoded, memory));
    {
        graph::utils::OwnedAllocationScope scope(memory);
        adopted.emplace(BTreePage::open(std::move(*source)));
    }
    source.reset(); memory.reset();
    ASSERT_FALSE(authority.expired());
    EXPECT_EQ(adopted->serialize(), encoded); EXPECT_EQ(adopted->entries(), entries);
    adopted.reset(); EXPECT_TRUE(authority.expired());
}

TEST(RelocatableBTreePageCodecTest, MetadataBuffersUseNativeCreditAndEscapedEntriesKeepTheirSourceAuthority) {
    auto memory = std::make_shared<graph::query::execution::MaterializedByteBudget>(65536);
    std::optional<BTreePage> page;
    {
        graph::utils::OwnedAllocationScope scope(memory);
        PageOwnerHeader owner{PageId(61), 17, PageOwnerKind::POK_INDEX, 0,
            RSS_PAGE_OWNER_MAX_PAYLOAD_BYTES, Generation(2), LogSequenceNumber(9)};
        BTreePageHeader header; header.index_id = 17; header.page_id = PageId(61); header.generation = Generation(2);
        const std::array<BTreePageEntry, 1> entries{{{{std::byte{'a'}}, 11}}};
        page.emplace(BTreePage::createWithEntries(owner, header, entries));
    }
    const auto baseline = memory->used();
    graph::property_decode::AllocationScope forbid(nullptr, [](void *, size_t) {
        throw std::logic_error("index bytes are not decoded PropertyValue output");
    });
    EXPECT_EQ(page->header().index_id, 17U); EXPECT_EQ(memory->used(), baseline);
    {
        graph::query::execution::MaterializedByteReservation hold(memory.get()); hold.set(memory->available());
        EXPECT_THROW(page->header(), graph::query::execution::MaterializedByteLimitExceeded);
    }
    EXPECT_EQ(memory->used(), baseline);
    std::optional<graph::utils::OwnedStdVector<BTreePageEntry>> escaped;
    escaped.emplace(page->entries()); ASSERT_EQ(escaped->size(), 1U);
    EXPECT_GT(memory->used(), baseline);
    std::weak_ptr<std::pmr::memory_resource> authority = memory;
    page.reset(); memory.reset(); ASSERT_FALSE(authority.expired());
    EXPECT_EQ(escaped->front().value_or_child, 11U);
    escaped.reset(); EXPECT_TRUE(authority.expired());
}

TEST(RelocatableBTreePageCodecTest, LegacyIndexReadDoesNotBorrowPropertyOutputAdmission) {
    PageOwnerHeader owner{PageId(61), 17, PageOwnerKind::POK_INDEX, 0,
        RSS_PAGE_OWNER_MAX_PAYLOAD_BYTES, Generation(2), LogSequenceNumber(9)};
    BTreePageHeader header; header.index_id = 17; header.page_id = PageId(61); header.generation = Generation(2);
    const std::array<BTreePageEntry, 1> entries{{{{std::byte{'a'}}, 11}}};
    auto page = BTreePage::createWithEntries(owner, header, entries);
    graph::property_decode::AllocationScope forbid(nullptr, [](void *, size_t) {
        throw std::logic_error("legacy index temporaries are not PropertyValue output");
    });
    EXPECT_EQ(page.header().index_id, 17U);
    EXPECT_EQ(page.entries().size(), 1U);
    const std::array key{std::byte{'a'}};
    const auto found = page.find(key); ASSERT_TRUE(found); EXPECT_EQ(found->value_or_child, 11U);
}

TEST(RelocatableBTreePageCodecTest, FixedKeyDecodeMatchesCanonicalLeafAcrossRestartGroups) {
    for (const size_t width : {1U, 8U, 24U, 32U}) {
        std::vector<BTreePageEntry> entries;
        for (unsigned i = 0; i < 120; ++i) {
            std::vector<std::byte> bytes(width, std::byte{0x53});
            bytes.back() = std::byte(i);
            entries.push_back({std::move(bytes), 0U});
        }
        const auto bytes = PackedBTreePageCodec::encode(BTreeNodeKind::BPN_LEAF, entries, BTreeLeafValueLayout::BLVL_EMPTY);
        const auto generic = PackedBTreePageCodec::decode(BTreeNodeKind::BPN_LEAF, bytes, BTreeLeafValueLayout::BLVL_EMPTY);
        const auto fixed = PackedBTreePageCodec::decodeFixedKeys(bytes, width);
        ASSERT_EQ(fixed.size(), generic.size());
        for (size_t i = 0; i < generic.size(); ++i) {
            ASSERT_EQ(fixed[i].key().size(), generic[i].key.size());
            EXPECT_TRUE(std::equal(fixed[i].key().begin(), fixed[i].key().end(), generic[i].key.begin()));
        }
        EXPECT_THROW(static_cast<void>(PackedBTreePageCodec::decodeFixedKeys(bytes, 0)), FormatException);
        EXPECT_THROW(static_cast<void>(PackedBTreePageCodec::decodeFixedKeys(bytes, 33)), FormatException);
        EXPECT_THROW(static_cast<void>(PackedBTreePageCodec::decodeFixedKeys(bytes, width == 1 ? 2 : 1)), FormatException);
    }
}

TEST(RelocatableBTreePageCodecTest, FixedKeyDecodeRetainsWholeLeafOrderingRestartAndStreamValidation) {
    std::vector<BTreePageEntry> entries;
    for (unsigned i = 0; i < 40; ++i)
        entries.push_back({{std::byte{0x51}, std::byte(i)}, 0U});
    const auto bytes = PackedBTreePageCodec::encode(BTreeNodeKind::BPN_LEAF, entries, BTreeLeafValueLayout::BLVL_EMPTY);
    auto bad = bytes;
    LittleEndianCodec::writeU32(bad, RSS_BTREE_PACKED_HEADER_BYTES, 1U);
    EXPECT_THROW(static_cast<void>(PackedBTreePageCodec::decodeFixedKeys(bad, 2)), FormatException);
    bad = bytes; bad.pop_back();
    EXPECT_THROW(static_cast<void>(PackedBTreePageCodec::decodeFixedKeys(bad, 2)), FormatException);
    bad = bytes; bad.push_back(std::byte{0});
    EXPECT_THROW(static_cast<void>(PackedBTreePageCodec::decodeFixedKeys(bad, 2)), FormatException);
    const auto restarts = LittleEndianCodec::readU32(bytes, 16U);
    const auto stream = RSS_BTREE_PACKED_HEADER_BYTES + restarts * sizeof(uint32_t);
    bad = bytes; bad[stream] = std::byte{1};
    EXPECT_THROW(static_cast<void>(PackedBTreePageCodec::decodeFixedKeys(bad, 2)), FormatException);
    // The second entry's one-byte suffix must not duplicate the first key.
    bad = bytes; bad[stream + 6U] = std::byte{0};
    EXPECT_THROW(static_cast<void>(PackedBTreePageCodec::decodeFixedKeys(bad, 2)), FormatException);
}

namespace {
class PrivateRebindBudget final : public graph::utils::UnmanagedAllocationResource {
public:
 size_t live = 0U, page_allocations = 0U;
 bool deny_page = false, deny_all = false;
 void reserveUnmanaged(size_t bytes) override { if (deny_all) throw std::bad_alloc(); live += bytes; }
 void releaseUnmanaged(size_t bytes) noexcept override { live -= bytes; }
private:
 void *do_allocate(size_t bytes, size_t alignment) override {
  if (deny_all || (deny_page && bytes == RSS_PAGE_OWNER_MAX_PAYLOAD_BYTES)) throw std::bad_alloc();
  void *p = std::pmr::new_delete_resource()->allocate(bytes, alignment);
  live += bytes; if (bytes == RSS_PAGE_OWNER_MAX_PAYLOAD_BYTES) ++page_allocations;
  return p;
 }
 void do_deallocate(void *p, size_t bytes, size_t alignment) override {
  std::pmr::new_delete_resource()->deallocate(p, bytes, alignment); live -= bytes;
 }
 bool do_is_equal(const std::pmr::memory_resource &other) const noexcept override { return this == &other; }
};
}

TEST(RelocatableBTreePageCodecTest, PrivateOwnerBindingConsumesBackingWhenAnotherPageIsDenied) {
 auto memory = std::make_shared<PrivateRebindBudget>();
 const PageOwnerHeader owner{PageId(51), 17U, PageOwnerKind::POK_INDEX, 0U,
  RSS_PAGE_OWNER_MAX_PAYLOAD_BYTES, Generation(2), LogSequenceNumber(9)};
 BTreePageHeader header; header.index_id = owner.owner_id; header.page_id = owner.page_id;
 header.generation = owner.generation; header.left_sibling = PageId(50); header.right_sibling = PageId(52);
 const std::vector<BTreePageEntry> entries{{{std::byte{'a'}}, 1U}, {{std::byte{'b'}}, 2U}};
 {
  graph::utils::OwnedAllocationScope scope(memory);
  auto page = BTreePage::createWithEntries(owner, header, entries);
  const std::vector<std::byte> removedKey(100U, std::byte{'z'});
  page.insert({removedKey, 3U}); page.erase(removedKey);
  const auto fragmentedFree = page.slottedPage().stats().contiguous_free_bytes;
  const auto before = memory->live;
  auto replacement = owner; replacement.generation = Generation(3); replacement.committed_lsn = LogSequenceNumber(10);
  memory->deny_page = true;
  EXPECT_THROW(static_cast<void>(page.rebindOwner(replacement)), std::bad_alloc);
  EXPECT_EQ(page.header().generation, owner.generation); EXPECT_EQ(memory->live, before);
  auto rebound = std::move(page).rebindPrivateOwner(replacement);
  EXPECT_EQ(memory->page_allocations, 1U); EXPECT_EQ(memory->live, before);
  EXPECT_GT(rebound.slottedPage().stats().contiguous_free_bytes, fragmentedFree);
  EXPECT_EQ(rebound.entries(), entries); EXPECT_EQ(rebound.header().left_sibling, header.left_sibling);
  EXPECT_EQ(rebound.header().right_sibling, header.right_sibling);
  EXPECT_EQ(rebound.slottedPage().memoryOwner(), memory);
  memory->deny_page = false;
  const auto encoded = rebound.serialize(); const auto opened = BTreePage::open(replacement, encoded);
  EXPECT_EQ(opened.entries(), entries); EXPECT_EQ(opened.header().generation, replacement.generation);
  EXPECT_EQ(opened.slottedPage().ownerCommittedLsn(), replacement.committed_lsn);
 }
 EXPECT_EQ(memory->live, 0U);
}

TEST(RelocatableBTreePageCodecTest, PrivateOwnerBindingRejectsBeforeMutationAndAllowsRetry) {
 auto memory = std::make_shared<PrivateRebindBudget>();
 const PageOwnerHeader owner{PageId(51), 17U, PageOwnerKind::POK_INDEX, 0U,
  RSS_PAGE_OWNER_MAX_PAYLOAD_BYTES, Generation(2), LogSequenceNumber(9)};
 BTreePageHeader header; header.index_id = owner.owner_id; header.page_id = owner.page_id; header.generation = owner.generation;
 {
  graph::utils::OwnedAllocationScope scope(memory);
  auto page = BTreePage::create(owner, header); const auto original = page.serialize();
  auto replacement = owner; replacement.generation = Generation(3); replacement.committed_lsn = LogSequenceNumber(10);
  for (unsigned field = 0U; field < 6U; ++field) {
   SCOPED_TRACE(field);
   auto invalid = replacement;
   if (field == 0U) invalid.owner_id = 18U;
   if (field == 1U) invalid.page_id = PageId(52);
   if (field == 2U) invalid.kind = PageOwnerKind::POK_NONE;
   if (field == 3U) invalid.generation = {};
   if (field == 4U) invalid.committed_lsn = {};
   if (field == 5U) invalid.flags = 1U;
   expectFormatError([&] { static_cast<void>(std::move(page).rebindPrivateOwner(invalid)); }, FormatError::FERR_INVALID_STATE);
   EXPECT_EQ(page.serialize(), original);
  }
  const auto before = memory->live; memory->deny_all = true;
  EXPECT_THROW(static_cast<void>(std::move(page).rebindPrivateOwner(replacement)), std::bad_alloc);
  memory->deny_all = false; EXPECT_EQ(memory->live, before); EXPECT_EQ(page.serialize(), original);
  auto rebound = std::move(page).rebindPrivateOwner(replacement);
  EXPECT_TRUE(rebound.entries().empty()); EXPECT_EQ(rebound.header().generation, replacement.generation);
 }
 EXPECT_EQ(memory->live, 0U);
}

TEST(RelocatableBTreePageCodecTest, PrivateOwnerBindingAuthenticatesPackedContentsBeforeMutation) {
 auto memory = std::make_shared<PrivateRebindBudget>();
 const PageOwnerHeader owner{PageId(51), 17U, PageOwnerKind::POK_INDEX, 0U,
  RSS_PAGE_OWNER_MAX_PAYLOAD_BYTES, Generation(2), LogSequenceNumber(9)};
 BTreePageHeader header; header.index_id = owner.owner_id; header.page_id = owner.page_id; header.generation = owner.generation;
 {
  graph::utils::OwnedAllocationScope scope(memory);
  auto page = BTreePage::create(owner, header);
  // A valid outer SlottedPage checksum must not authenticate a mismatched
  // typed entry count. Inject through the outer page only for this regression.
  auto forged = page.header(); forged.entry_count = 1U;
  auto &slots = const_cast<SlottedPage &>(page.slottedPage());
  slots.overwrite({owner.page_id, 0U, 1U}, BTreePageHeaderCodec::encode(forged));
  const auto before = slots.serialize();
  auto replacement = owner; replacement.generation = Generation(3); replacement.committed_lsn = LogSequenceNumber(10);
  expectFormatError([&] { static_cast<void>(std::move(page).rebindPrivateOwner(replacement)); }, FormatError::FERR_INVALID_HEADER);
  EXPECT_EQ(slots.serialize(), before); EXPECT_EQ(slots.pageGeneration(), owner.generation);
 }
 EXPECT_EQ(memory->live, 0U);
}

TEST(RelocatableBTreePageCodecTest, StreamingValidationRetainsOnlyTwoChargedKeysAndRefundsFailure) {
    std::vector<BTreePageEntry> entries;
    for (unsigned i = 0; i < 64U; ++i)
        entries.push_back({{std::byte{'k'}, static_cast<std::byte>(i)}, i + 1U});
    const auto bytes = PackedBTreePageCodec::encode(BTreeNodeKind::BPN_LEAF, entries);
    auto budget = std::make_shared<graph::query::execution::MaterializedByteBudget>(512U);
    graph::utils::OwnedAllocationScope scope(budget);
    EXPECT_THROW(static_cast<void>(PackedBTreePageCodec::decode(BTreeNodeKind::BPN_LEAF, bytes)),
        graph::query::execution::MaterializedByteLimitExceeded);
    EXPECT_EQ(budget->used(), 0U);
    EXPECT_NO_THROW(PackedBTreePageCodec::validate(BTreeNodeKind::BPN_LEAF, bytes));
    EXPECT_EQ(budget->used(), 0U);
    auto tiny = std::make_shared<graph::query::execution::MaterializedByteBudget>(1U);
    {
        graph::utils::OwnedAllocationScope denied(tiny);
        EXPECT_THROW(PackedBTreePageCodec::validate(BTreeNodeKind::BPN_LEAF, bytes),
            graph::query::execution::MaterializedByteLimitExceeded);
    }
    EXPECT_EQ(tiny->used(), 0U);
    EXPECT_NO_THROW(PackedBTreePageCodec::validate(BTreeNodeKind::BPN_LEAF, bytes));
    EXPECT_EQ(budget->used(), 0U);
}

TEST(RelocatableBTreePageCodecTest, StreamingValidationMatchesOwningDecodeForCorruptedEntries) {
    for (const auto kind : {BTreeNodeKind::BPN_LEAF, BTreeNodeKind::BPN_INTERNAL}) {
        std::vector<BTreePageEntry> entries;
        for (unsigned i = 0; i < 20U; ++i)
            entries.push_back({{std::byte{'k'}, static_cast<std::byte>(i)}, i + 1U});
        const auto bytes = PackedBTreePageCodec::encode(kind, entries);
        const auto error = [&](const auto &input, bool streaming) -> std::optional<FormatError> {
            try {
                if (streaming) PackedBTreePageCodec::validate(kind, input);
                else static_cast<void>(PackedBTreePageCodec::decode(kind, input));
                return std::nullopt;
            } catch (const FormatException &exception) { return exception.error(); }
        };
        EXPECT_EQ(error(bytes, true), std::nullopt);
        for (size_t offset = 0; offset < bytes.size(); ++offset) {
            SCOPED_TRACE(offset);
            auto corrupt = bytes;
            corrupt[offset] ^= std::byte{0xff};
            EXPECT_EQ(error(corrupt, true), error(corrupt, false));
        }
        for (size_t length = 0; length < bytes.size(); ++length) {
            const auto truncated = std::span<const std::byte>(bytes).first(length);
            EXPECT_EQ(error(truncated, true), error(truncated, false));
        }
    }
}

TEST(RelocatableBTreePageCodecTest, OpeningPageValidatesWithoutRetainingAllDecodedEntries) {
    auto header = leafHeader(); header.entry_count = 0U;
    PageOwnerHeader owner;
    owner.page_id = header.page_id; owner.owner_id = header.index_id;
    owner.kind = PageOwnerKind::POK_INDEX; owner.generation = header.generation;
    owner.committed_lsn = LogSequenceNumber(5);
    owner.payload_bytes = RSS_PAGE_OWNER_MAX_PAYLOAD_BYTES;
    std::vector<BTreePageEntry> entries;
    for (unsigned i = 0; i < 64U; ++i)
        entries.push_back({{std::byte{'k'}, static_cast<std::byte>(i)}, i + 1U});
    const auto original = BTreePage::createWithEntries(owner, header, entries);
    auto source = SlottedPage::open(owner, original.serialize());
    auto budget = std::make_shared<graph::query::execution::MaterializedByteBudget>(2048U);
    {
        graph::utils::OwnedAllocationScope scope(budget);
        auto opened = BTreePage::open(std::move(source));
        EXPECT_EQ(opened.header().entry_count, 64U);
        EXPECT_THROW(static_cast<void>(opened.entries()), graph::query::execution::MaterializedByteLimitExceeded);
        EXPECT_EQ(budget->used(), 0U);
        EXPECT_EQ(opened.find(entries.back().key)->value_or_child, 64U);
    }
    EXPECT_EQ(budget->used(), 0U);
}

TEST(RelocatableBTreePageCodecTest, RefusedFirstKeyBackingReleasesPrefixAndAllowsAnIndependentRetry) {
    BTreePageEntry input;
    input.key.resize(2048U, std::byte{'k'});
    input.value_or_child = 19U;
    const auto encoded = PackedBTreePageCodec::encode(BTreeNodeKind::BPN_LEAF, std::span(&input, 1U));
    auto constrained = std::make_shared<graph::query::execution::MaterializedByteBudget>(1024U);
    {
        graph::utils::OwnedAllocationScope scope(constrained);
        EXPECT_THROW(static_cast<void>(PackedBTreePageCodec::decode(BTreeNodeKind::BPN_LEAF, encoded)),
                     graph::query::execution::MaterializedByteLimitExceeded);
        EXPECT_EQ(constrained->used(), 0U);
    }
    auto roomy = std::make_shared<graph::query::execution::MaterializedByteBudget>(16384U);
    {
        graph::utils::OwnedAllocationScope scope(roomy);
        const auto result = PackedBTreePageCodec::decode(BTreeNodeKind::BPN_LEAF, encoded);
        ASSERT_EQ(result.size(), 1U);
        EXPECT_EQ(result.front(), input);
        EXPECT_GE(roomy->used(), input.key.size());
    }
    EXPECT_EQ(roomy->used(), 0U);
}
