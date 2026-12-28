#include "graph/debug/PerfTrace.hpp"
#include "graph/query/api/QueryEngine.hpp"
#include "graph/storage/LogicalGraphTransactionOverlay.hpp"
#include "graph/storage/relocatable/backend/RelocatableStorageBackend.hpp"

#include <boost/uuid/random_generator.hpp>
#include <boost/uuid/uuid_io.hpp>
#include <cstdlib>
#include <filesystem>
#include <gtest/gtest.h>
#include <optional>

namespace {
using namespace graph;
using namespace graph::query;
using namespace graph::storage;

constexpr auto experiment = "ZYX_A806_EXPERIMENT";
constexpr auto original = "MATCH (n:N) WHERE n.k=$key RETURN n.k";

class ExperimentalInt64Index : public testing::Test {
protected:
    void SetUp() override {
        if (const auto *value = std::getenv(experiment)) savedSetting = value;
        setSwitch(nullptr);
        path = std::filesystem::temp_directory_path() /
               ("zyx_int64_index_" + boost::uuids::to_string(boost::uuids::random_generator{}()));
        RelocatableStorageBackendOptions options;
        options.data_path = path.string();
        options.open_mode = OpenMode::OPEN_CREATE_NEW_FILE;
        backend = RelocatableStorageBackend::initializeNew(options);
        backend->open();
        engine = std::make_unique<QueryEngine>(backend, backend);
    }

    void TearDown() override {
        setSwitch(savedSetting ? savedSetting->c_str() : nullptr);
        engine.reset();
        if (backend) backend->close();
        std::filesystem::remove(path);
    }

    static void setSwitch(const char *value) {
#ifdef _WIN32
        ASSERT_EQ(_putenv_s(experiment, value ? value : ""), 0);
#else
        ASSERT_EQ(value ? setenv(experiment, value, 1) : unsetenv(experiment), 0);
#endif
    }

    struct Trace {
        Trace() {
            debug::PerfTrace::reset();
            debug::PerfTrace::setEnabled(true);
        }
        ~Trace() {
            debug::PerfTrace::setEnabled(false);
            debug::PerfTrace::reset();
        }
    };

    struct Read {
        std::unique_ptr<LogicalGraphTransaction> transaction;
        LogicalGraphTransactionOverlay overlay;
        QueryEngine &engine;

        explicit Read(ExperimentalInt64Index &fixture)
            : transaction(fixture.backend->beginLogicalGraphTransaction(true)),
              overlay(*transaction), engine(*fixture.engine) {}

        auto run(const char *query, std::optional<PropertyValue> key = PropertyValue(int64_t{7})) {
            QueryContext context;
            context.execMode = ExecMode::EM_READ_ONLY;
            if (key) context.parameters.emplace("key", *key);
            return engine.executePlanWithLogicalTransactionOverlay(
                engine.buildPlan(query), context, overlay, overlay);
        }

        void expect(const char *query, size_t rows, uint64_t probes, uint64_t indexed,
                    std::optional<PropertyValue> key = PropertyValue(int64_t{7})) {
            const Trace trace;
            auto result = run(query, key);
            ASSERT_EQ(result.getRows().size(), rows);
            for (const auto &row : result.getRows()) {
                const auto &value = row.at(result.getColumns().front()).asPrimitive();
                EXPECT_EQ(value.getType(), PropertyType::INTEGER);
                EXPECT_EQ(value.toString(), key->toString());
            }
            const auto counts = debug::PerfTrace::snapshotAndReset();
            const auto count = [&](const char *metric) -> uint64_t {
                const auto found = counts.find(metric);
                return found == counts.end() ? 0 : found->second.totalValue;
            };
            EXPECT_EQ(count("a822.catalog_probe"), probes);
            EXPECT_EQ(count("native_graph.read.index_candidate_verified_rows"), indexed);
        }
    };

    std::optional<std::string> savedSetting;
    std::filesystem::path path;
    std::shared_ptr<RelocatableStorageBackend> backend;
    std::unique_ptr<QueryEngine> engine;
};

TEST_F(ExperimentalInt64Index, RoutesOnlyOptedInScalarIntegerQueries) {
    engine->execute("CREATE CONSTRAINT u FOR (n:N) REQUIRE n.k IS UNIQUE");
    engine->execute("CREATE (:N {k:7}), (:N {k:7.0}), (:N {k:'7'}), (:N {k:8})");
    {
        Read reader(*this);
        reader.expect(original, 1, 0, 0);
    }
    setSwitch("1");
    {
        Read reader(*this);
        reader.expect(original, 1, 1, 1);
    }
    {
        Read reader(*this);
        reader.expect(original, 0, 1, 0, PropertyValue(int64_t{9}));
    }
    {
        Read reader(*this);
        ASSERT_EQ(reader.run("MATCH (n:N {k:$key}) RETURN n.k").getRows().size(), 1U);
        reader.expect(original, 1, 0, 1);
        reader.expect(original, 0, 0, 0, PropertyValue(int64_t{9}));
        reader.expect("OPTIONAL MATCH (n:N) WHERE n.k=$key RETURN n.k", 1, 0, 0);
        const Trace trace;
        EXPECT_THROW(reader.run(original, std::nullopt), std::exception);
        const auto counts = debug::PerfTrace::snapshotAndReset();
        EXPECT_EQ(counts.count("a822.catalog_probe"), 0U);
    }
}

TEST_F(ExperimentalInt64Index, UsesOnlyTheCurrentSnapshotConstraint) {
    engine->execute("CREATE CONSTRAINT u FOR (n:N) REQUIRE n.k IS UNIQUE");
    engine->execute("CREATE (:N {k:7,j:1})");
    setSwitch("1");
    Read old(*this);
    old.expect(original, 1, 1, 1);
    constexpr auto oracle = "MATCH (n:N) WHERE n.k=$key RETURN id(n),n.k ORDER BY id(n)";
    auto before = old.run(oracle);
    ASSERT_EQ(before.getRows().size(), 1U);
    const auto id = before.getRows().front().at(before.getColumns().front()).asPrimitive().toString();
    engine->execute("DROP CONSTRAINT u");
    engine->execute("CREATE (:N {k:7,j:2})");
    {
        Read fresh(*this);
        fresh.expect(original, 2, 1, 0);
    }
    engine->execute("CREATE CONSTRAINT c FOR (n:N) REQUIRE (n.k,n.j) IS NODE KEY");
    {
        Read fresh(*this);
        fresh.expect(original, 2, 1, 0);
    }
    auto after = old.run(oracle);
    ASSERT_EQ(after.getRows().size(), 1U);
    EXPECT_EQ(after.getRows().front().at(after.getColumns().front()).asPrimitive().toString(), id);
    ASSERT_EQ(old.run("MATCH (n:N {k:$key}) RETURN n.k").getRows().size(), 1U);
    old.expect(original, 1, 0, 1);
}
}
