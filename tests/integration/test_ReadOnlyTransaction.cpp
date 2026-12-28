/**
 * @file test_ReadOnlyTransaction.cpp
 * @brief End-to-end integration tests for read-only transaction access control.
 *
 * Tests the 3-layer defense:
 * 1. Plan layer: QueryEngine rejects write plans under EM_READ_ONLY
 * 2. API layer: zyx::Transaction::isReadOnly() / graph::Transaction read-only
 * 3. Storage layer: the native transaction guard prevents writes
 *
 * Licensed under the Apache License, Version 2.0
 **/

#include <boost/uuid/uuid.hpp>
#include <boost/uuid/uuid_generators.hpp>
#include <boost/uuid/uuid_io.hpp>
#include <filesystem>
#include <array>
#include <gtest/gtest.h>

#include "graph/core/Database.hpp"
#include "graph/core/Transaction.hpp"
#include "graph/query/api/QueryResult.hpp"
#include "zyx/zyx.hpp"

namespace fs = std::filesystem;

// ============================================================================
// Integration tests via graph::Database (internal API)
// ============================================================================

class ReadOnlyTransactionInternalTest : public ::testing::Test {
protected:
	void SetUp() override {
		boost::uuids::uuid uuid = boost::uuids::random_generator()();
		testDbPath = fs::temp_directory_path() / ("test_ro_" + boost::uuids::to_string(uuid) + ".zyx");
		if (fs::exists(testDbPath))
			fs::remove_all(testDbPath);
		db = std::make_unique<graph::Database>(testDbPath.string());
		db->open();

		// Seed some data
		auto qe = db->getQueryEngine();
		auto txn = db->beginTransaction();
		static_cast<void>(txn.execute(*qe, "CREATE (a:Person {name: 'Alice', age: 30})"));
		static_cast<void>(txn.execute(*qe, "CREATE (b:Person {name: 'Bob', age: 25})"));
		static_cast<void>(
				txn.execute(*qe, "MATCH (a:Person {name: 'Alice'}) MATCH (b:Person {name: 'Bob'}) CREATE (a)-[:KNOWS]->(b)"));
		txn.commit();
	}

	void TearDown() override {
		if (db)
			db->close();
		db.reset();
		std::error_code ec;
		if (fs::exists(testDbPath))
			fs::remove_all(testDbPath, ec);
	}

	graph::query::QueryResult execute(const std::string &query) const {
		return db->getQueryEngine()->execute(query);
	}
	graph::query::QueryResult execute(graph::Transaction &transaction, const std::string &query) const {
		return transaction.execute(*db->getQueryEngine(), query);
	}

	fs::path testDbPath;
	std::unique_ptr<graph::Database> db;
};

TEST_F(ReadOnlyTransactionInternalTest, ReadOnlyTxnAllowsRead) {
	auto txn = db->beginReadOnlyTransaction();
	auto result = execute(txn, "MATCH (n:Person) RETURN n.name ORDER BY n.name");
	EXPECT_EQ(result.rowCount(), 2UL);
	txn.commit();
}

TEST_F(ReadOnlyTransactionInternalTest, ReadOnlyTxnBlocksCreate) {
	auto txn = db->beginReadOnlyTransaction();
	EXPECT_THROW(execute(txn, "CREATE (n:Person {name: 'Charlie'})"), std::runtime_error);
	txn.rollback();
}

TEST_F(ReadOnlyTransactionInternalTest, ReadOnlyTxnBlocksSet) {
	auto txn = db->beginReadOnlyTransaction();
	EXPECT_THROW(execute(txn, "MATCH (n:Person {name: 'Alice'}) SET n.age = 99"), std::runtime_error);
	txn.rollback();
}

TEST_F(ReadOnlyTransactionInternalTest, ReadOnlyTxnBlocksDelete) {
	auto txn = db->beginReadOnlyTransaction();
	EXPECT_THROW(execute(txn, "MATCH (n:Person {name: 'Bob'}) DELETE n"), std::runtime_error);
	txn.rollback();
}

