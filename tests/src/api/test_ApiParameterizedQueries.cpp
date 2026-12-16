/**
 * @file test_ApiParameterizedQueries.cpp
 * @brief Tests for parameterized queries with inline property patterns.
 *
 * Covers:
 * - CREATE (n:L {prop: $p}) with parameter values stored correctly
 * - MATCH (n:L {prop: $p}) with inline property parameter resolution
 * - Traversal with parameterized node/edge properties
 * - Multiple parameter types (string, int, double, bool)
 *
 * Licensed under the Apache License, Version 2.0
 **/

#include <gtest/gtest.h>
#include "ApiTestFixture.hpp"

// =============================================================================
// Parameterized CREATE — verify properties are stored
// =============================================================================

TEST_F(CppApiTest, CreateWithParamString_PropertyStored) {
	auto res = db->execute(
		"CREATE (n:Person {name: $name}) RETURN n.name AS name",
		{{"name", std::string("Alice")}}
	);
	ASSERT_TRUE(res.isSuccess());
	ASSERT_TRUE(res.hasNext());
	res.next();
	auto val = res.get("name");
	ASSERT_TRUE(std::holds_alternative<std::string>(val));
	EXPECT_EQ(std::get<std::string>(val), "Alice");
}

TEST_F(CppApiTest, CreateWithParamInt_PropertyStored) {
	auto res = db->execute(
		"CREATE (n:T {x: $x}) RETURN n.x AS x",
		{{"x", (int64_t)42}}
	);
	ASSERT_TRUE(res.isSuccess());
	ASSERT_TRUE(res.hasNext());
	res.next();
	auto val = res.get("x");
	ASSERT_TRUE(std::holds_alternative<int64_t>(val));
	EXPECT_EQ(std::get<int64_t>(val), 42);
}

TEST_F(CppApiTest, CreateWithParamDouble_PropertyStored) {
	auto res = db->execute(
		"CREATE (n:T {x: $x}) RETURN n.x AS x",
		{{"x", 3.14}}
	);
	ASSERT_TRUE(res.isSuccess());
	ASSERT_TRUE(res.hasNext());
	res.next();
	auto val = res.get("x");
	ASSERT_TRUE(std::holds_alternative<double>(val));
	EXPECT_DOUBLE_EQ(std::get<double>(val), 3.14);
}

TEST_F(CppApiTest, CreateWithParamBool_PropertyStored) {
	auto res = db->execute(
		"CREATE (n:T {active: $active}) RETURN n.active AS active",
		{{"active", true}}
	);
	ASSERT_TRUE(res.isSuccess());
	ASSERT_TRUE(res.hasNext());
	res.next();
	auto val = res.get("active");
	ASSERT_TRUE(std::holds_alternative<bool>(val));
	EXPECT_TRUE(std::get<bool>(val));
}

TEST_F(CppApiTest, CreateWithParam_ThenMatchVerify) {
	// CREATE with params, then MATCH with literal to verify stored value
	(void)db->execute(
		"CREATE (n:Person {name: $name, age: $age})",
		{{"name", std::string("Alice")}, {"age", (int64_t)30}}
	);

	auto res = db->execute("MATCH (n:Person {name: 'Alice'}) RETURN n.age AS age");
	ASSERT_TRUE(res.isSuccess());
	ASSERT_TRUE(res.hasNext());
	res.next();
	auto val = res.get("age");
	ASSERT_TRUE(std::holds_alternative<int64_t>(val));
	EXPECT_EQ(std::get<int64_t>(val), 30);
}

// =============================================================================
// Parameterized MATCH — inline property pattern with $param
// =============================================================================

