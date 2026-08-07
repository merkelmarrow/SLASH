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

    void queueResponseWithSeqno(uint16_t ret, const void* body, size_t size,
                                uint32_t seqno) {
        peer_.queueResponseWithSeqno(ret, body, size, seqno);
    }

    void queueError(uint16_t ret) { peer_.queueError(ret); }

    uint32_t previousSeqno() const { return peer_.previousSeqno(); }
    uint32_t nextSeqno() const { return peer_.nextSeqno(); }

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

TEST_F(LibvrtdDmabufTest, TransferReportsCompletedBytes)
{
    vrtd_dmabuf_registration registration = registerOk();
    vrtd_resp_dmabuf_transfer body = {
        .request_cookie = 0xfeedu,
        .bytes_completed = 4096,
    };
    queueResponse(VRTD_RET_OK, &body, sizeof(body));

    uint64_t completed = 0;
    ASSERT_EQ(vrtd_dmabuf_transfer_c2h(client(), &registration, 0x1000, 0,
                                       4096, 0xfeedu, &completed),
              VRTD_RET_OK);
    EXPECT_EQ(completed, 4096u);

    CapturedRequest captured = takeRequest();
    ASSERT_EQ(captured.size, static_cast<ssize_t>(
                  sizeof(vrtd_req_header) +
                  sizeof(vrtd_req_dmabuf_transfer)));
    EXPECT_EQ(captured.header.opcode, VRTD_REQ_DMABUF_TRANSFER);
    EXPECT_EQ(captured.fd, -1);

    auto* request =
        reinterpret_cast<vrtd_req_dmabuf_transfer*>(captured.body.data());
    EXPECT_EQ(request->flags, 0u);
    EXPECT_EQ(request->direction, VRTD_DMABUF_TRANSFER_C2H);
    EXPECT_EQ(request->registration_token.handle, 3u);
    EXPECT_EQ(request->registration_token.generation, 9u);
    EXPECT_EQ(request->offset, 0u);
    EXPECT_EQ(request->length, 4096u);
    EXPECT_EQ(request->device_address, 0x1000u);
    EXPECT_EQ(request->request_cookie, 0xfeedu);
    EXPECT_EQ(request->reserved, 0u);
}

TEST_F(LibvrtdDmabufTest, TransferFailedReportsKnownBytes)
{
    vrtd_dmabuf_registration registration = registerOk();
    vrtd_resp_dmabuf_transfer body = {
        .request_cookie = 0xabcu,
        .bytes_completed = 2048,
    };
    queueResponse(VRTD_RET_TRANSFER_FAILED, &body, sizeof(body));

    uint64_t completed = 0;
    EXPECT_EQ(vrtd_dmabuf_transfer_c2h(client(), &registration, 0x1000, 0,
                                       4096, 0xabcu, &completed),
              VRTD_RET_TRANSFER_FAILED);
    EXPECT_EQ(completed, 2048u);
}

TEST_F(LibvrtdDmabufTest, TransferFailedWithZeroBytesIsReported)
{
    vrtd_dmabuf_registration registration = registerOk();
    vrtd_resp_dmabuf_transfer body = {.request_cookie = 1};
    queueResponse(VRTD_RET_TRANSFER_FAILED, &body, sizeof(body));

    uint64_t completed = 12345;
    EXPECT_EQ(vrtd_dmabuf_transfer_c2h(client(), &registration, 0x1000, 0,
                                       4096, 1, &completed),
              VRTD_RET_TRANSFER_FAILED);
    EXPECT_EQ(completed, 0u);
}

TEST_F(LibvrtdDmabufTest, TransferRejectsCookieMismatch)
{
    vrtd_dmabuf_registration registration = registerOk();
    vrtd_resp_dmabuf_transfer body = {
        .request_cookie = 0x1111u,
        .bytes_completed = 4096,
    };
    queueResponse(VRTD_RET_OK, &body, sizeof(body));

    uint64_t completed = 0;
    EXPECT_EQ(vrtd_dmabuf_transfer_c2h(client(), &registration, 0x1000, 0,
                                       4096, 0x2222u, &completed),
              VRTD_RET_BAD_CONN);
    EXPECT_EQ(completed, 0u);
}