TEST_F(ReadOnlyTransactionInternalTest, ReadOnlyTxnBlocksMerge) {
	auto txn = db->beginReadOnlyTransaction();
	EXPECT_THROW(execute(txn, "MERGE (n:Person {name: 'Dave'})"), std::runtime_error);
	txn.rollback();
}

TEST_F(ReadOnlyTransactionInternalTest, DataUnchangedAfterBlockedWrite) {
	// Attempt a write in a read-only transaction
	{
		auto txn = db->beginReadOnlyTransaction();
		EXPECT_THROW(execute(txn, "CREATE (n:Person {name: 'Ghost'})"), std::runtime_error);
		txn.rollback();
	}

	// Verify data is unchanged
	auto result = execute("MATCH (n:Person) RETURN n.name ORDER BY n.name");
	EXPECT_EQ(result.rowCount(), 2UL);
}

TEST_F(ReadOnlyTransactionInternalTest, ReadWriteTxnStillWorks) {
	// A normal transaction should still allow writes
	auto txn = db->beginTransaction();
	auto result = execute(txn, "CREATE (n:Person {name: 'Charlie'}) RETURN n.name");
	EXPECT_EQ(result.rowCount(), 1UL);
	txn.commit();

	auto verifyResult = execute("MATCH (n:Person) RETURN n.name");
	EXPECT_EQ(verifyResult.rowCount(), 3UL);
}

// ============================================================================
// Integration tests via zyx::Database (public API)
// ============================================================================

class ReadOnlyTransactionPublicTest : public ::testing::Test {
protected:
	void SetUp() override {
		boost::uuids::uuid uuid = boost::uuids::random_generator()();
		testDbPath = fs::temp_directory_path() / ("test_ro_pub_" + boost::uuids::to_string(uuid) + ".zyx");
		fs::remove_all(testDbPath);

		db = std::make_unique<zyx::Database>(testDbPath.string());
		db->open();

		// Seed data
		auto res = db->execute("CREATE (a:Person {name: 'Alice', age: 30})");
		ASSERT_TRUE(res.isSuccess());
		res = db->execute("CREATE (b:Person {name: 'Bob', age: 25})");
		ASSERT_TRUE(res.isSuccess());
	}

	void TearDown() override {
		db.reset();
		std::error_code ec;
		fs::remove_all(testDbPath, ec);
	}

	fs::path testDbPath;
	std::unique_ptr<zyx::Database> db;
};

TEST_F(ReadOnlyTransactionPublicTest, IsReadOnlyFlag) {
	auto txn = db->beginReadOnlyTransaction();
	EXPECT_TRUE(txn.isReadOnly());
	txn.commit();
}

TEST_F(ReadOnlyTransactionPublicTest, NormalTxnIsNotReadOnly) {
	auto txn = db->beginTransaction();
	EXPECT_FALSE(txn.isReadOnly());
	txn.rollback();
}

TEST_F(ReadOnlyTransactionPublicTest, ReadOnlyTxnAllowsRead) {
	auto txn = db->beginReadOnlyTransaction();
	auto res = txn.execute("MATCH (n:Person) RETURN n.name ORDER BY n.name");
	EXPECT_TRUE(res.isSuccess());

	int count = 0;
	while (res.hasNext()) {
		res.next();
		count++;
	}
	EXPECT_EQ(count, 2);
	txn.commit();
}

TEST_F(ReadOnlyTransactionPublicTest, ReadOnlyTxnBlocksCreate) {
	auto txn = db->beginReadOnlyTransaction();
	auto res = txn.execute("CREATE (n:Person {name: 'Charlie'})");
	EXPECT_FALSE(res.isSuccess());
	EXPECT_FALSE(res.getError().empty());
	txn.rollback();
}

TEST_F(ReadOnlyTransactionPublicTest, ReadOnlyTxnBlocksSet) {
	auto txn = db->beginReadOnlyTransaction();
	auto res = txn.execute("MATCH (n:Person {name: 'Alice'}) SET n.age = 99");
	EXPECT_FALSE(res.isSuccess());
	txn.rollback();
}

TEST_F(ReadOnlyTransactionPublicTest, ReadOnlyTxnBlocksDelete) {
	auto txn = db->beginReadOnlyTransaction();
	auto res = txn.execute("MATCH (n:Person {name: 'Bob'}) DELETE n");
	EXPECT_FALSE(res.isSuccess());
	txn.rollback();
}

