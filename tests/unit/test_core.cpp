#include "core/build_info.hpp"
#include "core/checked.hpp"
#include "core/error.hpp"
#include "core/hash.hpp"
#include "core/notices.hpp"
#include "core/serialize.hpp"
#include "core/system_info.hpp"
#include "core/unicode.hpp"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <gtest/gtest.h>
#include <latch>
#include <limits>
#include <string_view>
#include <thread>
#include <vector>

#if defined(_WIN32)
#include <windows.h>
#endif

using namespace packer;
using namespace packer::unicode;

TEST(Serialize, VarintRoundTripAndMinimality) {
    const std::uint64_t values[] = {0,          1,
                                    127,        128,
                                    300,        16383,
                                    16384,      (1ull << 32) - 1,
                                    1ull << 32, std::numeric_limits<std::uint64_t>::max()};
    Writer w;
    for (auto v : values)
        w.varint(v);
    Reader r(w.data());
    for (auto v : values) {
        auto got = r.varint();
        ASSERT_TRUE(got.has_value());
        EXPECT_EQ(*got, v);
    }
    EXPECT_TRUE(r.at_end());
}

TEST(Serialize, RejectsNonMinimalOverflowAndTruncatedVarints) {
    const std::uint8_t non_minimal[] = {0x80, 0x00};
    EXPECT_FALSE(Reader(non_minimal).varint().has_value());
    const std::uint8_t overflow[] = {0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0x02};
    EXPECT_FALSE(Reader(overflow).varint().has_value());
    const std::uint8_t truncated[] = {0x80, 0x80};
    EXPECT_FALSE(Reader(truncated).varint().has_value());
    const std::uint8_t max[] = {0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0x01};
    auto v = Reader(max).varint();
    ASSERT_TRUE(v.has_value());
    EXPECT_EQ(*v, std::numeric_limits<std::uint64_t>::max());
}

TEST(Serialize, SignedZigZag) {
    const std::int64_t values[] = {0,
                                   -1,
                                   1,
                                   -64,
                                   64,
                                   std::numeric_limits<std::int64_t>::min(),
                                   std::numeric_limits<std::int64_t>::max()};
    Writer w;
    for (auto v : values)
        w.svarint(v);
    Reader r(w.data());
    for (auto v : values) {
        auto got = r.svarint();
        ASSERT_TRUE(got.has_value());
        EXPECT_EQ(*got, v);
    }
}

TEST(Serialize, BoundedLengthsAndFixedWidth) {
    Writer w;
    w.u16(0xBEEF);
    w.u32(0xDEADBEEF);
    w.u64(0x0123456789ABCDEFull);
    w.str("hello");
    Reader r(w.data());
    EXPECT_EQ(*r.u16(), 0xBEEF);
    EXPECT_EQ(*r.u32(), 0xDEADBEEFu);
    EXPECT_EQ(*r.u64(), 0x0123456789ABCDEFull);
    Reader limited(ByteSpan(w.data()).subspan(14));
    EXPECT_FALSE(limited.str(4).has_value()); // longer than the allowed maximum
    EXPECT_EQ(*r.str(5), "hello");
    EXPECT_TRUE(r.expect_end().has_value());
    // A length prefix pointing beyond the input is rejected.
    const std::uint8_t bad[] = {0x05, 'a', 'b'};
    EXPECT_FALSE(Reader(bad).bytes(100).has_value());
}

TEST(Checked, Arithmetic) {
    EXPECT_FALSE(checked_add(std::numeric_limits<std::uint64_t>::max(), 1).has_value());
    EXPECT_EQ(*checked_add(2, 3), 5u);
    EXPECT_FALSE(checked_mul(1ull << 33, 1ull << 33).has_value());
    EXPECT_TRUE(range_within(0, 10, 10));
    EXPECT_FALSE(range_within(1, 10, 10));
    EXPECT_FALSE(range_within(std::numeric_limits<std::uint64_t>::max(), 2, 10));
}

TEST(Hash, KnownVectors) {
    // BLAKE3 of the empty input (official test vector).
    EXPECT_EQ(to_hex(Blake3::hash({})), "af1349b9f5f9a1a6a0404dea36dcc9499bcb25c9adc112b7cc9a93cae41f3262");
    // XXH3-64 of the empty input with seed 0.
    EXPECT_EQ(xxh3_64({}), 0x2D06800538D394C2ull);
    const std::string abc = "abc";
    EXPECT_EQ(to_hex(Blake3::hash(as_bytes(abc))),
              "6437b3ac38465133ffb63b75273a8db548c558465d79db03fd359c6cd5bd9d85");
}

