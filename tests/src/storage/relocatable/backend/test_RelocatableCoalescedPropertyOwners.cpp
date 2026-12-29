#include "storage/relocatable/backend/RelocatableStorageBackendTestFixture.hpp"

using namespace relocatable_storage_backend_test;

namespace {
void verifyCoalescedPropertyOwnerRevisions(const std::filesystem::path &path, bool disjoint) {
    const auto require = [](bool value, const char *message) {
        if (!value) throw std::runtime_error(message);
    };
    RelocatableStorageBackendOptions options;
    options.data_path = path;
    options.open_mode = OpenMode::OPEN_CREATE_NEW_FILE;
    auto initializer = RelocatableStorageBackend::initializeNew(options);
    initializer->open();
    std::vector<uint64_t> ids;
    for (int batch = 0; batch < 4; ++batch) {
        std::vector<LogicalGraphNodeCreateRequest> requests;
        for (int i = batch * 32; i < (batch + 1) * 32; ++i)
            requests.push_back({{"N"}, {{"id", PropertyValue(int64_t{i})}}});
        const auto created = initializer->createLogicalNodes(requests);
        ids.insert(ids.end(), created.begin(), created.end());
    }
    require(ids.size() == 128U, "could not create Property owners");
    initializer->close();
    initializer.reset();

    const auto inspect = [&]() {
        auto file = std::make_shared<std::fstream>(path, std::ios::in | std::ios::binary);
        require(file->is_open(), "could not inspect closed fixture");
        auto io = std::make_shared<StorageIO>(file, INVALID_FILE_HANDLE, INVALID_FILE_HANDLE);
        auto metadata = RelocatableMetadataStore::openReadOnly(io);
        auto snapshot = metadata->openSnapshot();
        std::array<EntityPropertyLocation, 3> owners{};
        for (size_t i = 0; i < owners.size(); ++i) {
            const auto owner = metadata->findEntityPropertyRevision(snapshot,
                {EntityPropertyOwnerKind::EPOK_NODE, ids[i]});
            require(owner.has_value(), "missing Property owner revision");
            owners[i] = *owner;
        }
        return std::pair{snapshot.superblock().graph_revision, owners};
    };
    const auto before = inspect();
    require(before.second[0].page_id.isValid() &&
        before.second[0].page_id == before.second[1].page_id &&
        before.second[1].page_id == before.second[2].page_id,
        "fixture must coalesce multiple logical Property owners on one page");

    options.open_mode = OpenMode::OPEN_EXISTING_FILE;
    RelocatableStorageBackend backend(options);
    backend.open();
    const auto makeUpdate = [&](std::initializer_list<std::pair<size_t, int64_t>> updates) {
        LogicalGraphMutationBatch batch;
        for (const auto [i, value] : updates) {
            const LogicalGraphMutationEntityReference ref{
                LogicalGraphMutationEntityKind::LGMK_NODE,
                LogicalGraphMutationReferenceKind::LGRK_PERSISTED, ids[i]};
            batch.property_replacements.push_back({ref, {{"id", PropertyValue(value)}}});
        }
        return batch;
    };
    const auto checkValues = [&](LogicalGraphReadSnapshot &reader,
                                 const std::array<int64_t, 3> &expected) {
        for (size_t i = 0; i < expected.size(); ++i)
            require(reader.readNodeProperty(ids[i], "id") == PropertyValue(expected[i]),
                "typed Property value differs");
    };
    auto old = backend.beginLogicalGraphTransaction(true);
    checkValues(old->readSnapshot(), {0, 1, 2});
    auto staged = backend.beginLogicalGraphTransaction(false);
    // Do not read through this transaction before staging: exercise the blind rebase.
    static_cast<void>(staged->stageMutationBatch(makeUpdate({{disjoint ? 2U : 1U, 999}})));
    {
        auto writer = backend.beginLogicalGraphTransaction(false);
        static_cast<void>(writer->stageMutationBatch(makeUpdate({{0, 101}, {1, 102}, {2, 2}})));
        static_cast<void>(writer->commit());
    }
    checkValues(old->readSnapshot(), {0, 1, 2});
    {
        auto current = backend.openLogicalGraphReadSnapshot();
        checkValues(*current, {101, 102, 2});
    }
    bool conflicted = false;
    try {
        static_cast<void>(staged->commit());
    } catch (const LogicalGraphMutationConflict &) {
        conflicted = true;
    }
    require(conflicted != disjoint, "stale coalesced Property owner rebase conflict was incorrect");
    staged.reset();
    checkValues(old->readSnapshot(), {0, 1, 2});
    static_cast<void>(old->commit());
    old.reset();
    const std::array<int64_t, 3> finalValues{101, 102, disjoint ? 999 : 2};
    {
        auto current = backend.openLogicalGraphReadSnapshot();
        checkValues(*current, finalValues);
    }
    static_cast<void>(backend.verifyIntegrity());
    backend.close();
    const auto after = inspect();
    require(after.first == before.first + (disjoint ? 2U : 1U),
        "unexpected graph revision");
    require(after.second[0].owner_revision == before.first + 1U &&
        after.second[1].owner_revision == before.first + 1U,
        "each coalesced changed Property owner must receive the commit revision");
    require(after.second[2].owner_revision ==
        (disjoint ? after.first : before.second[2].owner_revision),
        "unchanged copied Property owner revision must not advance");
    backend.open();
    {
        auto current = backend.openLogicalGraphReadSnapshot();
        checkValues(*current, finalValues);
    }
    static_cast<void>(backend.verifyIntegrity());
    backend.close();
}
} // namespace

TEST_F(RelocatableStorageBackendTest, CoalescedPropertyOwnersRejectStaleBlindRebase) {
    EXPECT_NO_THROW(verifyCoalescedPropertyOwnerRevisions(data_path_, false));
}

TEST_F(RelocatableStorageBackendTest, CoalescedPropertyOwnersPreserveDisjointBlindRebase) {
    EXPECT_NO_THROW(verifyCoalescedPropertyOwnerRevisions(data_path_, true));
}
