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
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <functional>
#include <optional>
#include <string>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <thread>
#include <unistd.h>
#include <utility>
#include <vector>

#include <vrtd/dmabuf.hpp>
#include <vrtd/error.hpp>
#include <vrtd/session.hpp>

#include "test_helpers.hpp"

namespace {

/*
 * The daemon is replaced by the scripted peer in test_helpers.hpp, reached
 * over a listening socket because vrtd::Session connects by path.
 */

using CapturedRequest = ScriptedPeer::Request;

class DmabufRegistrationTest : public ::testing::Test {
  protected:
    void SetUp() override {
        std::strncpy(directory_, "/tmp/vrtd-dmabufpp-XXXXXX",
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

        dmabufFd_ = memfd_create("dmabufpp", MFD_CLOEXEC);
        ASSERT_GE(dmabufFd_, 0);
        ASSERT_EQ(ftruncate(dmabufFd_, 8192), 0);
    }

    void TearDown() override {
        if (dmabufFd_ >= 0) close(dmabufFd_);
        if (peer_ >= 0) close(peer_);
        if (listener_ >= 0) close(listener_);
        unlink(path_.c_str());
        rmdir(directory_);
    }

    vrtd::Session makeSession() {
        vrtd::Session session(path_.c_str());
        peer_ = accept4(listener_, nullptr, nullptr, SOCK_CLOEXEC);
        EXPECT_GE(peer_, 0);
        scriptedPeer_.bind(peer_);
        scriptedPeer_.anchorSeqno([&session]() {
            try {
                (void)session.getNumDevices();
            } catch (const vrtd::Error&) {
            }
        });
        return session;
    }

    void queueResponse(uint16_t ret, const void* body, size_t size) {
        scriptedPeer_.queueResponse(ret, body, size);
    }

    void queueError(uint16_t ret) { scriptedPeer_.queueError(ret); }

    void queueResponseWithSeqno(uint16_t ret, const void* body, size_t size,
                                uint32_t seqno) {
        scriptedPeer_.queueResponseWithSeqno(ret, body, size, seqno);
    }

    void queueDeviceInfo() {
        vrtd_resp_get_device_info body{};
        std::strncpy(body.info.name, "mock", sizeof(body.info.name) - 1);
        std::strncpy(body.info.pci.bdf, "0000:03:00",
                     sizeof(body.info.pci.bdf) - 1);
        queueResponse(VRTD_RET_OK, &body, sizeof(body));
    }

    void queueRegistration(uint32_t handle = 3, uint64_t generation = 9) {
        vrtd_resp_dmabuf_register body = {
            .registration_token = {.handle = handle, .generation = generation},
            .length = 4096,
            .exported_size = 8192,
            .peer2peer = 1,
            .transfer_hint = 2,
        };
        queueResponse(VRTD_RET_OK, &body, sizeof(body));
    }

    void queueUnregister() {
        vrtd_resp_dmabuf_unregister body = {.zero = 0};
        queueResponse(VRTD_RET_OK, &body, sizeof(body));
    }

    void queueTransfer(uint16_t ret, uint64_t cookie, uint64_t completed) {
        vrtd_resp_dmabuf_transfer body = {
            .request_cookie = cookie,
            .bytes_completed = completed,
        };
        queueResponse(ret, &body, sizeof(body));
    }

    CapturedRequest takeRequest() { return scriptedPeer_.takeRequest(); }

    std::vector<uint16_t> takeOpcodes() { return scriptedPeer_.takeOpcodes(); }

    vrtd::Device makeDevice(const vrtd::Session& session) {
        queueDeviceInfo();
        vrtd::Device device = session.getDevice(0);
        (void)takeRequest();
        return device;
    }

    vrtd::DmabufRegistration makeRegistration(const vrtd::Session& session,
                                              const vrtd::Device& device) {
        queueRegistration();
        vrtd::DmabufRegistration registration =
            session.registerDmabuf(device, dmabufFd_, 1024, 4096);
        (void)takeRequest();
        return registration;
    }

    static vrtd_ret codeOf(const std::function<void()>& call) {
        try {
            call();
        } catch (const vrtd::Error& error) {
            return error.getErrorCode();
        }
        return VRTD_RET_OK;
    }

    ScriptedPeer scriptedPeer_;
    char directory_[64] = {};
    std::string path_;
    int listener_ = -1;
    int peer_ = -1;
    int dmabufFd_ = -1;
};

TEST_F(DmabufRegistrationTest, RegisterReportsMetadataAndKeepsDescriptor)
{
    vrtd::Session session = makeSession();
    vrtd::Device device = makeDevice(session);

    queueRegistration();
    vrtd::DmabufRegistration registration =
        session.registerDmabuf(device, dmabufFd_, 1024, 4096);

    EXPECT_FALSE(registration.isReleased());
    EXPECT_EQ(registration.getDeviceNum(), 0u);
    EXPECT_EQ(registration.getLength(), 4096u);
    EXPECT_EQ(registration.getExportedSize(), 8192u);
    EXPECT_TRUE(registration.isPeerToPeer());
    EXPECT_EQ(registration.getTransferHint(), 2u);
    EXPECT_NE(fcntl(dmabufFd_, F_GETFD), -1);

    CapturedRequest captured = takeRequest();
    EXPECT_EQ(captured.header.opcode, VRTD_REQ_DMABUF_REGISTER);
    EXPECT_TRUE(captured.hasDescriptor());

    queueUnregister();
}

TEST_F(DmabufRegistrationTest, DestructorUnregisters)
{
    vrtd::Session session = makeSession();
    vrtd::Device device = makeDevice(session);

    {
        vrtd::DmabufRegistration registration =
            makeRegistration(session, device);
        queueUnregister();
    }

    CapturedRequest captured = takeRequest();
    ASSERT_EQ(captured.header.opcode, VRTD_REQ_DMABUF_UNREGISTER);
    auto* request =
        reinterpret_cast<vrtd_req_dmabuf_unregister*>(captured.body.data());
    EXPECT_EQ(request->registration_token.handle, 3u);
    EXPECT_EQ(request->registration_token.generation, 9u);
}

TEST_F(DmabufRegistrationTest, ExplicitUnregisterIsNotRepeatedByDestructor)
{
    vrtd::Session session = makeSession();
    vrtd::Device device = makeDevice(session);

    {
        vrtd::DmabufRegistration registration =
            makeRegistration(session, device);
        queueUnregister();
        registration.unregister();
        EXPECT_TRUE(registration.isReleased());
        registration.unregister();
    }

    EXPECT_EQ(takeOpcodes(),
              std::vector<uint16_t>{VRTD_REQ_DMABUF_UNREGISTER});
}

TEST_F(DmabufRegistrationTest, BusyUnregisterKeepsHandleArmed)
{
    vrtd::Session session = makeSession();
    vrtd::Device device = makeDevice(session);

    {
        vrtd::DmabufRegistration registration =
            makeRegistration(session, device);
        queueError(VRTD_RET_BUSY);
        EXPECT_EQ(codeOf([&] { registration.unregister(); }), VRTD_RET_BUSY);
        EXPECT_FALSE(registration.isReleased());

        queueUnregister();
        registration.unregister();
        EXPECT_TRUE(registration.isReleased());
    }

    EXPECT_EQ(takeOpcodes(),
              (std::vector<uint16_t>{VRTD_REQ_DMABUF_UNREGISTER,
                                     VRTD_REQ_DMABUF_UNREGISTER}));
}

TEST_F(DmabufRegistrationTest, StaleUnregisterReleasesHandle)
{
    vrtd::Session session = makeSession();
    vrtd::Device device = makeDevice(session);

    vrtd::DmabufRegistration registration = makeRegistration(session, device);
    queueError(VRTD_RET_STALE_REGISTRATION_TOKEN);
    EXPECT_EQ(codeOf([&] { registration.unregister(); }),
              VRTD_RET_STALE_REGISTRATION_TOKEN);
    EXPECT_TRUE(registration.isReleased());
}

TEST_F(DmabufRegistrationTest, MoveConstructTransfersOwnership)
{
    vrtd::Session session = makeSession();
    vrtd::Device device = makeDevice(session);

    {
        vrtd::DmabufRegistration source = makeRegistration(session, device);
        vrtd::DmabufRegistration moved(std::move(source));

        EXPECT_TRUE(source.isReleased());
        EXPECT_FALSE(moved.isReleased());
        EXPECT_EQ(moved.getLength(), 4096u);
        queueUnregister();
    }

    EXPECT_EQ(takeOpcodes(),
              std::vector<uint16_t>{VRTD_REQ_DMABUF_UNREGISTER});
}

TEST_F(DmabufRegistrationTest, MoveAssignReleasesPreviousRegistration)
{
    vrtd::Session session = makeSession();
    vrtd::Device device = makeDevice(session);

    {
        vrtd::DmabufRegistration target = makeRegistration(session, device);
        queueRegistration(5, 11);
        vrtd::DmabufRegistration source =
            session.registerDmabuf(device, dmabufFd_, 0, 4096);
        (void)takeRequest();

        queueUnregister();
        target = std::move(source);

        EXPECT_TRUE(source.isReleased());
        EXPECT_FALSE(target.isReleased());
        queueUnregister();
    }

    EXPECT_EQ(takeOpcodes(),
              (std::vector<uint16_t>{VRTD_REQ_DMABUF_UNREGISTER,
                                     VRTD_REQ_DMABUF_UNREGISTER}));
}

TEST_F(DmabufRegistrationTest, SelfMoveAssignKeepsRegistration)
{
    vrtd::Session session = makeSession();
    vrtd::Device device = makeDevice(session);

    vrtd::DmabufRegistration registration = makeRegistration(session, device);
    vrtd::DmabufRegistration& alias = registration;
    registration = std::move(alias);

    EXPECT_FALSE(registration.isReleased());
    EXPECT_EQ(registration.getLength(), 4096u);
    queueUnregister();
}

TEST_F(DmabufRegistrationTest, TransferReturnsCompletedBytes)
{
    vrtd::Session session = makeSession();
    vrtd::Device device = makeDevice(session);
    vrtd::DmabufRegistration registration = makeRegistration(session, device);

    queueTransfer(VRTD_RET_OK, 0xfeed, 4096);
    EXPECT_EQ(registration.transferC2H(0x1000, 0, 4096, 0xfeed), 4096u);

    CapturedRequest captured = takeRequest();
    ASSERT_EQ(captured.header.opcode, VRTD_REQ_DMABUF_TRANSFER);
    auto* request =
        reinterpret_cast<vrtd_req_dmabuf_transfer*>(captured.body.data());
    EXPECT_EQ(request->direction, VRTD_DMABUF_TRANSFER_C2H);
    EXPECT_EQ(request->device_address, 0x1000u);
    EXPECT_EQ(request->length, 4096u);
    EXPECT_EQ(request->registration_token.handle, 3u);

    queueUnregister();
}

TEST_F(DmabufRegistrationTest, FailedTransferCarriesByteCount)
{
    vrtd::Session session = makeSession();
    vrtd::Device device = makeDevice(session);
    vrtd::DmabufRegistration registration = makeRegistration(session, device);

    queueTransfer(VRTD_RET_TRANSFER_FAILED, 7, 2048);

    bool caught = false;
    try {
        (void)registration.transferC2H(0x1000, 0, 4096, 7);
    } catch (const vrtd::DmabufTransferError& error) {
        caught = true;
        EXPECT_EQ(error.getErrorCode(), VRTD_RET_TRANSFER_FAILED);
        EXPECT_EQ(error.getBytesCompleted(), 2048u);
    }
    EXPECT_TRUE(caught);

    (void)takeRequest();
    queueUnregister();
}

TEST_F(DmabufRegistrationTest, FailedTransferIsCatchableAsError)
{
    vrtd::Session session = makeSession();
    vrtd::Device device = makeDevice(session);
    vrtd::DmabufRegistration registration = makeRegistration(session, device);

    queueTransfer(VRTD_RET_TRANSFER_FAILED, 7, 0);
    EXPECT_EQ(codeOf([&] { (void)registration.transferC2H(0x1000, 0, 4096, 7); }),
              VRTD_RET_TRANSFER_FAILED);

    (void)takeRequest();
    queueUnregister();
}

TEST_F(DmabufRegistrationTest, TransferAfterUnregisterThrowsBadLibCall)
{
    vrtd::Session session = makeSession();
    vrtd::Device device = makeDevice(session);
    vrtd::DmabufRegistration registration = makeRegistration(session, device);

    queueUnregister();
    registration.unregister();

    EXPECT_EQ(codeOf([&] { (void)registration.transferC2H(0x1000, 0, 4096, 1); }),
              VRTD_RET_BAD_LIB_CALL);
    EXPECT_EQ(takeOpcodes(),
              std::vector<uint16_t>{VRTD_REQ_DMABUF_UNREGISTER});
}

TEST_F(DmabufRegistrationTest, TransferPropagatesWireErrors)
{
    vrtd::Session session = makeSession();
    vrtd::Device device = makeDevice(session);
    vrtd::DmabufRegistration registration = makeRegistration(session, device);

    const uint16_t codes[] = {
        VRTD_RET_BUSY, VRTD_RET_UNSUPPORTED, VRTD_RET_INVALID_ARGUMENT,
        VRTD_RET_STALE_REGISTRATION_TOKEN,
    };
    for (uint16_t code : codes) {
        queueError(code);
        EXPECT_EQ(codeOf([&] {
                      (void)registration.transferC2H(0x1000, 0, 4096, 1);
                  }),
                  code);
        (void)takeRequest();
    }

    queueUnregister();
}

TEST_F(DmabufRegistrationTest, RegisterPropagatesAuthError)
{
    vrtd::Session session = makeSession();
    vrtd::Device device = makeDevice(session);

    queueError(VRTD_RET_AUTH_ERROR);
    EXPECT_EQ(codeOf([&] {
                  (void)session.registerDmabuf(device, dmabufFd_, 0, 4096);
              }),
              VRTD_RET_AUTH_ERROR);
    EXPECT_NE(fcntl(dmabufFd_, F_GETFD), -1);
}

TEST_F(DmabufRegistrationTest, SessionDestroyedBeforeRegistrationIsSafe)
{
    std::optional<vrtd::DmabufRegistration> registration;
    {
        vrtd::Session session = makeSession();
        vrtd::Device device = makeDevice(session);
        registration = makeRegistration(session, device);
    }

    // The daemon revokes on disconnect, so releasing must not reach the wire.
    EXPECT_FALSE(registration->isReleased());
    EXPECT_EQ(codeOf([&] { registration->unregister(); }),
              VRTD_RET_BAD_LIB_CALL);
    EXPECT_TRUE(registration->isReleased());
    registration.reset();
    EXPECT_EQ(takeOpcodes(), std::vector<uint16_t>{});
}

TEST_F(DmabufRegistrationTest, SessionClosedBeforeRegistrationIsSafe)
{
    vrtd::Session session = makeSession();
    vrtd::Device device = makeDevice(session);
    vrtd::DmabufRegistration registration = makeRegistration(session, device);

    session.close();

    EXPECT_EQ(codeOf([&] { (void)registration.transferC2H(0x1000, 0, 4096, 1); }),
              VRTD_RET_BAD_LIB_CALL);
    EXPECT_EQ(codeOf([&] { registration.unregister(); }),
              VRTD_RET_BAD_LIB_CALL);
    EXPECT_TRUE(registration.isReleased());
    EXPECT_EQ(takeOpcodes(), std::vector<uint16_t>{});
}

TEST_F(DmabufRegistrationTest, RegistrationSurvivesSessionMove)
{
    vrtd::Session first = makeSession();
    vrtd::Device device = makeDevice(first);
    vrtd::DmabufRegistration registration = makeRegistration(first, device);

    vrtd::Session second(std::move(first));

    queueTransfer(VRTD_RET_OK, 1, 4096);
    EXPECT_EQ(registration.transferC2H(0x1000, 0, 4096, 1), 4096u);
    (void)takeRequest();

    queueUnregister();
}

TEST_F(DmabufRegistrationTest, RegisterOnClosedSessionSendsNothing)
{
    vrtd::Session session = makeSession();
    vrtd::Device device = makeDevice(session);
    session.close();

    EXPECT_EQ(codeOf([&] {
                  (void)session.registerDmabuf(device, dmabufFd_, 0, 4096);
              }),
              VRTD_RET_BAD_LIB_CALL);
    /* The descriptor is the caller's throughout, and a call that never
     * reached the wire must not have consumed it. */
    EXPECT_NE(fcntl(dmabufFd_, F_GETFD), -1);
    EXPECT_EQ(takeOpcodes(), std::vector<uint16_t>{});
}

/*
 * Releasing a registration is a request like any other, so it takes the
 * session lock and waits for whatever holds it. The lock is not recursive, so
 * the interesting case is a destructor running while another thread is mid
 * request: it has to queue behind that request rather than interleave with it,
 * which is what stops the two replies being handed to the wrong callers.
 */
TEST_F(DmabufRegistrationTest, ReleaseWaitsForAnotherThreadsRequest)
{
    vrtd::Session session = makeSession();
    vrtd::Device device = makeDevice(session);
    std::optional<vrtd::DmabufRegistration> registration(
        makeRegistration(session, device));

    uint32_t devices = 0;
    std::thread busy([&session, &devices]() {
        try {
            devices = session.getNumDevices();
        } catch (const vrtd::Error&) {
        }
    });
    /* Nothing has answered this one, so the lock stays held until it does. */
    CapturedRequest inFlight = scriptedPeer_.awaitRequest();
    ASSERT_EQ(inFlight.header.opcode, VRTD_REQ_GET_NUM_DEVICES);

    std::thread destroyer([&registration]() { registration.reset(); });

    vrtd_resp_get_num_devices body{.num_devices = 5};
    queueResponseWithSeqno(VRTD_RET_OK, &body, sizeof(body),
                           inFlight.header.seqno);
    queueUnregister();
    busy.join();
    destroyer.join();

    EXPECT_EQ(devices, 5u);
    EXPECT_FALSE(registration.has_value());
    EXPECT_EQ(takeOpcodes(),
              (std::vector<uint16_t>{VRTD_REQ_DMABUF_UNREGISTER}));
}

} // namespace