TEST_F(LibvrtdDmabufTest, TransferRejectsShortSuccessfulCompletion)
{
    vrtd_dmabuf_registration registration = registerOk();
    vrtd_resp_dmabuf_transfer body = {
        .request_cookie = 5,
        .bytes_completed = 2048,
    };
    queueResponse(VRTD_RET_OK, &body, sizeof(body));

    uint64_t completed = 0;
    EXPECT_EQ(vrtd_dmabuf_transfer_c2h(client(), &registration, 0x1000, 0,
                                       4096, 5, &completed),
              VRTD_RET_BAD_CONN);
    EXPECT_EQ(completed, 0u);
}

TEST_F(LibvrtdDmabufTest, TransferRejectsOverlongCompletion)
{
    vrtd_dmabuf_registration registration = registerOk();
    vrtd_resp_dmabuf_transfer body = {
        .request_cookie = 5,
        .bytes_completed = 8192,
    };
    queueResponse(VRTD_RET_TRANSFER_FAILED, &body, sizeof(body));

    uint64_t completed = 0;
    EXPECT_EQ(vrtd_dmabuf_transfer_c2h(client(), &registration, 0x1000, 0,
                                       4096, 5, &completed),
              VRTD_RET_BAD_CONN);
    EXPECT_EQ(completed, 0u);
}

TEST_F(LibvrtdDmabufTest, TransferRejectsWrongResponseBodySize)
{
    vrtd_dmabuf_registration registration = registerOk();
    uint64_t truncated = 0;
    queueResponse(VRTD_RET_OK, &truncated, sizeof(truncated));

    uint64_t completed = 0;
    EXPECT_EQ(vrtd_dmabuf_transfer_c2h(client(), &registration, 0x1000, 0,
                                       4096, 5, &completed),
              VRTD_RET_BAD_CONN);
}

TEST_F(LibvrtdDmabufTest, TransferRejectsReplyToAnEarlierRequest)
{
    vrtd_dmabuf_registration registration = registerOk();
    vrtd_resp_dmabuf_transfer body = {
        .request_cookie = 5,
        .bytes_completed = 4096,
    };
    /* Numbered for the registration that has already been answered, which is
     * how a reply abandoned by an interrupted receive arrives. */
    queueResponseWithSeqno(VRTD_RET_OK, &body, sizeof(body),
                           previousSeqno());

    uint64_t completed = 0;
    EXPECT_EQ(vrtd_dmabuf_transfer_c2h(client(), &registration, 0x1000, 0,
                                       4096, 5, &completed),
              VRTD_RET_RESPONSE_MISMATCH);
    EXPECT_EQ(completed, 0u);

    /* The connection is a request behind, so it has to be out of use. Probed
     * with a bare send, which reports the shutdown without waiting for a
     * reply that would never come. */
    char probe = 0;
    errno = 0;
    EXPECT_EQ(send(client(), &probe, sizeof(probe), MSG_NOSIGNAL), -1);
    EXPECT_EQ(errno, EPIPE);
}

/*
 * The counter is 32 bits wide and wraps, so distinctness only holds if the
 * whole width is compared. A reply differing from its request in the high half
 * alone would pass a check narrowed to 16 bits and be handed over as the
 * answer.
 */
TEST_F(LibvrtdDmabufTest, TransferComparesTheWholeSequenceNumber)
{
    vrtd_dmabuf_registration registration = registerOk();
    vrtd_resp_dmabuf_transfer body = {
        .request_cookie = 5,
        .bytes_completed = 4096,
    };
    queueResponseWithSeqno(VRTD_RET_OK, &body, sizeof(body),
                           nextSeqno() ^ 0xffff0000u);

    uint64_t completed = 0;
    EXPECT_EQ(vrtd_dmabuf_transfer_c2h(client(), &registration, 0x1000, 0, 4096,
                                       5, &completed),
              VRTD_RET_RESPONSE_MISMATCH);
    EXPECT_EQ(completed, 0u);
}