TEST(Hash, IncrementalMatchesOneShot) {
    Bytes data(100000);
    for (std::size_t i = 0; i < data.size(); ++i)
        data[i] = static_cast<std::uint8_t>(i * 131 + (i >> 7));
    Blake3 h;
    for (std::size_t off = 0; off < data.size(); off += 977)
        h.update(ByteSpan(data).subspan(off, std::min<std::size_t>(977, data.size() - off)));
    EXPECT_EQ(h.finalize(), Blake3::hash(data));
    Xxh3Stream x(42);
    x.update(ByteSpan(data).first(5000));
    x.update(ByteSpan(data).subspan(5000));
    EXPECT_EQ(x.digest(), xxh3_64(data, 42));
}

TEST(Unicode, Utf8Validation) {
    EXPECT_TRUE(is_valid_utf8("plain ascii"));
    EXPECT_TRUE(is_valid_utf8("\xC3\xA9\xE2\x82\xAC\xF0\x9F\x98\x80")); // e-acute, euro, emoji
    EXPECT_FALSE(is_valid_utf8("\xC0\xAF"));                            // overlong
    EXPECT_FALSE(is_valid_utf8("\xED\xA0\x80"));                        // encoded surrogate
    EXPECT_FALSE(is_valid_utf8("\xF4\x90\x80\x80"));                    // > U+10FFFF
    EXPECT_FALSE(is_valid_utf8("\xE2\x82"));                            // truncated
    EXPECT_TRUE(is_valid_wtf8("\xED\xA0\x80"));                         // lone surrogate is WTF-8
}

TEST(Unicode, WideRoundTripPreservesUnpairedSurrogates) {
    const std::wstring names[] = {L"simple", L"été", L"\U0001F600 face",
                                  std::wstring{L'a', static_cast<wchar_t>(0xD800), L'b'},
                                  std::wstring{static_cast<wchar_t>(0xDC00)}};
    for (const auto& w : names) {
        const std::string wtf8 = wide_to_wtf8(w);
        EXPECT_TRUE(is_valid_wtf8(wtf8));
        EXPECT_EQ(wtf8_to_wide(wtf8), w);
    }
    EXPECT_TRUE(has_unpaired_surrogate(names[3]));
    EXPECT_FALSE(has_unpaired_surrogate(names[2]));
}

TEST(Unicode, RawByteNamesRoundTrip) {
    const std::string raw = std::string("caf\xE9", 4) + std::string("\xFF\x00z", 3);
    const std::string escaped = bytes_to_escaped_wtf8(raw);
    EXPECT_TRUE(is_valid_wtf8(escaped));
    EXPECT_EQ(escaped_wtf8_to_bytes(escaped), raw);
    const std::string display = to_display_utf8(raw);
    EXPECT_TRUE(is_valid_utf8(display));
}

// Every library the engine links has a section with its
// license text; test-only libraries are not listed.
TEST(Notices, ListEveryLinkedLibraryWithItsLicenseText) {
    const std::string_view text = notices::third_party_notices();
    ASSERT_FALSE(text.empty());
    EXPECT_TRUE(text.starts_with("Third-party notices for "));
    const char* libraries[] = {"zstd",   "lz4",   "brotli",  "xz",     "libdeflate", "zlib",         "snappy",
                               "libbsc", "bzip2", "lzmasdk", "zpaq",   "brunsli",    "zopfli",       "lzfse",
                               "kanzi",  "flac",  "takx",    "blake3", "xxhash",     "nlohmann_json"};
    for (const char* name : libraries) {
        SCOPED_TRACE(name);
        const auto at = text.find(std::string("\n==== ") + name + " ");
        ASSERT_NE(at, std::string_view::npos);
        const auto next = text.find("\n==== ", at + 1);
        const std::string_view section =
            text.substr(at, next == std::string_view::npos ? std::string_view::npos : next - at);
        // Heading, homepage, purpose, blank line, then the license text.
        EXPECT_NE(section.find("\nUsed for: "), std::string_view::npos);
        EXPECT_GT(section.size(), 300u);
    }
    EXPECT_EQ(text.find("googletest"), std::string_view::npos);
    EXPECT_NE(text.find("Apache License"), std::string_view::npos); // libbsc
    EXPECT_NE(text.find("placed in the public domain by Igor Pavlov"), std::string_view::npos);
}

