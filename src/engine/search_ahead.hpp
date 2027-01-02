// The transforms of the next files, searched on other threads while the caller
// walks through the files one by one (D-0114).
#pragma once

#include "config/profile.hpp"
#include "engine/decompose.hpp"
#include "engine/optimizer.hpp"

#include <condition_variable>
#include <cstdint>
#include <filesystem>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <stop_token>
#include <string_view>
#include <thread>
#include <vector>

namespace packer::engine {

// Each thread takes a file of its own. What it finds waits until the caller
// arrives at that file, and there only saves work: the caller decides as it
// would without it, so the archive is the same with any number of threads.
// Two limits hold whatever the files are. What is found and not yet used and
// what the files in work take stay within `budget`, beside the file that the
// caller comes to next, which takes what it needs: a thread waits before it takes
// more. And the files in work may expand together to what the profile allows for
// one. A file above them is left to the caller, who searches it with all threads.
class SearchAhead {
public:
    struct File {
        const std::filesystem::path* path = nullptr;
        std::string_view name;
        std::uint64_t size = 0;
    };
    // `files` in the order of the calls of take(). `shares_parts` as in
    // DecompositionSink. Each file has until `deadline` seconds after its start, if not 0.
    SearchAhead(std::vector<File> files, const config::Profile& profile, const OptimizerConfig& guard,
                bool shares_parts, std::uint32_t deadline, unsigned threads, std::uint64_t budget,
                const std::stop_token& stop);
    SearchAhead(const SearchAhead&) = delete;
    SearchAhead& operator=(const SearchAhead&) = delete;
    ~SearchAhead();

    // What was found for file `i`, after waiting for a thread that is at work on
    // it. Null when the caller has to search it. What was found for the files
    // before it is not kept any longer.
    std::shared_ptr<Findings> take(std::size_t i);

private:
    struct Work {
        std::uint64_t held = 0;      // counted against the budget
        std::uint64_t least = 0;     // of it, while a thread is at work
        std::int64_t taken = 0;      // what the thread says that it takes
        std::uint64_t expansion = 0; // while a thread is at work on it
        bool done = false;
        std::shared_ptr<Findings> found;
    };
    struct Wake {
        SearchAhead* self;
        void operator()() const;
    };
    void work();
    bool worthwhile(const File& f) const;
    bool room_for(const File& f) const;
    std::uint64_t beside(std::size_t i) const;
    bool claim(std::size_t i, std::int64_t more, std::uint64_t least = 0);
    std::shared_ptr<Findings> search(std::size_t i, unsigned threads);

    std::vector<File> files_;
    const config::Profile& profile_;
    OptimizerConfig guard_;
    bool shares_parts_;
    std::uint32_t deadline_;
    unsigned thread_count_ = 0;
    std::uint64_t budget_;
    std::mutex m_;
    std::condition_variable cv_;
    std::size_t next_ = 0;             // the next file to start
    std::map<std::size_t, Work> work_; // files in work, and found and not yet used
    std::set<Digest256> searched_;     // the contents of the files that were started
    std::uint64_t left_ = 0;           // bytes of the files in work and of those not started
    std::uint64_t expansion_ = 0;
    std::size_t running_ = 0;
    std::stop_source stop_;
    std::vector<std::thread> threads_;
    std::optional<std::stop_callback<Wake>> on_stop_;
};

} // namespace packer::engine
