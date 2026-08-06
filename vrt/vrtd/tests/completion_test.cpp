/**
 * The MIT License (MIT)
 * Copyright (c) 2026 Advanced Micro Devices, Inc. All rights reserved.
 *
 * Permission is hereby granted, free of charge, to any person obtaining a copy of this software
 * and associated documentation files (the "Software"), to deal in the Software without restriction,
 * including without limitation the rights to use, copy, modify, merge, publish, distribute,
 * sublicense, and/or sell copies of the Software, and to permit persons to whom the Software is
 * furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in all copies or
 * substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR IMPLIED, INCLUDING BUT
 * NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND
 * NONINFRINGEMENT. IN NO EVENT SHALL THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM,
 * DAMAGES OR OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
 * OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE SOFTWARE.
 */

/**
 * Driven against a real sd-event loop, because the ordering rule in
 * completion.h is about what the loop sees.
 */

#include <gtest/gtest.h>

#include <cstdint>
#include <thread>

#include <sys/epoll.h>
#include <systemd/sd-event.h>

extern "C" {
#include "completion.h"
}

namespace {

constexpr uint64_t kWakeTimeoutUsec = 10 * 1000 * 1000;

/** An event loop watching one completion signal, as the daemon runs it. */
class LoopFixture : public ::testing::Test {
   protected:
    struct completion_signal *completion_ = nullptr;
    sd_event                 *event_      = nullptr;
    sd_event_source          *source_     = nullptr;
    int                       wakeups_    = 0;

    void SetUp() override {
        completion_ = completion_signal_create();
        ASSERT_NE(completion_, nullptr);
        ASSERT_GE(sd_event_new(&event_), 0);
        ASSERT_GE(sd_event_add_io(event_, &source_,
                                  completion_signal_fd(completion_),
                                  EPOLLIN, onWake, this), 0);
    }

    void TearDown() override {
        sd_event_source_unref(source_);
        sd_event_unref(event_);
        cleanup_completion_signal(completion_);
    }

    /** Run the loop once. Returns false if it woke for nothing in the timeout. */
    bool runOnce(uint64_t timeout_usec = kWakeTimeoutUsec) {
        return sd_event_run(event_, timeout_usec) > 0;
    }

   private:
    static int onWake(sd_event_source *, int, uint32_t, void *userdata) {
        auto *self = static_cast<LoopFixture *>(userdata);
        /* Clear before inspecting, which is the order completion.h requires. */
        completion_signal_drain(self->completion_);
        self->wakeups_++;
        return 0;
    }
};

TEST_F(LoopFixture, RaiseFromAnotherThreadWakesTheLoop)
{
    std::thread worker([this] { completion_signal_raise(completion_); });

    EXPECT_TRUE(runOnce());
    EXPECT_EQ(wakeups_, 1);

    worker.join();
}

TEST_F(LoopFixture, AnUnraisedSignalDoesNotWakeTheLoop)
{
    EXPECT_FALSE(runOnce(0));
    EXPECT_EQ(wakeups_, 0);
}

TEST_F(LoopFixture, ManyRaisesCostOnePass)
{
    for (int i = 0; i < 64; i++)
        completion_signal_raise(completion_);

    EXPECT_TRUE(runOnce());
    EXPECT_EQ(wakeups_, 1);
    EXPECT_FALSE(runOnce(0));
}

TEST_F(LoopFixture, ARaiseDuringInspectionIsNotSwallowed)
{
    /* A raise landing after the drain but before the loop sleeps again. */
    completion_signal_raise(completion_);
    ASSERT_TRUE(runOnce());
    ASSERT_EQ(wakeups_, 1);

    completion_signal_drain(completion_);
    completion_signal_raise(completion_);

    EXPECT_TRUE(runOnce());
    EXPECT_EQ(wakeups_, 2);
}

TEST(CompletionSignalTest, AcceptsNoSignalEverywhere)
{
    EXPECT_EQ(completion_signal_fd(nullptr), -1);
    completion_signal_raise(nullptr);
    completion_signal_drain(nullptr);
    cleanup_completion_signal(nullptr);
}

TEST(CompletionSignalTest, DrainingAnUnraisedSignalDoesNotBlock)
{
    struct completion_signal *completion = completion_signal_create();
    ASSERT_NE(completion, nullptr);

    completion_signal_drain(completion);
    completion_signal_drain(completion);

    cleanup_completion_signal(completion);
}

TEST(CompletionSignalTest, CleanupHelperClearsThePointer)
{
    struct completion_signal *completion = completion_signal_create();
    ASSERT_NE(completion, nullptr);

    cleanup_completion_signalp(&completion);
    EXPECT_EQ(completion, nullptr);
}

}  // namespace