TEST(SystemInfo, DescribesTheHostAndThisProcess) {
    const auto s = sysinfo::system_info();
    EXPECT_FALSE(s.processor.empty());
    EXPECT_GE(s.logical_processors, 1u);
    EXPECT_GT(s.memory_bytes, 0u);
    EXPECT_FALSE(s.os.empty());
    EXPECT_GT(sysinfo::process_resident_bytes(), 0u);
    const double before = sysinfo::process_cpu_seconds();
    volatile std::uint64_t x = 0;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (sysinfo::process_cpu_seconds() <= before && std::chrono::steady_clock::now() < deadline) {
        for (std::uint64_t i = 0; i < 10'000'000; ++i)
            x = x + i;
    }
    EXPECT_GT(sysinfo::process_cpu_seconds(), before);
    EXPECT_GE(sysinfo::process_cpu_seconds() + 0.05, sysinfo::thread_cpu_seconds());
    EXPECT_GT(sysinfo::thread_cpu_seconds(), 0);
}

#if defined(__GLIBC__)
// glibc keeps the memory a thread has freed for that thread's next buffers. After
// the call, large buffers go back to the system.
TEST(SystemInfo, LargeBuffersAreReturned) {
    if (std::string_view(build_info::sanitizer).starts_with("address"))
        GTEST_SKIP() << "AddressSanitizer brings its own allocator, which keeps freed memory back";
    sysinfo::return_large_buffers();
    const std::uint64_t before = sysinfo::process_resident_bytes();
    std::latch freed(5), looked(1);
    std::vector<std::thread> threads;
    for (int i = 0; i < 4; ++i)
        threads.emplace_back([&] {
            std::vector<std::vector<char>> kept; // small ones that lie behind the large ones
            for (int round = 0; round < 3; ++round) {
                std::vector<std::vector<char>> buffers;
                for (int k = 0; k < 32; ++k)
                    buffers.emplace_back(std::size_t{1} << 20, 'x');
                kept.emplace_back(2000, 'x');
            }
            freed.count_down();
            looked.wait();
        });
    freed.arrive_and_wait();
    const std::uint64_t after = sysinfo::process_resident_bytes();
    looked.count_down();
    for (auto& t : threads)
        t.join();
    EXPECT_LT(after, before + (16u << 20)); // the threads had 128 MiB together
}
#endif

// The background-priority modes, and the processor features the
// dispatching libraries choose among.
TEST(SystemInfo, BackgroundPriorityModesAndProcessorFeatures) {
    const auto s = sysinfo::system_info();
#if defined(_M_X64) || defined(__x86_64__)
    // part of every x86-64 processor
    EXPECT_NE(std::find(s.cpu_features.begin(), s.cpu_features.end(), "SSE2"), s.cpu_features.end());
#endif
    ASSERT_TRUE(sysinfo::set_process_priority(sysinfo::Priority::background_jobs));
#if defined(_WIN32)
    const HANDLE self = GetCurrentProcess();
    EXPECT_EQ(GetPriorityClass(self), static_cast<DWORD>(BELOW_NORMAL_PRIORITY_CLASS));
    EXPECT_EQ(GetThreadPriority(GetCurrentThread()),
              THREAD_PRIORITY_HIGHEST); // the calling thread stays at 8
    std::thread([] { EXPECT_EQ(GetThreadPriority(GetCurrentThread()), THREAD_PRIORITY_NORMAL); }).join(); // 6
    ASSERT_TRUE(sysinfo::set_process_priority(sysinfo::Priority::normal));
    EXPECT_EQ(GetPriorityClass(self), static_cast<DWORD>(NORMAL_PRIORITY_CLASS));
    EXPECT_EQ(GetThreadPriority(GetCurrentThread()), THREAD_PRIORITY_NORMAL);
    ASSERT_TRUE(sysinfo::set_process_priority(sysinfo::Priority::background));
    ASSERT_TRUE(sysinfo::set_process_priority(sysinfo::Priority::background)); // already on is not an error
    // Background processing mode cannot be queried; entering it again reports that it is on.
    EXPECT_FALSE(SetPriorityClass(self, PROCESS_MODE_BACKGROUND_BEGIN));
    EXPECT_EQ(GetLastError(), static_cast<DWORD>(ERROR_PROCESS_MODE_ALREADY_BACKGROUND));
    ASSERT_TRUE(sysinfo::set_process_priority(sysinfo::Priority::normal));
    EXPECT_TRUE(SetPriorityClass(self, PROCESS_MODE_BACKGROUND_BEGIN)); // it was off again
    SetPriorityClass(self, PROCESS_MODE_BACKGROUND_END);
#endif
}

TEST(Error, CodeNames) {
    EXPECT_EQ(error_code_name(ErrorCode::corrupt), "corrupt");
    EXPECT_EQ(error_code_name(ErrorCode::verification_failed), "verification_failed");
}
