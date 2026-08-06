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

#include <gtest/gtest.h>

#include <atomic>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <string>
#include <sys/socket.h>
#include <sys/un.h>
#include <thread>
#include <unistd.h>
#include <utility>
#include <vector>

#include <vrtd/error.hpp>
#include <vrtd/session.hpp>

namespace {

/*
 * A listening socket is enough to exercise session lifetime. The accepted peer
 * is closed immediately so every request fails fast instead of blocking in
 * recvmsg waiting for a daemon that does not exist.
 */
class SessionLifetimeTest : public ::testing::Test {
  protected:
    void SetUp() override {
        std::strncpy(directory_, "/tmp/vrtd-session-XXXXXX",
                     sizeof(directory_) - 1);
        ASSERT_NE(mkdtemp(directory_), nullptr);
        path_ = std::string(directory_) + "/socket";

        listener_ = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
        ASSERT_GE(listener_, 0);
        sockaddr_un address{};
        address.sun_family = AF_UNIX;
        std::strncpy(address.sun_path, path_.c_str(),
                     sizeof(address.sun_path) - 1);
        ASSERT_EQ(bind(listener_, reinterpret_cast<sockaddr*>(&address),
                       sizeof(address)), 0);
        ASSERT_EQ(listen(listener_, 16), 0);
    }

    void TearDown() override {
        if (listener_ >= 0) close(listener_);
        unlink(path_.c_str());
        rmdir(directory_);
    }

    vrtd::Session connect() { return vrtd::Session(path_.c_str()); }

    /* Drop the daemon side so pending and future requests fail immediately. */
    void dropPeer() {
        int peer = accept4(listener_, nullptr, nullptr, SOCK_CLOEXEC);
        ASSERT_GE(peer, 0);
        close(peer);
    }

    static vrtd_ret codeOf(const std::function<void()>& call) {
        try {
            call();
        } catch (const vrtd::Error& error) {
            return error.getErrorCode();
        }
        return VRTD_RET_OK;
    }

    char directory_[64] = {};
    std::string path_;
    int listener_ = -1;
};

TEST_F(SessionLifetimeTest, ConstructsOpen)
{
    vrtd::Session session = connect();
    EXPECT_FALSE(session.isClosed());
    EXPECT_TRUE(static_cast<bool>(session));
}

TEST_F(SessionLifetimeTest, CloseIsIdempotent)
{
    vrtd::Session session = connect();
    session.close();
    EXPECT_TRUE(session.isClosed());
    session.close();
    EXPECT_TRUE(session.isClosed());
    EXPECT_FALSE(static_cast<bool>(session));
}

TEST_F(SessionLifetimeTest, RequestAfterCloseThrowsBadLibCall)
{
    vrtd::Session session = connect();
    session.close();
    EXPECT_EQ(codeOf([&] { (void)session.getNumDevices(); }),
              VRTD_RET_BAD_LIB_CALL);
}

TEST_F(SessionLifetimeTest, RequestOnLostPeerReportsBadConn)
{
    vrtd::Session session = connect();
    dropPeer();
    EXPECT_EQ(codeOf([&] { (void)session.getNumDevices(); }),
              VRTD_RET_BAD_CONN);
    EXPECT_FALSE(session.isClosed());
}

TEST_F(SessionLifetimeTest, MoveConstructTransfersConnection)
{
    vrtd::Session source = connect();
    dropPeer();
    vrtd::Session moved(std::move(source));

    EXPECT_FALSE(moved.isClosed());
    EXPECT_EQ(codeOf([&] { (void)moved.getNumDevices(); }), VRTD_RET_BAD_CONN);
}

TEST_F(SessionLifetimeTest, MovedFromSessionIsClosed)
{
    vrtd::Session source = connect();
    vrtd::Session moved(std::move(source));

    EXPECT_TRUE(source.isClosed());
    EXPECT_EQ(codeOf([&] { (void)source.getNumDevices(); }),
              VRTD_RET_BAD_LIB_CALL);
}

TEST_F(SessionLifetimeTest, MoveAssignReplacesTarget)
{
    vrtd::Session target = connect();
    vrtd::Session source = connect();
    dropPeer();
    dropPeer();

    target = std::move(source);

    EXPECT_TRUE(source.isClosed());
    EXPECT_FALSE(target.isClosed());
    EXPECT_EQ(codeOf([&] { (void)target.getNumDevices(); }),
              VRTD_RET_BAD_CONN);
}

TEST_F(SessionLifetimeTest, SelfMoveAssignKeepsConnection)
{
    vrtd::Session session = connect();
    dropPeer();

    vrtd::Session& alias = session;
    session = std::move(alias);

    EXPECT_FALSE(session.isClosed());
    EXPECT_EQ(codeOf([&] { (void)session.getNumDevices(); }),
              VRTD_RET_BAD_CONN);
}

TEST_F(SessionLifetimeTest, ConcurrentCloseAndRequestsAreSafe)
{
    vrtd::Session session = connect();
    dropPeer();

    std::atomic<bool> start{false};
    std::vector<std::thread> workers;
    for (int i = 0; i < 8; i++) {
        workers.emplace_back([&] {
            while (!start.load(std::memory_order_acquire)) {
            }
            for (int j = 0; j < 200; j++) {
                vrtd_ret code = codeOf([&] { (void)session.getNumDevices(); });
                EXPECT_TRUE(code == VRTD_RET_BAD_CONN ||
                            code == VRTD_RET_BAD_LIB_CALL);
            }
        });
    }
    workers.emplace_back([&] {
        while (!start.load(std::memory_order_acquire)) {
        }
        session.close();
    });

    start.store(true, std::memory_order_release);
    for (std::thread& worker : workers) {
        worker.join();
    }

    EXPECT_TRUE(session.isClosed());
}

} // namespace