TEST_F(ReadOnlyTransactionPublicTest, DataUnchangedAfterBlockedWrite) {
	{
		auto txn = db->beginReadOnlyTransaction();
		auto res = txn.execute("CREATE (n:Person {name: 'Ghost'})");
		EXPECT_FALSE(res.isSuccess());
		txn.rollback();
	}

	// Verify only original data exists
	auto res = db->execute("MATCH (n:Person) RETURN n.name");
	EXPECT_TRUE(res.isSuccess());
	int count = 0;
	while (res.hasNext()) {
		res.next();
		count++;
	}
	EXPECT_EQ(count, 2);
}

TEST_F(ReadOnlyTransactionPublicTest, SequentialReadOnlyThenWriteTxn) {
	// Read-only transaction first
	{
		auto txn = db->beginReadOnlyTransaction();
		auto res = txn.execute("MATCH (n:Person) RETURN n.name");
		EXPECT_TRUE(res.isSuccess());
		txn.commit();
	}

	// Then a normal write transaction
	{
		auto txn = db->beginTransaction();
		auto res = txn.execute("CREATE (n:Person {name: 'Charlie'})");
		EXPECT_TRUE(res.isSuccess());
		txn.commit();
	}

	// Verify
	auto res = db->execute("MATCH (n:Person) RETURN n.name");
	EXPECT_TRUE(res.isSuccess());
	int count = 0;
	while (res.hasNext()) {
		res.next();
		count++;
	}
	EXPECT_EQ(count, 3);
}

