#include "ApiTestFixture.hpp"
#include "graph/debug/PerfTrace.hpp"
#include <stop_token>

TEST_F(CppApiTest, ExplicitMembershipPublicationAndFallback) {
    using Trace = graph::debug::PerfTrace;
    using Status = zyx::MembershipStatus;
    auto w = db->beginTransaction();
    constexpr size_t cap = 2U << 20;
    ASSERT_EQ(w.prepareNodeMembership(cap).status, Status::ReadOnlyRequired);
    const auto a = w.createNode("N", {}), b = w.createNode("N", {});
    for (int64_t i : {1, 2}) (void)w.createEdge(a, b, "E", {{"n", i}});
    w.commit();

    struct Events {
        std::stop_source cancel;
        int64_t hits = 0;
        bool prior = Trace::areValuesEnabled();
        ~Events() { Trace::setValueCollectionEnabled(prior); }
    } events;
    Trace::ScopedObserver observer(&events, [](void *p, std::string_view k, int64_t v, bool duration) noexcept {
        if (duration) return;
        auto& e = *static_cast<Events*>(p);
        if (k == "membership.staged") e.cancel.request_stop();
        if (k == "membership.hit") e.hits += v;
    });
    Trace::setValueCollectionEnabled(true);
    auto tx = db->beginReadOnlyTransaction();
    const std::string q = "MATCH ()-[e:E]->() WHERE e.n >= $lo RETURN count(*) AS n,max(e.n) AS last";
    auto check = [&](int64_t expectedHits) {
        events.hits = 0;
        auto r = tx.execute(q, {{"lo", int64_t{1}}});
        ASSERT_TRUE(r.isSuccess()) << r.getError();
        ASSERT_TRUE(r.hasNext()); r.next();
        EXPECT_EQ(std::get<int64_t>(r.get("n")), 2);
        EXPECT_EQ(std::get<int64_t>(r.get("last")), 2);
        EXPECT_FALSE(r.hasNext());
        EXPECT_EQ(events.hits, expectedHits);
    };
    check(0);
    ASSERT_EQ(tx.prepareNodeMembership(1).status, Status::ResourceDenied);
    ASSERT_EQ(tx.prepareNodeMembership(cap, events.cancel.get_token()).status, Status::Cancelled);
    check(0);
    auto info = tx.prepareNodeMembership(cap);
    ASSERT_EQ(info.status, Status::Ready);
    ASSERT_GT(info.peakBytes, info.retainedBytes);
    ASSERT_LE(info.peakBytes, cap);
    EXPECT_EQ(tx.prepareNodeMembership(cap).status, Status::AlreadyReady);
    check(2);
    events.hits = 0;
    EXPECT_FALSE(tx.execute(q).isSuccess());
    EXPECT_EQ(events.hits, 0);
    tx.rollback();
    EXPECT_EQ(tx.prepareNodeMembership(cap).status, Status::Inactive);
}