TEST_F(CppApiTest, MatchInlineParam_String) {
	(void)db->execute("CREATE (n:Person {name: 'Alice', age: 30})");
	(void)db->execute("CREATE (n:Person {name: 'Bob', age: 25})");

	auto res = db->execute(
		"MATCH (n:Person {name: $name}) RETURN n.age AS age",
		{{"name", std::string("Alice")}}
	);
	ASSERT_TRUE(res.isSuccess());
	ASSERT_TRUE(res.hasNext());
	res.next();
	auto val = res.get("age");
	ASSERT_TRUE(std::holds_alternative<int64_t>(val));
	EXPECT_EQ(std::get<int64_t>(val), 30);
	EXPECT_FALSE(res.hasNext()); // Only Alice matches
}

TEST_F(CppApiTest, MatchInlineParam_Int) {
	(void)db->execute("CREATE (n:T {x: 42, label: 'first'})");
	(void)db->execute("CREATE (n:T {x: 99, label: 'second'})");

	auto res = db->execute(
		"MATCH (n:T {x: $val}) RETURN n.label AS label",
		{{"val", (int64_t)42}}
	);
	ASSERT_TRUE(res.isSuccess());
	ASSERT_TRUE(res.hasNext());
	res.next();
	auto val = res.get("label");
	ASSERT_TRUE(std::holds_alternative<std::string>(val));
	EXPECT_EQ(std::get<std::string>(val), "first");
	EXPECT_FALSE(res.hasNext());
}

TEST_F(CppApiTest, MatchInlineParam_Double) {
	(void)db->execute("CREATE (n:T {score: 9.5, name: 'good'})");
	(void)db->execute("CREATE (n:T {score: 3.0, name: 'bad'})");

	auto res = db->execute(
		"MATCH (n:T {score: $s}) RETURN n.name AS name",
		{{"s", 9.5}}
	);
	ASSERT_TRUE(res.isSuccess());
	ASSERT_TRUE(res.hasNext());
	res.next();
	auto val = res.get("name");
	ASSERT_TRUE(std::holds_alternative<std::string>(val));
	EXPECT_EQ(std::get<std::string>(val), "good");
	EXPECT_FALSE(res.hasNext());
}

TEST_F(CppApiTest, MatchInlineParam_Bool) {
	(void)db->execute("CREATE (n:T {active: true, name: 'on'})");
	(void)db->execute("CREATE (n:T {active: false, name: 'off'})");

	auto res = db->execute(
		"MATCH (n:T {active: $a}) RETURN n.name AS name",
		{{"a", true}}
	);
	ASSERT_TRUE(res.isSuccess());
	ASSERT_TRUE(res.hasNext());
	res.next();
	auto val = res.get("name");
	ASSERT_TRUE(std::holds_alternative<std::string>(val));
	EXPECT_EQ(std::get<std::string>(val), "on");
	EXPECT_FALSE(res.hasNext());
}

TEST_F(CppApiTest, MatchInlineParam_MultipleProperties) {
	(void)db->execute("CREATE (n:Person {name: 'Alice', age: 30})");
	(void)db->execute("CREATE (n:Person {name: 'Alice', age: 25})");
	(void)db->execute("CREATE (n:Person {name: 'Bob', age: 30})");

	auto res = db->execute(
		"MATCH (n:Person {name: $name, age: $age}) RETURN n.name AS name, n.age AS age",
		{{"name", std::string("Alice")}, {"age", (int64_t)30}}
	);
	ASSERT_TRUE(res.isSuccess());
	ASSERT_TRUE(res.hasNext());
	res.next();
	EXPECT_EQ(std::get<std::string>(res.get("name")), "Alice");
	EXPECT_EQ(std::get<int64_t>(res.get("age")), 30);
	EXPECT_FALSE(res.hasNext()); // Only one match
}

TEST_F(CppApiTest, MatchInlineParam_NoMatch) {
	(void)db->execute("CREATE (n:Person {name: 'Alice'})");

	auto res = db->execute(
		"MATCH (n:Person {name: $name}) RETURN n.name AS name",
		{{"name", std::string("NonExistent")}}
	);
	ASSERT_TRUE(res.isSuccess());
	EXPECT_FALSE(res.hasNext());
}

