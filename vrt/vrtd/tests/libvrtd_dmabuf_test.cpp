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

#include <array>
#include <atomic>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>

#include <vrtd/vrtd.h>

#include "test_helpers.hpp"

namespace {

/*
 * These tests drive libvrtd against the scripted peer in test_helpers.hpp
 * rather than the daemon, over a socket pair standing in for a connection
 * vrtd_connect() would have made.
 */

size_t openFdCount()
{
    DIR* directory = opendir("/proc/self/fd");
    if (directory == nullptr)
        return 0;
    size_t count = 0;
    while (readdir(directory) != nullptr)
        count++;
    closedir(directory);
    return count;
}

using CapturedRequest = ScriptedPeer::Request;

class LibvrtdDmabufTest : public ::testing::Test {
  protected:
    void SetUp() override {
        ASSERT_EQ(socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0,
                             sockets_), 0);
        peer_.bind(sockets_[1]);
        dmabufFd_ = memfd_create("dmabuf_client", MFD_CLOEXEC);
        ASSERT_GE(dmabufFd_, 0);
        ASSERT_EQ(ftruncate(dmabufFd_, 8192), 0);
        peer_.anchorSeqno([this]() {
            uint32_t devices = 0;
            (void)vrtd_get_num_devices(client(), &devices);
        });
        baselineFds_ = openFdCount();
    }

    void TearDown() override {
        if (dmabufFd_ >= 0) close(dmabufFd_);
        if (sockets_[0] >= 0) close(sockets_[0]);
        if (sockets_[1] >= 0) close(sockets_[1]);
    }

    int client() const { return sockets_[0]; }
    int peer() const { return sockets_[1]; }

    void queueResponse(uint16_t ret, const void* body, size_t size,
                       int attachedFd = -1) {
        peer_.queueResponse(ret, body, size, attachedFd);
    }

    void queueError(uint16_t ret) { peer_.queueError(ret); }

    CapturedRequest takeRequest() { return peer_.takeRequest(); }

    void expectNothingSent() {
        CapturedRequest captured = takeRequest();
        EXPECT_EQ(captured.size, -1);
        EXPECT_EQ(captured.fd, -1);
    }

    bool dmabufStillOpen() const {
        return fcntl(dmabufFd_, F_GETFD) != -1;
    }

    void expectNoDescriptorLeak() const {
        EXPECT_EQ(openFdCount(), baselineFds_);
    }

    vrtd_dmabuf_registration registerOk() {
        vrtd_resp_dmabuf_register body = {
            .registration_token = {.handle = 3, .generation = 9},
            .length = 4096,
            .exported_size = 8192,
            .peer2peer = 1,
            .transfer_hint = 2,
        };
        queueResponse(VRTD_RET_OK, &body, sizeof(body));
        vrtd_dmabuf_registration registration{};
        EXPECT_EQ(vrtd_dmabuf_register(client(), 0, dmabufFd_, 1024, 4096,
                                       &registration),
                  VRTD_RET_OK);
        (void)takeRequest();
        return registration;
    }

    ScriptedPeer peer_;
    int sockets_[2] = {-1, -1};
    int dmabufFd_ = -1;
    size_t baselineFds_ = 0;
};

TEST_F(LibvrtdDmabufTest, RegisterParsesResponse)
{
    vrtd_resp_dmabuf_register body = {
        .registration_token = {.handle = 3, .generation = 9},
        .length = 4096,
        .exported_size = 8192,
        .peer2peer = 1,
        .transfer_hint = 2,
    };
    queueResponse(VRTD_RET_OK, &body, sizeof(body));

    vrtd_dmabuf_registration registration{};
    ASSERT_EQ(vrtd_dmabuf_register(client(), 7, dmabufFd_, 1024, 4096,
                                   &registration),
              VRTD_RET_OK);

    EXPECT_EQ(registration.token.handle, 3u);
    EXPECT_EQ(registration.token.generation, 9u);
    EXPECT_EQ(registration.token.reserved, 0u);
    EXPECT_EQ(registration.length, 4096u);
    EXPECT_EQ(registration.exported_size, 8192u);
    EXPECT_EQ(registration.peer2peer, 1u);
    EXPECT_EQ(registration.transfer_hint, 2u);
}

