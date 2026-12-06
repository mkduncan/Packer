// Built-in self-test (Section 30): every check passes on this build, and
// every compiled codec and filter has a known-answer vector that later builds decode.
#include "engine/selftest.hpp"
#include "registry/registry.hpp"

#include <gtest/gtest.h>
#include <set>

using namespace packer;
using namespace packer::engine;

TEST(Selftest, AllChecksPassOnThisBuild) {
    Progress pr;
    const SelftestReport r = run_selftest(pr);
    for (const auto& c : r.checks)
        EXPECT_TRUE(c.passed || c.skipped) << c.group << " / " << c.name << ": " << c.detail;
    EXPECT_EQ(r.failed, 0u);
    EXPECT_GT(r.passed, 20u);
    for (const auto& c : r.checks)
        if (c.skipped) {
            EXPECT_FALSE(c.detail.empty()) << c.name;
        } // every skip states its reason
}

TEST(Selftest, EveryCompiledCodecHasAPassingKnownAnswerAndRoundTrip) {
    Progress pr;
    const SelftestReport r = run_selftest(pr);
    std::set<std::string> kat, rt;
    for (const auto& c : r.checks) {
        if (!c.passed)
            continue;
        const std::string key = c.name.substr(0, c.name.find(':'));
        if (c.group == "known-answer")
            kat.insert(key);
        if (c.group == "round-trip" && c.name.find("default parameters") != std::string::npos)
            rt.insert(key);
    }
    for (const auto& e : Registry::instance().methods()) {
        if (!e.block || e.availability != Availability::available)
            continue;
        EXPECT_TRUE(rt.contains(std::string(e.info.key))) << e.info.key;
        if ((e.info.kind == MethodKind::codec || e.info.kind == MethodKind::filter) &&
            e.info.key != "store") {
            EXPECT_TRUE(kat.contains(std::string(e.info.key))) << e.info.key;
        }
    }
    for (const auto& e : Registry::instance().methods())
        if (e.info.kind == MethodKind::transform && e.availability == Availability::available) {
            EXPECT_TRUE(kat.contains(std::string(e.info.key))) << e.info.key; // pinned encoders (Section 2.8)
        }
}

TEST(Selftest, PlaintextIsStable) {
    const Bytes p = selftest_plaintext();
    ASSERT_EQ(p.size(), 4096u);
    // The vectors encode exactly these bytes; a change would orphan them.
    EXPECT_EQ(p, selftest_plaintext());
}