TEST_F(CppApiTest, MatchInlineParam_MixedLiteralAndParam) {
	(void)db->execute("CREATE (n:Person {name: 'Alice', city: 'NYC', age: 30})");
	(void)db->execute("CREATE (n:Person {name: 'Bob', city: 'NYC', age: 25})");

	// Mix literal 'NYC' with parameter $name
	auto res = db->execute(
		"MATCH (n:Person {city: 'NYC', name: $name}) RETURN n.age AS age",
		{{"name", std::string("Alice")}}
	);
	ASSERT_TRUE(res.isSuccess());
	ASSERT_TRUE(res.hasNext());
	res.next();
	EXPECT_EQ(std::get<int64_t>(res.get("age")), 30);
	EXPECT_FALSE(res.hasNext());
}

// =============================================================================
// Parameterized MATCH in traversals
// =============================================================================

TEST_F(CppApiTest, MatchTraversal_ParamOnSourceNode) {
	(void)db->execute("CREATE (a:Person {name: 'Alice'})-[:KNOWS]->(b:Person {name: 'Bob'})");
	(void)db->execute("CREATE (c:Person {name: 'Carol'})-[:KNOWS]->(d:Person {name: 'Dave'})");

	auto res = db->execute(
		"MATCH (a:Person {name: $name})-[:KNOWS]->(b:Person) RETURN b.name AS friend",
		{{"name", std::string("Alice")}}
	);
	ASSERT_TRUE(res.isSuccess());
	ASSERT_TRUE(res.hasNext());
	res.next();
	EXPECT_EQ(std::get<std::string>(res.get("friend")), "Bob");
	EXPECT_FALSE(res.hasNext());
}

TEST_F(CppApiTest, MatchTraversal_ParamOnTargetNode) {
	(void)db->execute("CREATE (a:Person {name: 'Alice'})-[:KNOWS]->(b:Person {name: 'Bob'})");
	(void)db->execute("CREATE (a:Person {name: 'Alice'})-[:KNOWS]->(c:Person {name: 'Carol'})");

	auto res = db->execute(
		"MATCH (a:Person)-[:KNOWS]->(b:Person {name: $target}) RETURN a.name AS person",
		{{"target", std::string("Bob")}}
	);
	ASSERT_TRUE(res.isSuccess());
	ASSERT_TRUE(res.hasNext());
	res.next();
	EXPECT_EQ(std::get<std::string>(res.get("person")), "Alice");
	EXPECT_FALSE(res.hasNext());
}

TEST_F(CppApiTest, MatchTraversal_ParamOnBothNodes) {
	(void)db->execute("CREATE (a:Person {name: 'Alice'})-[:KNOWS]->(b:Person {name: 'Bob'})");
	(void)db->execute("CREATE (a:Person {name: 'Alice'})-[:KNOWS]->(c:Person {name: 'Carol'})");
	(void)db->execute("CREATE (d:Person {name: 'Dave'})-[:KNOWS]->(e:Person {name: 'Bob'})");

	auto res = db->execute(
		"MATCH (a:Person {name: $src})-[:KNOWS]->(b:Person {name: $dst}) RETURN a.name AS src, b.name AS dst",
		{{"src", std::string("Alice")}, {"dst", std::string("Bob")}}
	);
	ASSERT_TRUE(res.isSuccess());
	ASSERT_TRUE(res.hasNext());
	res.next();
	EXPECT_EQ(std::get<std::string>(res.get("src")), "Alice");
	EXPECT_EQ(std::get<std::string>(res.get("dst")), "Bob");
	EXPECT_FALSE(res.hasNext());
}

// =============================================================================
// Combined CREATE + MATCH with parameters (end-to-end)
// =============================================================================