namespace {
enum class ReaderFile { Direct, HardLink, IndependentCopy };

void checkRelationshipPageVersions(std::unique_ptr<zyx::Database> &db, const fs::path &testDbPath,
                                   ReaderFile readerFile) {
	db->setThreadPoolSize(1);
	{
		auto seed = db->beginTransaction();
		ASSERT_EQ(seed.createNode("N", {}), 3U);
		ASSERT_EQ(seed.createNode("N", {}), 4U);
		seed.commit();
	}
	for (int i = 0; i < 2; ++i) {
		auto seed = db->beginTransaction();
		ASSERT_GT(seed.createEdge(3, 4, "E", {{"i", int64_t{2}}}), 0U);
		seed.commit();
	}
	const auto readRows = [](zyx::Transaction &tx) {
		auto result = tx.execute("MATCH (a:N)-[e:E]->(b:N) RETURN id(e),id(a),id(b),e.i ORDER BY id(e)");
		if (!result.isSuccess())
			throw std::runtime_error(result.getError());
		std::vector<std::array<int64_t, 4>> rows;
		while (result.hasNext()) {
			result.next();
			rows.push_back({std::get<int64_t>(result.get(0)), std::get<int64_t>(result.get(1)),
							std::get<int64_t>(result.get(2)), std::get<int64_t>(result.get(3))});
		}
		return rows;
	};
	const fs::path alternate = testDbPath.string() + ".alternate";
	struct Cleanup {
		fs::path path;
		~Cleanup() { std::error_code error; fs::remove(path, error); }
	} cleanup{alternate};
	std::unique_ptr<zyx::Database> other;
	if (readerFile != ReaderFile::Direct) {
		std::error_code error;
		if (readerFile == ReaderFile::HardLink) {
			fs::create_hard_link(testDbPath, alternate, error);
			if (error) GTEST_SKIP() << "hard links unavailable: " << error.message();
			ASSERT_TRUE(fs::equivalent(testDbPath, alternate));
		} else {
			db->close();
			ASSERT_TRUE(fs::copy_file(testDbPath, alternate));
			ASSERT_FALSE(fs::equivalent(testDbPath, alternate));
			ASSERT_TRUE(db->openIfExists());
		}
		other = std::make_unique<zyx::Database>(alternate.string());
		other->setThreadPoolSize(1);
		ASSERT_TRUE(other->openIfExists());
	}
	auto &reader = other ? *other : *db;
	zyx::Database writer(testDbPath.string());
	writer.setThreadPoolSize(1);
	ASSERT_TRUE(writer.openIfExists());
	const auto mutate = [&](const std::string &statement, bool publish = true) {
		auto tx = writer.beginTransaction();
		auto result = tx.execute(statement);
		ASSERT_TRUE(result.isSuccess()) << result.getError();
		while (result.hasNext()) result.next();
		if (publish) tx.commit();
		else tx.rollback();
	};

	auto before = reader.beginReadOnlyTransaction();
	const auto first = readRows(before);
	ASSERT_EQ(first.size(), 2U);
	mutate("MATCH (a:N) WHERE id(a)=3 REMOVE a:N RETURN id(a)");
	EXPECT_EQ(readRows(before), first);
	if (readerFile == ReaderFile::IndependentCopy) {
		auto freshCopy = reader.beginReadOnlyTransaction();
		EXPECT_EQ(readRows(freshCopy), first);
		auto freshOriginal = writer.beginReadOnlyTransaction();
		EXPECT_TRUE(readRows(freshOriginal).empty());
		return;
	}
	before.rollback();
	auto removedLabel = reader.beginReadOnlyTransaction();
	EXPECT_TRUE(readRows(removedLabel).empty());
	auto create = writer.beginTransaction();
	for (const char *query : {
		 "MATCH (a) WHERE id(a)=3 SET a:N RETURN id(a)",
		 "MATCH (a:N),(b:N) WHERE id(a)=3 AND id(b)=4 CREATE (a)-[e:E {i:2}]->(b) RETURN id(e)",
		 "MATCH (a:N) WHERE id(a)=3 CREATE (a)-[e:E {i:2}]->(a) RETURN id(e)"}) {
		auto result = create.execute(query);
		ASSERT_TRUE(result.isSuccess()) << result.getError();
		while (result.hasNext()) result.next();
	}
	create.commit();
	EXPECT_TRUE(readRows(removedLabel).empty());
	removedLabel.rollback();

	auto old = reader.beginReadOnlyTransaction();
	const auto four = readRows(old);
	ASSERT_EQ(four.size(), 4U);
	mutate("MATCH ()-[e:E]->() WHERE id(e)=" + std::to_string(four.front()[0]) + " DELETE e RETURN count(*)");
	EXPECT_EQ(readRows(old), four);
	auto fresh = reader.beginReadOnlyTransaction();
	const auto three = readRows(fresh);
	ASSERT_EQ(three, (std::vector<std::array<int64_t, 4>>(four.begin() + 1, four.end())));
	mutate("MATCH ()-[e:E]->() WHERE id(e)=" + std::to_string(three.front()[0]) + " SET e.i=333 RETURN e.i", false);
	fresh.rollback();
	auto afterRollback = reader.beginReadOnlyTransaction();
	EXPECT_EQ(readRows(afterRollback), three);
	mutate("MATCH ()-[e:E]->() WHERE id(e)=" + std::to_string(three.front()[0]) + " SET e.i=222 RETURN e.i");
	EXPECT_EQ(readRows(afterRollback), three);
	auto expected = three;
	expected.front()[3] = 222;
	auto afterCommit = reader.beginReadOnlyTransaction();
	EXPECT_EQ(readRows(afterCommit), expected);
	zyx::Database reopened(testDbPath.string());
	ASSERT_TRUE(reopened.openIfExists());
	auto independent = reopened.beginReadOnlyTransaction();
	EXPECT_EQ(readRows(independent), expected);
}
} // namespace

TEST_F(ReadOnlyTransactionPublicTest, ExistingHandleSeesCommittedRelationshipPageVersion) {
	checkRelationshipPageVersions(db, testDbPath, ReaderFile::Direct);
}

TEST_F(ReadOnlyTransactionPublicTest, HardLinkReaderSeesCommittedRelationshipPageVersion) {
	checkRelationshipPageVersions(db, testDbPath, ReaderFile::HardLink);
}

TEST_F(ReadOnlyTransactionPublicTest, IndependentCopyDoesNotFollowOriginalPublication) {
	checkRelationshipPageVersions(db, testDbPath, ReaderFile::IndependentCopy);
}
