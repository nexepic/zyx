/**
 * @file test_ExperimentalLazyDigestJoin.cpp
 * @brief Isolated opt-in property equijoin regression on the native backend.
 * @copyright Copyright (c) 2026 Nexepic
 * @license Apache-2.0
 */
#include <gtest/gtest.h>
#include <boost/uuid/uuid_generators.hpp>
#include <boost/uuid/uuid_io.hpp>
#if defined(ZYX_ENABLE_STORAGE_TEST_HOOKS)
#include <bit>
#include <cstdlib>
#include <filesystem>
#include <limits>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <vector>
#include "zyx/zyx.hpp"
#include "graph/debug/PerfTrace.hpp"
#include <chrono>
#include <thread>
#include <memory>
#include "graph/core/Database.hpp"
#include "graph/query/api/QueryEngine.hpp"
#include "graph/query/QueryContext.hpp"
#include "graph/query/QueryGuard.hpp"
#include "graph/query/execution/ResourceCoordinator.hpp"
#include "graph/storage/LogicalGraphRead.hpp"
namespace {
using DigestRow = std::vector<zyx::Value>;
using DigestRows = std::vector<DigestRow>;

void digestRequire(bool value, const std::string &message) {
    if (!value) throw std::runtime_error(message);
}

// Same scoped environment idiom as test_AdmissionCallsite, only used by
// sequential tests. No global flag is changed after the fixture exits.
class DigestExperimentFlag {
    const bool present_ = std::getenv("ZYX_A961_HASH") != nullptr;
    const std::string previous_ = present_ ? std::getenv("ZYX_A961_HASH") : "";
public:
    static void set(const char *value) {
#ifdef _WIN32
        if (_putenv_s("ZYX_A961_HASH", value ? value : "") != 0)
            throw std::runtime_error("cannot set digest test environment");
#else
        if ((value ? setenv("ZYX_A961_HASH", value, 1) : unsetenv("ZYX_A961_HASH")) != 0)
            throw std::runtime_error("cannot set digest test environment");
#endif
    }
    ~DigestExperimentFlag() noexcept {
        try { set(present_ ? previous_.c_str() : nullptr); } catch (...) {}
    }
};

struct DigestQueryObservation {
    DigestRows rows;
    int64_t builds = 0, reads = 0, candidates = 0;
    static void receive(void *owner, std::string_view key, int64_t value, bool duration) noexcept {
        if (duration) return;
        auto &out = *static_cast<DigestQueryObservation*>(owner);
        if (key == "a961.digest_builds") out.builds += value;
        else if (key == "a961.key_reads") out.reads += value;
        else if (key == "a961.digest_candidates") out.candidates += value;
    }
};

DigestQueryObservation observeDigestQuery(zyx::Database &db, const std::string &query, size_t width, bool enabled, const char *enabledValue = "1") {
    DigestExperimentFlag flag;
    flag.set(enabled ? enabledValue : nullptr);
    DigestQueryObservation observed;
    graph::debug::PerfTrace::ScopedObserver observer(&observed, DigestQueryObservation::receive);
    auto result = db.execute(query);
    digestRequire(result.isSuccess(), result.getError());
    DigestRows rows;
    while (result.hasNext()) {
        result.next();
        DigestRow row;
        for (size_t i = 0; i < width; ++i) row.push_back(result.get(i));
        rows.push_back(std::move(row));
    }
    observed.rows = std::move(rows);
    return observed;
}

bool equalDigestValue(const zyx::Value &a, const zyx::Value &b) {
    if (auto number = std::get_if<double>(&a)) {
        auto other = std::get_if<double>(&b);
        return other && std::bit_cast<uint64_t>(*number) == std::bit_cast<uint64_t>(*other);
    }
    return a == b;
}

void verifyDigestRows(const DigestRows &a, const DigestRows &b) {
    digestRequire(a.size() == b.size(), "row count mismatch");
    for (size_t i = 0; i < a.size(); ++i) {
        digestRequire(a[i].size() == b[i].size(), "row width mismatch");
        for (size_t j = 0; j < a[i].size(); ++j)
            digestRequire(equalDigestValue(a[i][j], b[i][j]), "typed row/order mismatch");
    }
}

void fillDigestLabel(zyx::Database &db, const std::string &label, const std::vector<zyx::Value> &keys) {
    auto tx = db.beginTransaction();
    std::vector<std::unordered_map<std::string, zyx::Value>> rows;
    for (size_t i = 0; i < keys.size(); ++i) {
        std::unordered_map<std::string, zyx::Value> row{{"id", static_cast<int64_t>(i)}};
        if (!std::holds_alternative<std::monostate>(keys[i])) row.emplace("k", keys[i]);
        rows.push_back(std::move(row));
    }
    digestRequire(tx.createNodes(label, rows).size() == rows.size(), "seed row count");
    tx.commit();
}

void digestMixedCase(const std::filesystem::path &path) {
    digestRequire(!std::filesystem::exists(path), "test must create a fresh database");
    zyx::Database db(path.string());
    db.open();
    std::vector<zyx::Value> keys{std::monostate{}, int64_t{0}, 0.0, -0.0, int64_t{1},
        int64_t{1}, 1.0, true, false, std::string("1"), std::string(""), int64_t{9007199254740992LL},
        int64_t{9007199254740993LL}, 9007199254740992.0, std::string(5300, 'x'), std::string(5300, 'y'),
        int64_t{-1}, -1.0, std::numeric_limits<double>::quiet_NaN(),
        std::numeric_limits<double>::infinity(), -std::numeric_limits<double>::infinity(),
        std::numeric_limits<double>::infinity()};
    const auto original = keys;
    keys.insert(keys.end(), original.begin(), original.end());
    fillDigestLabel(db, "A", keys);
    fillDigestLabel(db, "B", keys);
    db.save();
    db.close();
    db.open();
    const std::string prefix = "MATCH (a:A) MATCH (b:B) WHERE a.k=b.k";
    const auto count = observeDigestQuery(db, prefix+" RETURN COUNT(*) AS c", 1, true);
    digestRequire(count.builds == 1 && count.reads == 88, "mixed route not exercised");
    verifyDigestRows(count.rows, {{int64_t{104}}});
    const std::string projection = prefix+" RETURN a.id AS x,b.id AS y,a.k AS ak,b.k AS bk";
    const auto raw = observeDigestQuery(db, projection, 4, false);
    const auto rawDigest = observeDigestQuery(db, projection, 4, true);
    digestRequire(raw.builds == 0 && rawDigest.builds == 1, "on/off route mismatch");
    verifyDigestRows(raw.rows, rawDigest.rows);
    DigestRows expected;
    for (size_t i = 0; i < keys.size(); ++i) for (size_t j = 0; j < keys.size(); ++j) {
        if (!std::holds_alternative<std::monostate>(keys[i]) &&
            !std::holds_alternative<std::monostate>(keys[j]) && keys[i] == keys[j])
            expected.push_back({int64_t(i), int64_t(j), keys[i], keys[j]});
    }
    const auto sorted = observeDigestQuery(db, projection+" ORDER BY x,y", 4, true);
    digestRequire(sorted.builds == 1, "ordered route not exercised");
    verifyDigestRows(sorted.rows, expected);
    db.close();
}

void digestCollisionCase(const std::filesystem::path &path) {
    digestRequire(!std::filesystem::exists(path), "test must create a fresh database");
    zyx::Database db(path.string());
    db.open();
    std::vector<zyx::Value> a, b;
    for (int64_t i = 0; i < 64; ++i) { a.emplace_back(i); b.emplace_back(i + (int64_t{1} << 32)); }
    fillDigestLabel(db, "A", a);
    fillDigestLabel(db, "B", b);
    db.save(); db.close(); db.open();
    const std::string p = "MATCH (a:A) MATCH (b:B) WHERE a.k=b.k RETURN COUNT(*) AS c";
    const auto ref = observeDigestQuery(db,p,1,false), active = observeDigestQuery(db,p,1,true);
    verifyDigestRows(ref.rows, {{int64_t{0}}});
    verifyDigestRows(active.rows, ref.rows);
    const auto zeroFlag = observeDigestQuery(db,p,1,true,"0");
    verifyDigestRows(zeroFlag.rows,ref.rows);
    digestRequire(zeroFlag.builds == 0 && zeroFlag.reads == 0,"non-opt-in flag activated route");
    digestRequire(active.builds == 1 && active.reads == 128, "collision route not exercised");
    // Integer hash values need not collide on every STL implementation.
    // The tested toolchain had 64 real digest candidates, all residual rejected.
    const auto nonEq = observeDigestQuery(db,"MATCH (a:A) MATCH (b:B) WHERE a.k<b.k RETURN COUNT(*) AS c",1,true);
    verifyDigestRows(nonEq.rows, {{int64_t{4096}}});
    digestRequire(nonEq.builds == 0 && nonEq.reads == 0, "non-equality route changed");
    const auto withAnd = observeDigestQuery(db,"MATCH (a:A) MATCH (b:B) WHERE a.k=b.k AND a.id>=0 RETURN COUNT(*) AS c",1,true);
    verifyDigestRows(withAnd.rows,ref.rows);
    digestRequire(withAnd.builds == 0 && withAnd.reads == 0, "multi-predicate route changed");
    db.close();
}

void digestEmptyCase(const std::filesystem::path &path) {
    digestRequire(!std::filesystem::exists(path), "test must create a fresh database");
    zyx::Database db(path.string());
    db.open();
    std::vector<zyx::Value> input;
    for (int64_t i = 0; i < 64; ++i) input.emplace_back(i);
    fillDigestLabel(db,"A",input);
    fillDigestLabel(db,"B",input);
    for (const std::string label : {"A", "B"}) {
        auto result = db.execute("MATCH (n:"+label+") DELETE n");
        digestRequire(result.isSuccess(), result.getError());
        const auto empty = observeDigestQuery(db,"MATCH (a:A) MATCH (b:B) WHERE a.k=b.k RETURN COUNT(*) AS c",1,true);
        verifyDigestRows(empty.rows, {{int64_t{0}}});
        digestRequire(empty.builds == 0 && empty.reads == 0, "empty side authenticated unnecessary keys");
        if (label == "A") fillDigestLabel(db,"A",input);
    }
    db.close();
}
void digestNativeBoundsCase(const std::filesystem::path &path) {
    digestRequire(!std::filesystem::exists(path), "test must create a fresh database");
    {
        zyx::Database seed(path.string());
        seed.open();
        std::vector<zyx::Value> input;
        for (int64_t i = 0; i < 128; ++i) input.emplace_back(i);
        fillDigestLabel(seed,"A",input);
        fillDigestLabel(seed,"B",input);
        seed.save(); seed.close();
    }
    DigestExperimentFlag flag; flag.set("1");
    graph::Database db(path.string()); db.open();
    auto backend = std::dynamic_pointer_cast<graph::storage::LogicalGraphReadBackend>(db.getStorageBackend());
    digestRequire(bool(backend), "native read backend unavailable");
    auto domain = backend->queryResourceDomain();
    digestRequire(bool(domain), "native read domain unavailable");
    using namespace graph::query;
    using namespace graph::query::execution::detail;
    LogicalReadExecutionOptions options;
    options.bounds.maximum_materialized_bytes = 64U * 1024U * 1024U;
    const std::string query = "MATCH (a:A) MATCH (b:B) WHERE a.k=b.k RETURN COUNT(*) AS c";
    QueryEngine engine(backend,db.getLogicalGraphWriteBackend(),options);
    const auto verify = [&](QueryResult result, int64_t count) {
        const auto &rows = result.getRows();
        digestRequire(rows.size() == 1 && std::get<int64_t>(rows[0].at("c").asPrimitive().getVariant()) == count,
            "wrong native typed count");
    };
    auto account = std::make_shared<ResourceAccount>(domain, ResourceClass::RCK_QUERY, 2U * 1024U * 1024U);
    QueryContext context; context.resource_account = account;
    {
        DigestQueryObservation trace;
        graph::debug::PerfTrace::ScopedObserver observe(&trace,DigestQueryObservation::receive);
        verify(engine.execute(query,context),128);
        digestRequire(trace.builds == 1 && trace.reads == 256, "parent-admitted route not exercised");
    }
    digestRequire(account->used() == 0, "successful query resource leak");
    {
        QueryContext tiny;
        auto hard = std::make_shared<ResourceAccount>(domain, ResourceClass::RCK_QUERY, 1);
        tiny.resource_account = hard;
        bool refused = false;
        try { static_cast<void>(engine.execute(query,tiny)); } catch (const std::exception &) { refused = true; }
        digestRequire(refused && hard->used() == 0, "tiny parent refusal or refund mismatch");
    }
    for (size_t limit : {127U,128U}) {
        auto bounded = options; bounded.bounds.maximum_rows = limit;
        QueryEngine limited(backend,db.getLogicalGraphWriteBackend(),bounded);
        DigestQueryObservation trace;
        graph::debug::PerfTrace::ScopedObserver observe(&trace,DigestQueryObservation::receive);
        if (limit == 127U) {
            bool refused = false;
            try { static_cast<void>(limited.execute(query,context)); } catch (const std::exception &) { refused = true; }
            digestRequire(refused && trace.reads == 0 && trace.builds == 0,"right row limit not respected");
        } else {
            verify(limited.execute(query,context),128);
            digestRequire(trace.builds == 1,"exact right row limit did not reach route");
        }
        digestRequire(account->used() == 0, "row limit resource leak");
    }
    // Deterministically expire the deadline before query execution; no false
    // test failure from requiring the operation to take a particular time.
    {
        QueryGuard guard(1,0); std::this_thread::sleep_for(std::chrono::milliseconds(4));
        QueryContext expired; expired.resource_account = account; expired.guard = &guard;
        bool timedOut = false;
        try { static_cast<void>(engine.execute(query,expired)); } catch (const QueryTimeoutException &) { timedOut = true; }
        digestRequire(timedOut && account->used() == 0,"expired deadline or refund mismatch");
        verify(engine.execute(query,context),128);
    }
    auto old = db.beginReadOnlyTransaction();
    verify(old.execute(engine,query),128);
    static_cast<void>(engine.execute("MATCH (b:B) WHERE b.id=0 SET b.k=-123"));
    verify(old.execute(engine,query),128);
    old.commit();
    {
        DigestQueryObservation trace;
        graph::debug::PerfTrace::ScopedObserver observe(&trace,DigestQueryObservation::receive);
        verify(engine.execute(query,context),127);
        digestRequire(trace.builds == 1,"new direct snapshot failed to exercise route");
    }
    auto fresh = db.beginReadOnlyTransaction();
    verify(fresh.execute(engine,query),127); fresh.commit();
    digestRequire(account->used() == 0,"new-snapshot resource leak");
    db.close();
}
void digestLargeKeyCase(const std::filesystem::path &path) {
    digestRequire(!std::filesystem::exists(path), "test must create a fresh database");
    zyx::Database db(path.string()); db.open();
    std::vector<zyx::Value> values;
    for (int64_t i = 0; i < 64; ++i) values.emplace_back(i);
    values[0] = std::string(70000,'x');
    fillDigestLabel(db,"A",values); fillDigestLabel(db,"B",values);
    db.save(); db.close(); db.open();
    const std::string query = "MATCH (a:A) MATCH (b:B) WHERE a.k=b.k RETURN COUNT(*) AS c";
    const auto ordinary = observeDigestQuery(db,query,1,false);
    const auto experimental = observeDigestQuery(db,query,1,true);
    verifyDigestRows(ordinary.rows,{{int64_t{64}}});
    verifyDigestRows(experimental.rows,ordinary.rows);
    digestRequire(experimental.builds == 0 && experimental.reads == 64,
        "oversized key was hashed or input was not completely authenticated");
    db.close();
}
} // namespace
namespace {
class DigestTemporaryDatabase {
public:
    const std::filesystem::path path =
        std::filesystem::temp_directory_path() /
        ("zyx_digest_join_" + boost::uuids::to_string(boost::uuids::random_generator()()) + ".zyx");
    ~DigestTemporaryDatabase() {
        std::error_code ec;
        std::filesystem::remove(path, ec);
    }
};
}
TEST(ExperimentalLazyDigestJoinTest, PreservesMixedTypedBagAndPhysicalOrder) {
    if (sizeof(size_t) < 8U) GTEST_SKIP() << "64-bit ordinal storage required";
    DigestTemporaryDatabase db;
    EXPECT_NO_THROW(digestMixedCase(db.path));
}
TEST(ExperimentalLazyDigestJoinTest, RetainsExactResidualAndDeclinesOtherPredicates) {
    if (sizeof(size_t) < 8U) GTEST_SKIP() << "64-bit ordinal storage required";
    DigestTemporaryDatabase db;
    EXPECT_NO_THROW(digestCollisionCase(db.path));
}
TEST(ExperimentalLazyDigestJoinTest, DoesNotReadKeysWhenEitherSideIsEmpty) {
    if (sizeof(size_t) < 8U) GTEST_SKIP() << "64-bit ordinal storage required";
    DigestTemporaryDatabase db;
    EXPECT_NO_THROW(digestEmptyCase(db.path));
}
TEST(ExperimentalLazyDigestJoinTest, PreservesHardBoundsRefundAndSnapshotLifecycle) {
    if (sizeof(size_t) < 8U) GTEST_SKIP() << "64-bit ordinal storage required";
    DigestTemporaryDatabase db;
    EXPECT_NO_THROW(digestNativeBoundsCase(db.path));
}
TEST(ExperimentalLazyDigestJoinTest, OversizedKeysKeepPhysicalEnumeration) {
    if (sizeof(size_t) < 8U) GTEST_SKIP() << "64-bit ordinal storage required";
    DigestTemporaryDatabase db;
    EXPECT_NO_THROW(digestLargeKeyCase(db.path));
}
#endif