TEST_F(CppApiTest, CreateThenMatchWithParams_EndToEnd) {
	// Create with params
	(void)db->execute("CREATE (n:Person {name: $name, age: $age})",
		{{"name", std::string("Alice")}, {"age", (int64_t)30}});
	(void)db->execute("CREATE (n:Person {name: $name, age: $age})",
		{{"name", std::string("Bob")}, {"age", (int64_t)25}});

	// MATCH with inline params
	auto res = db->execute(
		"MATCH (n:Person {name: $name}) RETURN n.age AS age",
		{{"name", std::string("Bob")}}
	);
	ASSERT_TRUE(res.isSuccess());
	ASSERT_TRUE(res.hasNext());
	res.next();
	EXPECT_EQ(std::get<int64_t>(res.get("age")), 25);
	EXPECT_FALSE(res.hasNext());
}

TEST_F(CppApiTest, CreateAndMatchInTraversal_FullParamPipeline) {
	// Create graph with params
	(void)db->execute("CREATE (n:Person {name: $name})", {{"name", std::string("Alice")}});
	(void)db->execute("CREATE (n:Person {name: $name})", {{"name", std::string("Bob")}});
	(void)db->execute("CREATE (n:Movie {title: $title})", {{"title", std::string("Matrix")}});

	// Create edge using literal MATCH for cross-product join
	(void)db->execute(
		"MATCH (a:Person {name: 'Alice'}), (m:Movie {title: 'Matrix'}) "
		"CREATE (a)-[:RATED {score: 9.5}]->(m)"
	);

	// Query back with param on source node in traversal
	auto res = db->execute(
		"MATCH (p:Person {name: $name})-[r:RATED]->(m:Movie) "
		"RETURN m.title AS title, r.score AS score",
		{{"name", std::string("Alice")}}
	);
	ASSERT_TRUE(res.isSuccess());
	ASSERT_TRUE(res.hasNext());
	res.next();
	EXPECT_EQ(std::get<std::string>(res.get("title")), "Matrix");
	EXPECT_DOUBLE_EQ(std::get<double>(res.get("score")), 9.5);
	EXPECT_FALSE(res.hasNext());
}

TEST_F(CppApiTest, InParameterUsesCurrentStatementKeysAndPreservesNullShortCircuit) {
    const std::string query = "RETURN $value IN $keys AS found";
    auto keys = std::make_shared<zyx::ValueList>();
    keys->elements = {int64_t{7}, zyx::Value{}, int64_t{7}};
    auto tx = db->beginReadOnlyTransaction();
    const auto check = [&](const auto &params, const zyx::Value &expected) {
        auto result = tx.execute(query, params);
        ASSERT_TRUE(result.isSuccess()) << result.getError();
        ASSERT_TRUE(result.hasNext());
        result.next();
        EXPECT_EQ(result.get(0), expected);
        EXPECT_FALSE(result.hasNext());
    };
    using Params = std::unordered_map<std::string, zyx::Value>;
    check(Params{{"value", int64_t{7}}, {"keys", keys}}, true);
    check(Params{{"value", zyx::Value{}}}, zyx::Value{});
    EXPECT_FALSE(tx.execute(query, Params{{"value", int64_t{7}}}).isSuccess());
    check(Params{{"value", int64_t{9}}, {"keys", keys}}, zyx::Value{});
    keys->elements = {int64_t{9}};
    check(Params{{"value", int64_t{7}}, {"keys", keys}}, false);
    keys->elements = {int64_t{7}};
    check(Params{{"value", int64_t{7}}, {"keys", keys}}, true);
    tx.commit();
}

#include "graph/debug/PerfTrace.hpp"
#include <cstdlib>

namespace {
class ScopedFirstTrial {
    static constexpr const char* key = "ZYX_FIRST_TRIAL";
    const char* initial = std::getenv(key);
    const bool present = initial != nullptr;
    const std::string previous = present ? initial : "";

    static int set(const char* value) {
#ifdef _WIN32
        return _putenv_s(key, value ? value : "");
#else
        return value ? setenv(key, value, 1) : unsetenv(key);
#endif
    }
public:
    explicit ScopedFirstTrial(bool enable) { EXPECT_EQ(set(enable ? "1" : nullptr), 0); }
    ~ScopedFirstTrial() { EXPECT_EQ(set(present ? previous.c_str() : nullptr), 0); }
};
}