TEST_F(LibvrtdDmabufTest, TransferRejectsUnexpectedDescriptorInResponse)
{
    vrtd_dmabuf_registration registration = registerOk();
    vrtd_resp_dmabuf_transfer body = {
        .request_cookie = 5,
        .bytes_completed = 4096,
    };
    queueResponse(VRTD_RET_OK, &body, sizeof(body), dmabufFd_);

    uint64_t completed = 0;
    EXPECT_EQ(vrtd_dmabuf_transfer_c2h(client(), &registration, 0x1000, 0,
                                       4096, 5, &completed),
              VRTD_RET_BAD_CONN);
    (void)takeRequest();
    expectNoDescriptorLeak();
}

TEST_F(LibvrtdDmabufTest, TransferPropagatesWireErrors)
{
    vrtd_dmabuf_registration registration = registerOk();
    const uint16_t codes[] = {
        VRTD_RET_BAD_REQUEST, VRTD_RET_INVALID_ARGUMENT, VRTD_RET_BUSY,
        VRTD_RET_UNSUPPORTED, VRTD_RET_STALE_REGISTRATION_TOKEN,
        VRTD_RET_INTERNAL_ERROR,
    };
    for (uint16_t code : codes) {
        queueError(code);
        uint64_t completed = 7;
        EXPECT_EQ(vrtd_dmabuf_transfer_c2h(client(), &registration, 0x1000, 0,
                                           4096, 5, &completed),
                  code);
        EXPECT_EQ(completed, 0u);
        (void)takeRequest();
    }
}

TEST_F(LibvrtdDmabufTest, TransferRejectsNullArgumentsWithoutSending)
{
    vrtd_dmabuf_registration registration = registerOk();
    uint64_t completed = 0;

    EXPECT_EQ(vrtd_dmabuf_transfer_c2h(client(), nullptr, 0x1000, 0, 4096, 5,
                                       &completed),
              VRTD_RET_BAD_LIB_CALL);
    EXPECT_EQ(vrtd_dmabuf_transfer_c2h(client(), &registration, 0x1000, 0,
                                       4096, 5, nullptr),
              VRTD_RET_BAD_LIB_CALL);
    expectNothingSent();
}

TEST_F(LibvrtdDmabufTest, TransferOnClosedPeerReportsBadConn)
{
    vrtd_dmabuf_registration registration = registerOk();
    close(sockets_[1]);
    sockets_[1] = -1;

    uint64_t completed = 0;
    EXPECT_EQ(vrtd_dmabuf_transfer_c2h(client(), &registration, 0x1000, 0,
                                       4096, 5, &completed),
              VRTD_RET_BAD_CONN);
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

/*
 * libvrtd takes no lock, so two threads on one connection have two requests
 * outstanding at once and either may be handed the other's reply. What keeps
 * that from becoming a wrong answer is that no two requests from this process
 * carry the same sequence number, so a crossed reply is refused instead of
 * returned. vrtd::Session is what serialises, and a C caller connects per
 * thread.
 */
TEST_F(LibvrtdDmabufTest, ConcurrentCallersNeverAcceptEachOthersReply)
{
    vrtd_dmabuf_registration registration = registerOk();
    std::atomic<int> wrongAnswers{0};

    auto transfer = [&](uint64_t cookie) {
        uint64_t completed = 0;
        vrtd_ret ret = vrtd_dmabuf_transfer_c2h(
            client(), &registration, 0x1000, 0, 4096, cookie, &completed);
        if (ret == VRTD_RET_OK && completed != cookie) wrongAnswers++;
    };
    std::thread first(transfer, 4096);
    std::thread second(transfer, 2048);

    /* Take both before answering either, so both really are in flight. */
    CapturedRequest a = peer_.awaitRequest();
    CapturedRequest b = peer_.awaitRequest();
    EXPECT_NE(a.header.seqno, b.header.seqno)
        << "concurrent callers reused a sequence number";
    for (const CapturedRequest* request : {&a, &b}) {
        vrtd_req_dmabuf_transfer sent{};
        std::memcpy(&sent, request->body.data(), sizeof(sent));
        /* Echo the cookie back as the byte count so a reply delivered to the
         * wrong caller is visible as one. */
        vrtd_resp_dmabuf_transfer body = {.request_cookie = sent.request_cookie,
                                          .bytes_completed =
                                              sent.request_cookie};
        peer_.sendReply(VRTD_RET_OK, &body, sizeof(body),
                        request->header.seqno);
    }
    first.join();
    second.join();

    EXPECT_EQ(wrongAnswers.load(), 0);
}

} // namespace