TEST_F(LibvrtdDmabufTest, RegisterSendsOneDescriptorAndExactBody)
{
    vrtd_resp_dmabuf_register body = {.length = 4096};
    queueResponse(VRTD_RET_OK, &body, sizeof(body));

    vrtd_dmabuf_registration registration{};
    ASSERT_EQ(vrtd_dmabuf_register(client(), 7, dmabufFd_, 1024, 4096,
                                   &registration),
              VRTD_RET_OK);

    CapturedRequest captured = takeRequest();
    ASSERT_EQ(captured.size, static_cast<ssize_t>(
                  sizeof(vrtd_req_header) +
                  sizeof(vrtd_req_dmabuf_register)));
    EXPECT_EQ(captured.header.opcode, VRTD_REQ_DMABUF_REGISTER);
    EXPECT_EQ(captured.header.size, sizeof(vrtd_req_dmabuf_register));
    ASSERT_GE(captured.fd, 0);
    EXPECT_NE(captured.fd, dmabufFd_);

    auto* request =
        reinterpret_cast<vrtd_req_dmabuf_register*>(captured.body.data());
    EXPECT_EQ(request->flags, 0u);
    EXPECT_EQ(request->dev_number, 7u);
    EXPECT_EQ(request->offset, 1024u);
    EXPECT_EQ(request->length, 4096u);
    EXPECT_EQ(request->reserved[0], 0u);
    EXPECT_EQ(request->reserved[1], 0u);

}

TEST_F(LibvrtdDmabufTest, RegisterKeepsCallerDescriptorOnSuccess)
{
    vrtd_resp_dmabuf_register body = {.length = 4096};
    queueResponse(VRTD_RET_OK, &body, sizeof(body));

    vrtd_dmabuf_registration registration{};
    ASSERT_EQ(vrtd_dmabuf_register(client(), 0, dmabufFd_, 0, 4096,
                                   &registration),
              VRTD_RET_OK);

    EXPECT_TRUE(dmabufStillOpen());
    (void)takeRequest();
    expectNoDescriptorLeak();
}

TEST_F(LibvrtdDmabufTest, RegisterKeepsCallerDescriptorOnWireError)
{
    queueError(VRTD_RET_AUTH_ERROR);

    vrtd_dmabuf_registration registration{};
    EXPECT_EQ(vrtd_dmabuf_register(client(), 0, dmabufFd_, 0, 4096,
                                   &registration),
              VRTD_RET_AUTH_ERROR);

    EXPECT_TRUE(dmabufStillOpen());
    (void)takeRequest();
    expectNoDescriptorLeak();
}

TEST_F(LibvrtdDmabufTest, RegisterKeepsCallerDescriptorOnTransportError)
{
    close(sockets_[1]);
    sockets_[1] = -1;

    vrtd_dmabuf_registration registration{};
    EXPECT_EQ(vrtd_dmabuf_register(client(), 0, dmabufFd_, 0, 4096,
                                   &registration),
              VRTD_RET_BAD_CONN);

    EXPECT_TRUE(dmabufStillOpen());
}

TEST_F(LibvrtdDmabufTest, RegisterZeroesOutputOnFailure)
{
    vrtd_dmabuf_registration registration = {
        .token = {.handle = 5, .reserved = 6, .generation = 7},
        .length = 8,
        .exported_size = 9,
        .peer2peer = 1,
        .transfer_hint = 1,
    };
    queueError(VRTD_RET_QUOTA_EXCEEDED);

    EXPECT_EQ(vrtd_dmabuf_register(client(), 0, dmabufFd_, 0, 4096,
                                   &registration),
              VRTD_RET_QUOTA_EXCEEDED);

    EXPECT_EQ(registration.token.handle, 0u);
    EXPECT_EQ(registration.token.reserved, 0u);
    EXPECT_EQ(registration.token.generation, 0u);
    EXPECT_EQ(registration.length, 0u);
    EXPECT_EQ(registration.exported_size, 0u);
    EXPECT_EQ(registration.peer2peer, 0u);
    EXPECT_EQ(registration.transfer_hint, 0u);
}

TEST_F(LibvrtdDmabufTest, RegisterRejectsNullOutputWithoutSending)
{
    EXPECT_EQ(vrtd_dmabuf_register(client(), 0, dmabufFd_, 0, 4096, nullptr),
              VRTD_RET_BAD_LIB_CALL);
    expectNothingSent();
    EXPECT_TRUE(dmabufStillOpen());
}

TEST_F(LibvrtdDmabufTest, RegisterRejectsNegativeDescriptorWithoutSending)
{
    vrtd_dmabuf_registration registration{};
    EXPECT_EQ(vrtd_dmabuf_register(client(), 0, -1, 0, 4096, &registration),
              VRTD_RET_BAD_LIB_CALL);
    expectNothingSent();
}

TEST_F(LibvrtdDmabufTest, RegisterRejectsClosedDescriptorWithoutSending)
{
    int closedFd = memfd_create("closed", MFD_CLOEXEC);
    ASSERT_GE(closedFd, 0);
    ASSERT_EQ(close(closedFd), 0);

    vrtd_dmabuf_registration registration{};
    EXPECT_EQ(vrtd_dmabuf_register(client(), 0, closedFd, 0, 4096,
                                   &registration),
              VRTD_RET_BAD_LIB_CALL);
    expectNothingSent();
}