TEST_F(CppApiTest, FirstBatchMixedDomainAndFallback) {
    auto w = db->beginTransaction();
    auto a = w.createNode("N", {}), b = w.createNode("N", {});
    for (int i = 0; i < 1234; ++i) {
        std::unordered_map<std::string, zyx::Value> fields;
        if (i % 9) fields["i"] = int64_t(i);
        if (i == 670) fields["i"] = 2000.5;
        (void)w.createEdge(a, i % 7 ? b : a, "E", fields);
    }
    w.commit();
    using T = graph::debug::PerfTrace;
    struct Counts { int64_t scalar = 0, generic = 0; } counts;
    struct Restore { bool old; ~Restore() { T::setValueCollectionEnabled(old); } } restore{T::areValuesEnabled()};
    T::setValueCollectionEnabled(true);
    T::ScopedObserver observer(&counts, [](void* p, std::string_view key, int64_t n, bool duration) noexcept {
        if (duration) return;
        auto& seen = *static_cast<Counts*>(p);
        if (key == "typed.scalar.rows") seen.scalar += n;
        if (key == "typed.generic.rows") seen.generic += n;
    });
    ScopedFirstTrial trial(true);
    auto tx = db->beginReadOnlyTransaction();
    const std::string query = "MATCH ()-[e:E]->() WHERE e.i >= $lo RETURN count(*) AS n,max(e.i) AS last";
    auto r = tx.execute(query, {{"lo", int64_t{1}}});
    ASSERT_TRUE(r.isSuccess()) << r.getError();
    ASSERT_TRUE(r.hasNext());
    r.next();
    EXPECT_EQ(std::get<int64_t>(r.get(0)), 1096);
    EXPECT_EQ(std::get<double>(r.get(1)), 2000.5);
    EXPECT_FALSE(r.hasNext());
    EXPECT_GT(counts.scalar, 0);
    EXPECT_GT(counts.generic, 0);
    EXPECT_EQ(counts.scalar + counts.generic, 1234);
    counts = {};
    EXPECT_FALSE(tx.execute(query).isSuccess());
    auto one = tx.execute("MATCH ()-[e:E]->() RETURN id(e) LIMIT 1");
    ASSERT_TRUE(one.isSuccess()) << one.getError();
    ASSERT_TRUE(one.hasNext());
    one.next();
    EXPECT_FALSE(one.hasNext());
    EXPECT_EQ(counts.scalar + counts.generic, 0);
}

