#include "registry/method_ids.hpp"
#include "registry/registry.hpp"

#include <gtest/gtest.h>
#include <set>

using namespace packer;

TEST(Registry, StoreIsAlwaysAvailable) {
    const auto& reg = Registry::instance();
    const auto* e = reg.find("store");
    ASSERT_NE(e, nullptr);
    EXPECT_EQ(e->availability, Availability::available);
    EXPECT_EQ(e->info.id, method_id::store);
    EXPECT_NE(reg.block_method(method_id::store), nullptr);
    EXPECT_TRUE(reg.can_decode(method_id::store, 1));
    EXPECT_FALSE(reg.can_decode(method_id::store, 2)); // newer method version than this decoder
    EXPECT_FALSE(reg.can_decode(method_id::store, 0));
}

TEST(Registry, IdentifiersAndKeysAreUnique) {
    std::set<std::uint16_t> ids;
    std::set<std::string_view> keys;
    for (const auto& e : Registry::instance().methods()) {
        EXPECT_TRUE(ids.insert(e.info.id).second) << "duplicate id " << e.info.id;
        EXPECT_TRUE(keys.insert(e.info.key).second) << "duplicate key " << e.info.key;
        EXPECT_FALSE(e.info.key.empty());
        if (e.availability == Availability::available) {
            EXPECT_TRUE(e.block != nullptr || e.transform != nullptr) << e.info.key;
            EXPECT_FALSE(e.info.license.empty()) << e.info.key;
        } else {
            EXPECT_FALSE(e.unavailable_reason.empty()) << e.info.key;
        }
    }
}

TEST(Registry, UnavailableMethodsAreReportedNotDecodable) {
    const auto& reg = Registry::instance();
    const auto* bz3 = reg.find("bzip3");
    ASSERT_NE(bz3, nullptr);
    EXPECT_EQ(bz3->availability, Availability::excluded_license);
    EXPECT_FALSE(reg.can_decode(method_id::bzip3_reserved, 1));
    EXPECT_EQ(reg.block_method(method_id::bzip3_reserved), nullptr);
    EXPECT_EQ(reg.find(std::uint16_t{0x7FFF}), nullptr);
}

TEST(Registry, CapabilityReportCoversIntegrityAndFormat) {
    const auto caps = Registry::instance().capabilities();
    bool blake = false, writer = false, reader = false, chunker = false, trainer = false;
    for (const auto& c : caps) {
        blake |= c.kind == CapabilityKind::integrity && c.name == "blake3-256";
        writer |= c.kind == CapabilityKind::archive_writer;
        reader |= c.kind == CapabilityKind::archive_reader;
        chunker |= c.kind == CapabilityKind::chunker && c.name == "fastcdc";
        trainer |= c.kind == CapabilityKind::dictionary_trainer && c.available;
    }
    EXPECT_TRUE(blake && writer && reader);
    EXPECT_TRUE(chunker);
    EXPECT_TRUE(trainer);
    // Exactly the codecs that read a raw dictionary say so (D-0035, D-0086).
    for (const auto& m : Registry::instance().methods())
        EXPECT_EQ(m.info.raw_dictionary,
                  m.info.key == "zstd" || m.info.key == "lz4" || m.info.key == "brotli")
            << m.info.key;
}

namespace {
constexpr std::string_view kChoices[] = {"fast", "normal", "best"};
constexpr ParamSpec kSpecs[] = {
    {.key = "level", .label = "Level", .help = "", .min = -5, .max = 22, .def = 3, .stored = true},
    {.key = "threads", .label = "Threads", .help = "", .min = 0, .max = 256, .def = 0, .stored = false},
    {.key = "mode",
     .label = "Mode",
     .help = "",
     .min = 0,
     .max = 2,
     .def = 1,
     .stored = true,
     .choices = kChoices},
};
MethodInfo test_info() {
    MethodInfo i;
    i.key = "test";
    i.params = kSpecs;
    return i;
}
} // namespace

TEST(Params, StoredParametersRoundTrip) {
    const MethodInfo info = test_info();
    ParamValues v = default_params(info);
    ASSERT_EQ(v.size(), 3u);
    v[0] = -5;
    v[1] = 12;
    v[2] = 2;
    const Bytes stored = serialize_params(info, v);
    auto parsed = parse_params(info, stored);
    ASSERT_TRUE(parsed.has_value()) << parsed.error().message;
    EXPECT_EQ((*parsed)[0], -5);
    EXPECT_EQ((*parsed)[1], 0) << "non-stored parameters take their defaults when decoding";
    EXPECT_EQ((*parsed)[2], 2);
    EXPECT_EQ(param_index(info, "mode"), std::optional<std::size_t>(2));
    EXPECT_FALSE(param_index(info, "nope").has_value());
}

TEST(Params, RejectsOutOfRangeAndMalformedStoredParameters) {
    const MethodInfo info = test_info();
    ParamValues v = default_params(info);
    v[0] = 23; // above max
    EXPECT_FALSE(parse_params(info, serialize_params(info, v)).has_value());
    const std::uint8_t unknown_index[] = {0x01, 0x07, 0x00};
    EXPECT_FALSE(parse_params(info, unknown_index).has_value());
    const std::uint8_t not_increasing[] = {0x02, 0x02, 0x00, 0x00, 0x00};
    EXPECT_FALSE(parse_params(info, not_increasing).has_value());
    const std::uint8_t trailing[] = {0x00, 0x00};
    EXPECT_FALSE(parse_params(info, trailing).has_value());
}