TEST_F(LibvrtdDmabufTest, RegisterPropagatesWireErrors)
{
    const uint16_t codes[] = {
        VRTD_RET_BAD_REQUEST,   VRTD_RET_INVALID_ARGUMENT,
        VRTD_RET_NOEXIST,       VRTD_RET_INTERNAL_ERROR,
        VRTD_RET_AUTH_ERROR,    VRTD_RET_BUSY,
        VRTD_RET_UNSUPPORTED,   VRTD_RET_STALE_REGISTRATION_TOKEN,
        VRTD_RET_QUOTA_EXCEEDED,
    };
    for (uint16_t code : codes) {
        queueError(code);
        vrtd_dmabuf_registration registration{};
        EXPECT_EQ(vrtd_dmabuf_register(client(), 0, dmabufFd_, 0, 4096,
                                       &registration),
                  code);
        (void)takeRequest();
    }
    expectNoDescriptorLeak();
}

TEST_F(LibvrtdDmabufTest, RegisterRejectsUnexpectedDescriptorInResponse)
{
    vrtd_resp_dmabuf_register body = {.length = 4096};
    queueResponse(VRTD_RET_OK, &body, sizeof(body), dmabufFd_);

    vrtd_dmabuf_registration registration{};
    EXPECT_EQ(vrtd_dmabuf_register(client(), 0, dmabufFd_, 0, 4096,
                                   &registration),
              VRTD_RET_BAD_CONN);

    (void)takeRequest();
    expectNoDescriptorLeak();
}

TEST_F(LibvrtdDmabufTest, RegisterRejectsShortResponseBody)
{
    /* A body shorter than the opcode declares would leave the tail of the
     * caller's structure carrying whatever the previous call left there. */
    struct Truncated {
        vrtd_dmabuf_registration_token registration_token;
        uint64_t length;
    } __attribute__((packed));
    static_assert(sizeof(Truncated) < sizeof(vrtd_resp_dmabuf_register));
    Truncated truncated = {
        .registration_token = {.handle = 3, .generation = 9},
        .length = 4096,
    };
    queueResponse(VRTD_RET_OK, &truncated, sizeof(truncated));

    vrtd_dmabuf_registration registration{};
    EXPECT_EQ(vrtd_dmabuf_register(client(), 0, dmabufFd_, 0, 4096,
                                   &registration),
              VRTD_RET_BAD_CONN);

    EXPECT_EQ(registration.token.handle, 0u);
    EXPECT_EQ(registration.token.generation, 0u);
    EXPECT_EQ(registration.length, 0u);
    EXPECT_EQ(registration.exported_size, 0u);
    EXPECT_EQ(registration.peer2peer, 0u);
    EXPECT_EQ(registration.transfer_hint, 0u);
}

TEST_F(LibvrtdDmabufTest, UnregisterSendsToken)
{
    vrtd_dmabuf_registration registration = registerOk();
    vrtd_resp_dmabuf_unregister body = {.zero = 0};
    queueResponse(VRTD_RET_OK, &body, sizeof(body));

    ASSERT_EQ(vrtd_dmabuf_unregister(client(), &registration), VRTD_RET_OK);

    CapturedRequest captured = takeRequest();
    ASSERT_EQ(captured.size, static_cast<ssize_t>(
                  sizeof(vrtd_req_header) +
                  sizeof(vrtd_req_dmabuf_unregister)));
    EXPECT_EQ(captured.header.opcode, VRTD_REQ_DMABUF_UNREGISTER);
    EXPECT_EQ(captured.fd, -1);

    auto* request =
        reinterpret_cast<vrtd_req_dmabuf_unregister*>(captured.body.data());
    EXPECT_EQ(request->flags, 0u);
    EXPECT_EQ(request->registration_token.handle, 3u);
    EXPECT_EQ(request->registration_token.generation, 9u);
    EXPECT_EQ(request->reserved[0], 0u);
    EXPECT_EQ(request->reserved[1], 0u);
    EXPECT_EQ(request->reserved[2], 0u);
}

TEST_F(LibvrtdDmabufTest, UnregisterPropagatesStaleToken)
{
    vrtd_dmabuf_registration registration = registerOk();
    queueError(VRTD_RET_STALE_REGISTRATION_TOKEN);

    EXPECT_EQ(vrtd_dmabuf_unregister(client(), &registration),
              VRTD_RET_STALE_REGISTRATION_TOKEN);
}

TEST_F(LibvrtdDmabufTest, UnregisterRejectsNullWithoutSending)
{
    EXPECT_EQ(vrtd_dmabuf_unregister(client(), nullptr),
              VRTD_RET_BAD_LIB_CALL);
    expectNothingSent();
}

} // namespace