TEST_F(CppApiTest, FirstBatchReadPinAndAdmission) {
    using Trace = graph::debug::PerfTrace;
    struct Restore {
        bool old = Trace::areValuesEnabled();
        ~Restore() { Trace::setValueCollectionEnabled(old); }
    } restore;
    Trace::setValueCollectionEnabled(true);
    int64_t rows = 0;
    Trace::ScopedObserver observer(&rows, [](void* p, std::string_view key, int64_t n, bool duration) noexcept {
        if (!duration && (key == "typed.scalar.rows" || key == "typed.generic.rows"))
            *static_cast<int64_t*>(p) += n;
    });
    auto w = db->beginTransaction();
    auto a = w.createNode("N", {{"k", int64_t{1}}});
    auto b = w.createNode("N", {{"k", int64_t{2}}});
    for (int64_t i : {2, 2, 3}) (void)w.createEdge(a, b, "E", {{"i", i}});
    (void)w.createEdge(a, a, "E", {{"i", int64_t{1}}});
    w.commit();
    auto old = db->beginReadOnlyTransaction();
    const std::string query = "MATCH ()-[e:E]->() WHERE e.i >= $lo RETURN count(*) AS n,max(e.i) AS last";
    const std::unordered_map<std::string, zyx::Value> params{{"lo", int64_t{1}}};
    auto check = [&](zyx::Result r, int64_t count, int64_t last, int64_t routed) {
        ASSERT_TRUE(r.isSuccess()) << r.getError();
        ASSERT_TRUE(r.hasNext());
        r.next();
        EXPECT_EQ(std::get<int64_t>(r.get(0)), count);
        EXPECT_EQ(std::get<int64_t>(r.get(1)), last);
        EXPECT_FALSE(r.hasNext());
        EXPECT_EQ(rows, routed);
        rows = 0;
    };
    auto fallback = [&] {
        auto r = old.execute(query, {{"lo", 1.0}});
        ASSERT_TRUE(r.isSuccess()) << r.getError();
        ASSERT_TRUE(r.hasNext());
        r.next();
        EXPECT_EQ(std::get<int64_t>(r.get(0)), 0);
        EXPECT_TRUE(std::holds_alternative<std::monostate>(r.get(1)));
        EXPECT_FALSE(r.hasNext());
        EXPECT_EQ(rows, 0);
    };
    std::string missing, denied, bound;
    {
        ScopedFirstTrial off(false);
        check(old.execute(query, params), 4, 3, 0);
        fallback();
        auto tight = old.executeAnalytical(query, params, {1024});
        ASSERT_FALSE(tight.isSuccess());
        bound = tight.getError();
        auto err = old.execute(query);
        ASSERT_FALSE(err.isSuccess());
        missing = err.getError();
        auto limited = old.executeAnalytical(query, {}, {1024});
        ASSERT_FALSE(limited.isSuccess());
        denied = limited.getError();
    }
    ScopedFirstTrial on(true);
    check(old.execute(query, params), 4, 3, 4);
    check(old.executeAnalytical(query, params, {160U << 10}), 4, 3, 0);
    auto tight = old.executeAnalytical(query, params, {1024});
    ASSERT_FALSE(tight.isSuccess());
    EXPECT_EQ(tight.getError(), bound);
    {
        ScopedFirstTrial off(false);
        auto repeated = old.executeAnalytical(query, params, {1024});
        ASSERT_FALSE(repeated.isSuccess());
        EXPECT_EQ(repeated.getError(), tight.getError());
        EXPECT_EQ(repeated.getError(), bound);
    }
    fallback();
    auto err = old.execute(query);
    ASSERT_FALSE(err.isSuccess());
    EXPECT_EQ(err.getError(), missing);
    auto limited = old.executeAnalytical(query, {}, {1024});
    ASSERT_FALSE(limited.isSuccess());
    EXPECT_EQ(limited.getError(), denied);
    EXPECT_EQ(rows, 0);
    auto writer = db->beginTransaction();
    auto remove = writer.execute("MATCH (n:N {k:2}) DETACH DELETE n");
    ASSERT_TRUE(remove.isSuccess()) << remove.getError();
    writer.commit();
    check(old.execute(query, params), 4, 3, 4);
    auto fresh = db->beginReadOnlyTransaction();
    check(fresh.execute(query, params), 1, 1, 1);
}

TEST_F(CppApiTest, FirstBatchTightAdmissionFirstError) {
    auto w = db->beginTransaction();
    auto a = w.createNode("N", {}), b = w.createNode("N", {});
    for (int64_t i : {2, 2, 3}) (void)w.createEdge(a, b, "E", {{"i", i}});
    (void)w.createEdge(a, a, "E", {{"i", int64_t{1}}});
    w.commit();
    auto run = [&](bool enabled) {
        ScopedFirstTrial trial(enabled);
        auto tx = db->beginReadOnlyTransaction();
        auto r = tx.executeAnalytical(
            "MATCH ()-[e:E]->() WHERE e.i >= $lo RETURN count(*) AS n,max(e.i) AS last",
            {{"lo", int64_t{1}}}, {1024});
        EXPECT_FALSE(r.isSuccess());
        return r.getError();
    };
    const auto ordinary = run(false);
    EXPECT_EQ(run(true), ordinary);
    const auto enabledFirst = run(true);
    EXPECT_EQ(enabledFirst, run(false));
}
