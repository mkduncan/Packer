// How long a job still takes, by a clock that the test sets.
#include "core/work_meter.hpp"

#include <gtest/gtest.h>

using namespace packer;

namespace {

struct SetClock {
    double at = 0;
    void on(WorkMeter& m) {
        m.clock = [this] {
            return WorkMeter::Clock::time_point(
                std::chrono::duration_cast<WorkMeter::Clock::duration>(std::chrono::duration<double>(at)));
        };
    }
};

} // namespace

TEST(WorkMeter, SaysNothingWithoutATask) {
    WorkMeter m;
    EXPECT_FALSE(m.remaining());
    m.set_waiting(1000);
    EXPECT_FALSE(m.remaining());
    m.add(1000); // nobody knows how long either takes
    EXPECT_FALSE(m.remaining());
}

TEST(WorkMeter, CountsDownWhileATaskRuns) {
    WorkMeter m;
    SetClock c;
    c.on(m);
    m.reset(1);
    const auto t = m.add(100);
    m.run(t, 10, 5);
    EXPECT_DOUBLE_EQ(*m.remaining(), 15);
    c.at = 4;
    EXPECT_DOUBLE_EQ(*m.remaining(), 11);
    c.at = 20; // twice as long as expected: it goes on, and never stands at nothing
    EXPECT_DOUBLE_EQ(*m.remaining(), 7);
    m.run(t, 5, 0);
    EXPECT_DOUBLE_EQ(*m.remaining(), 5);
    c.at = 26;
    EXPECT_EQ(m.finish(t), 26);
    EXPECT_FALSE(m.finish(t));
    EXPECT_DOUBLE_EQ(*m.remaining(), 0);
}

TEST(WorkMeter, TasksShareTheThreadsAndTheLongestDecides) {
    WorkMeter m;
    SetClock c;
    c.on(m);
    m.reset(2);
    const auto a = m.add(100), b = m.add(100), d = m.add(100);
    m.run(a, 6, 0);
    m.run(b, 6, 0);
    m.run(d, 6, 0);
    EXPECT_DOUBLE_EQ(*m.remaining(), 9); // 18 seconds of work for two threads
    m.run(a, 30, 0);
    EXPECT_DOUBLE_EQ(*m.remaining(), 30);
}

TEST(WorkMeter, AStepOfManyThreadsIsWorkForAll) {
    WorkMeter m;
    SetClock c;
    c.on(m);
    m.reset(4);
    const auto a = m.add(100), b = m.add(100);
    m.run(a, {10, 40}, 0);
    EXPECT_DOUBLE_EQ(*m.remaining(), 10);
    m.run(b, {10, 40}, 0);
    EXPECT_DOUBLE_EQ(*m.remaining(), 20);
    c.at = 5;
    EXPECT_DOUBLE_EQ(*m.remaining(), 10); // both are half done, as far as anybody knows
}

TEST(WorkMeter, IdleThreadsStayIdle) {
    WorkMeter m;
    SetClock c;
    c.on(m);
    m.reset(4);
    const auto a = m.add(100);
    m.set_waiting(200);
    m.run(a, 60, 0); // one thread; for 200 bytes more there is no memory yet
    EXPECT_DOUBLE_EQ(*m.remaining(), 60);
    c.at = 45;
    // 15 + 120 seconds of work. In 45 seconds one thread was busy, and all four count for the first five.
    EXPECT_DOUBLE_EQ(*m.remaining(), 135 / ((45 + 5 * 4) / 50.0));
    m.measured(a, "whole-lzma2:9", 60, 60);
    m.finish(a);
    m.set_waiting(0);
    m.run(m.add(200), 100, 0);
    EXPECT_DOUBLE_EQ(*m.remaining(), 100);
}

TEST(WorkMeter, WaitingBytesTakeAsLongAsTheOthers) {
    WorkMeter m;
    SetClock c;
    c.on(m);
    m.reset(1);
    m.run(m.add(100), 10, 0);
    m.add(50);
    m.set_waiting(150);
    EXPECT_DOUBLE_EQ(*m.remaining(), 10 + 20);
}

TEST(WorkMeter, ChecksComeAfterAllTasks) {
    WorkMeter m;
    SetClock c;
    c.on(m);
    m.reset(2);
    const auto a = m.add(100), b = m.add(100);
    m.run(a, 4, 0);
    m.run(b, 10, 0);
    m.set_later(a, 2, 2);
    m.set_later(b, 6, 6);
    EXPECT_DOUBLE_EQ(*m.remaining(), 10 + 6);
    m.finish(a);
    m.finish(b);
    EXPECT_DOUBLE_EQ(*m.remaining(), 6);
}

TEST(WorkMeter, GoesByWhatWasMeasured) {
    WorkMeter m;
    SetClock c;
    c.on(m);
    m.reset(1);
    EXPECT_DOUBLE_EQ(m.expect("decode zstd:9", 2), 2);
    m.measured(0, "decode zstd:9", 1, 3);
    EXPECT_DOUBLE_EQ(m.expect("decode zstd:9", 2), 6);
    EXPECT_DOUBLE_EQ(m.expect("decode lz4:1", 2), 6) << "the only other of its group";
    EXPECT_DOUBLE_EQ(m.expect("pack zstd:9", 2), 2);
    m.measured(0, "decode lz4:1", 1, 1);
    EXPECT_DOUBLE_EQ(m.expect("decode zstd:9", 2), 6);
    EXPECT_DOUBLE_EQ(m.expect("decode brotli:4", 2), 4);
    m.measured(0, "whole-lzma2:9", 1, 3);
    EXPECT_DOUBLE_EQ(m.expect("whole-brotli:11", 2), 2) << "no group";
    // A task that waits goes by it too, and measurements outlast the tasks.
    m.reset(1);
    m.add(100, "decode zstd:9", 2);
    EXPECT_DOUBLE_EQ(*m.remaining(), 6);
}
