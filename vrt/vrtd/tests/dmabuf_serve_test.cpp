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

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

extern "C" {
#include "completion.h"
#include "config.h"
#include "device.h"
#include "dmabuf_registry.h"
#include "serve.h"
#include "signals.h"
#include "state.h"
}

namespace {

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

void expectObjectQuota(struct dmabuf_registry* registry, uint32_t limit)
{
    device target{};
    target.dmabuf_import_endpoint =
        dmabuf_import_endpoint_create(registry, "@mock");
    ASSERT_NE(target.dmabuf_import_endpoint, nullptr);
    int exportFd = memfd_create("reload_quota", MFD_CLOEXEC);
    ASSERT_GE(exportFd, 0);
    ASSERT_EQ(ftruncate(exportFd, 4096), 0);

    for (uint32_t i = 0; i < limit; i++) {
        int importedFd = fcntl(exportFd, F_DUPFD_CLOEXEC, 0);
        ASSERT_GE(importedFd, 0);
        dmabuf_registry_ticket ticket{};
        ASSERT_EQ(dmabuf_registry_register_start(
                      registry, &target, 1, getuid(), importedFd, 0, 4096,
                      &ticket),
                  VRTD_RET_OK);
    }
    int rejectedFd = fcntl(exportFd, F_DUPFD_CLOEXEC, 0);
    ASSERT_GE(rejectedFd, 0);
    dmabuf_registry_ticket rejectedTicket{};
    EXPECT_EQ(dmabuf_registry_register_start(
                  registry, &target, 1, getuid(), rejectedFd, 0, 4096,
                  &rejectedTicket),
              VRTD_RET_QUOTA_EXCEEDED);
    close(rejectedFd);

    dmabuf_registry_revoke_owner(registry, 1);
    close(exportFd);
    dmabuf_import_endpoint_put(target.dmabuf_import_endpoint);
}

TEST(DmabufReloadTest, AppliesReloadedQuotas)
{
    char path[] = "/tmp/vrtd-dmabuf-reload-XXXXXX";
    int fd = mkstemp(path);
    ASSERT_GE(fd, 0);
    const char initialConfig[] =
        "dmabuf-max-registrations-per-session = 4\n"
        "dmabuf-max-bytes-per-session = 16384\n";
    ASSERT_EQ(write(fd, initialConfig, sizeof(initialConfig) - 1),
              static_cast<ssize_t>(sizeof(initialConfig) - 1));
    close(fd);
    ASSERT_EQ(setenv("VRTD_CONFIG", path, 1), 0);

    vrtd state{};
    state.clients = client_ptr_array_init();
    ASSERT_EQ(config_load(&state.config), 0);
    dmabuf_registry_limits limits = {
        .max_session_registrations =
            state.config->dmabuf_max_session_registrations,
        .max_session_bytes = state.config->dmabuf_max_session_bytes,
        .max_user_registrations = state.config->dmabuf_max_user_registrations,
        .max_user_bytes = state.config->dmabuf_max_user_bytes,
    };
    state.dmabuf_registry = dmabuf_registry_create(nullptr, &limits);
    ASSERT_NE(state.dmabuf_registry, nullptr);

    fd = open(path, O_WRONLY | O_TRUNC | O_CLOEXEC);
    ASSERT_GE(fd, 0);
    const char reloadedConfig[] =
        "dmabuf-max-registrations-per-session = 2\n"
        "dmabuf-max-bytes-per-session = 4096\n";
    ASSERT_EQ(write(fd, reloadedConfig, sizeof(reloadedConfig) - 1),
              static_cast<ssize_t>(sizeof(reloadedConfig) - 1));
    close(fd);

    ASSERT_EQ(reload_config(&state), 0);
    expectObjectQuota(state.dmabuf_registry, 2);

    cleanup_dmabuf_registry(state.dmabuf_registry);
    cleanup_config(state.config);
    client_ptr_array_free(&state.clients);
    unsetenv("VRTD_CONFIG");
    unlink(path);
}

TEST(DmabufReloadTest, InvalidReloadPreservesActiveConfiguration)
{
    char path[] = "/tmp/vrtd-dmabuf-reload-XXXXXX";
    int fd = mkstemp(path);
    ASSERT_GE(fd, 0);
    const char initialConfig[] =
        "dmabuf-max-registrations-per-session = 3\n"
        "dmabuf-max-bytes-per-session = 8192\n";
    ASSERT_EQ(write(fd, initialConfig, sizeof(initialConfig) - 1),
              static_cast<ssize_t>(sizeof(initialConfig) - 1));
    close(fd);
    ASSERT_EQ(setenv("VRTD_CONFIG", path, 1), 0);

    vrtd state{};
    state.clients = client_ptr_array_init();
    ASSERT_EQ(config_load(&state.config), 0);
    config* activeConfig = state.config;
    dmabuf_registry_limits limits = {
        .max_session_registrations =
            state.config->dmabuf_max_session_registrations,
        .max_session_bytes = state.config->dmabuf_max_session_bytes,
        .max_user_registrations = state.config->dmabuf_max_user_registrations,
        .max_user_bytes = state.config->dmabuf_max_user_bytes,
    };
    state.dmabuf_registry = dmabuf_registry_create(nullptr, &limits);
    ASSERT_NE(state.dmabuf_registry, nullptr);

    fd = open(path, O_WRONLY | O_TRUNC | O_CLOEXEC);
    ASSERT_GE(fd, 0);
    const char invalidConfig[] =
        "dmabuf-max-registrations-per-session = 0\n";
    ASSERT_EQ(write(fd, invalidConfig, sizeof(invalidConfig) - 1),
              static_cast<ssize_t>(sizeof(invalidConfig) - 1));
    close(fd);

    EXPECT_EQ(reload_config(&state), -1);
    ASSERT_EQ(state.config, activeConfig);
    EXPECT_EQ(state.config->dmabuf_max_session_registrations, 3u);
    EXPECT_EQ(state.config->dmabuf_max_session_bytes, 8192u);
    expectObjectQuota(state.dmabuf_registry, 3);

    cleanup_dmabuf_registry(state.dmabuf_registry);
    cleanup_config(state.config);
    client_ptr_array_free(&state.clients);
    unsetenv("VRTD_CONFIG");
    unlink(path);
}

/* Completions normally land in microseconds, so this is generous against a
 * loaded machine while keeping a run that never gets one short enough to sit
 * through. */
constexpr uint64_t kCompletionWaitUsec = 500 * 1000;

struct ReceivedResponse {
    vrtd_resp_header header{};
    std::array<unsigned char, VRTD_MSG_MAX_SIZE> body{};
};

class DmabufProtocolTest : public ::testing::Test {
  protected:
    void SetUp() override {
        ASSERT_EQ(socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0,
                             sockets_), 0);
        state_.clients = client_ptr_array_init();
        state_.devices = device_ptr_array_init();
        state_.config = &config_;
        state_.dmabuf_registry = dmabuf_registry_create(nullptr, nullptr);
        ASSERT_NE(state_.dmabuf_registry, nullptr);
        state_.completions = completion_signal_create();
        ASSERT_NE(state_.completions, nullptr);
        dmabuf_registry_set_completion(state_.dmabuf_registry,
                                       state_.completions);

        device_ = static_cast<device*>(calloc(1, sizeof(*device_)));
        ASSERT_NE(device_, nullptr);
        device_->path = strdup("@mock");
        device_->buffers = buffer_ptr_array_init();
        device_->qdma = slash_qdma_open("@mock");
        ASSERT_NE(device_->qdma, nullptr);
        device_->dmabuf_registry = state_.dmabuf_registry;
        device_->dmabuf_import_endpoint = dmabuf_import_endpoint_create(
            state_.dmabuf_registry, "@mock");
        ASSERT_NE(device_->dmabuf_import_endpoint, nullptr);
        std::strncpy(device_->pci_info.bdf, "0000:03:00",
                     sizeof(device_->pci_info.bdf) - 1);
        ASSERT_EQ(device_ptr_array_push(&state_.devices, device_), 0);

        role_ = static_cast<role*>(calloc(1, sizeof(*role_)));
        ASSERT_NE(role_, nullptr);
        role_->name = strdup("dmabuf-test");
        role_->query = true;
        auto* policy = static_cast<device_policy*>(
            calloc(1, sizeof(device_policy)));
        ASSERT_NE(policy, nullptr);
        policy->bdf = strdup("any");
        policy->dmabuf = true;
        policy->raw_mem_access = true;
        ASSERT_EQ(device_policy_ptr_array_push_move(
                      &role_->device_policies, &policy), 0);

        client_ = static_cast<client*>(calloc(1, sizeof(*client_)));
        ASSERT_NE(client_, nullptr);
        client_->fd = sockets_[1];
        sockets_[1] = -1;
        client_->in_fd = -1;
        client_->uid = getuid();
        client_->conn_id = 17;
        client_->state = &state_;
        client_->role = role_;
        ASSERT_GE(sd_event_new(&event_), 0);
        ASSERT_GE(sd_event_add_io(event_, &client_->event_source, client_->fd,
                      EPOLLIN, on_client_io, client_), 0);
        ASSERT_GE(sd_event_add_io(event_, &state_.completion_source,
                      completion_signal_fd(state_.completions), EPOLLIN,
                      on_event_completion, &state_), 0);
        ASSERT_EQ(client_ptr_array_push_move(&state_.clients, &client_), 0);

        /* Never wait indefinitely for a reply the daemon failed to send. */
        timeval receiveTimeout = {.tv_sec = 5, .tv_usec = 0};
        ASSERT_EQ(setsockopt(sockets_[0], SOL_SOCKET, SO_RCVTIMEO,
                             &receiveTimeout, sizeof(receiveTimeout)), 0);

        exportFd_ = memfd_create("dmabuf_protocol", MFD_CLOEXEC);
        ASSERT_GE(exportFd_, 0);
        ASSERT_EQ(ftruncate(exportFd_, 8192), 0);
    }

    void TearDown() override {
        if (exportFd_ >= 0) close(exportFd_);
        client_ptr_array_free(&state_.clients);
        device_ptr_array_free(&state_.devices);
        cleanup_dmabuf_registry(state_.dmabuf_registry);
        sd_event_source_disable_unrefp(&state_.completion_source);
        cleanup_completion_signal(state_.completions);
        state_.completions = nullptr;
        sd_event_unref(event_);
        cleanup_role(role_);
        role_ = nullptr;
        if (sockets_[0] >= 0) close(sockets_[0]);
        if (sockets_[1] >= 0) close(sockets_[1]);
    }

    template <typename Body>
    ReceivedResponse requestFor(client* target, int peerFd, uint16_t opcode,
                                const Body& body, int fd = -1) {
        vrtd_req_header header = {
            .size = sizeof(body),
            .opcode = opcode,
            .seqno = ++seqno_,
        };
        iovec iov[] = {{.iov_base = &header, .iov_len = sizeof(header)},
                       {.iov_base = const_cast<Body*>(&body),
                        .iov_len = sizeof(body)}};
        alignas(cmsghdr) std::array<char, CMSG_SPACE(sizeof(int))> control{};
        msghdr msg = {.msg_iov = iov, .msg_iovlen = 2};
        if (fd >= 0) {
            msg.msg_control = control.data();
            msg.msg_controllen = control.size();
            cmsghdr* cmsg = CMSG_FIRSTHDR(&msg);
            cmsg->cmsg_level = SOL_SOCKET;
            cmsg->cmsg_type = SCM_RIGHTS;
            cmsg->cmsg_len = CMSG_LEN(sizeof(int));
            std::memcpy(CMSG_DATA(cmsg), &fd, sizeof(fd));
        }
        EXPECT_EQ(sendmsg(peerFd, &msg, 0),
                  static_cast<ssize_t>(sizeof(header) + sizeof(body)));
        EXPECT_EQ(on_client_io(target->event_source, target->fd, EPOLLIN,
                               target), 0);
        ReceivedResponse response;
        if (target->pending_dmabuf_op != CLIENT_DMABUF_NONE) {
            EXPECT_FALSE(target->have_response);
            if (!waitForCompletion(target)) {
                ADD_FAILURE() << "no completion woke the event loop";
                return response;
            }
            EXPECT_EQ(on_client_io(target->event_source, target->fd,
                                   EPOLLOUT, target), 0);
        }

        iovec responseIov[] = {
            {.iov_base = &response.header, .iov_len = sizeof(response.header)},
            {.iov_base = response.body.data(), .iov_len = response.body.size()},
        };
        msghdr responseMsg = {.msg_iov = responseIov, .msg_iovlen = 2};
        EXPECT_GT(recvmsg(peerFd, &responseMsg, 0), 0);
        EXPECT_EQ(response.header.seqno, header.seqno);
        return response;
    }

    /**
     * Run the event loop until the client's dma-buf operation is retired.
     *
     * Nothing else can retire it, so this only succeeds because the worker's
     * wakeup reached the loop.
     */
    [[nodiscard]] bool waitForCompletion(client* target) {
        uint64_t deadline = 0;
        if (sd_event_now(event_, CLOCK_MONOTONIC, &deadline) < 0)
            return false;
        deadline += kCompletionWaitUsec;
        while (target->pending_dmabuf_op != CLIENT_DMABUF_NONE) {
            uint64_t now = 0;
            if (sd_event_now(event_, CLOCK_MONOTONIC, &now) < 0)
                return false;
            if (now >= deadline)
                return false;
            if (sd_event_run(event_, deadline - now) < 0)
                return false;
        }
        return true;
    }

    template <typename Body>
    ReceivedResponse request(uint16_t opcode, const Body& body, int fd = -1) {
        return requestFor(state_.clients.d[0], sockets_[0], opcode, body, fd);
    }

    /** Registers the export and returns a transfer request that would work. */
    vrtd_req_dmabuf_transfer registeredTransfer() {
        vrtd_req_dmabuf_register registerBody = {
            .dev_number = 0,
            .length = 4096,
        };
        auto registered = request(
            VRTD_REQ_DMABUF_REGISTER, registerBody, exportFd_);
        EXPECT_EQ(registered.header.ret, VRTD_RET_OK);
        auto* response = reinterpret_cast<vrtd_resp_dmabuf_register*>(
            registered.body.data());
        return {
            .direction = VRTD_DMABUF_TRANSFER_C2H,
            .registration_token = response->registration_token,
            .length = 4096,
        };
    }

    vrtd state_{};
    config config_{};
    device* device_ = nullptr;
    client* client_ = nullptr;
    role* role_ = nullptr;
    sd_event* event_ = nullptr;
    int sockets_[2] = {-1, -1};
    int exportFd_ = -1;
    uint32_t seqno_ = 0;
};

TEST_F(DmabufProtocolTest, RegisterSurvivesExporterCloseAndUnregisters)
{
    vrtd_req_dmabuf_register requestBody = {
        .dev_number = 0,
        .offset = 1024,
        .length = 4096,
    };
    auto response = request(VRTD_REQ_DMABUF_REGISTER, requestBody, exportFd_);
    ASSERT_EQ(response.header.ret, VRTD_RET_OK);
    ASSERT_EQ(response.header.size, sizeof(vrtd_resp_dmabuf_register));
    auto* registration = reinterpret_cast<vrtd_resp_dmabuf_register*>(
        response.body.data());
    EXPECT_EQ(registration->length, 4096u);
    EXPECT_EQ(registration->exported_size, 8192u);
    EXPECT_EQ(registration->peer2peer, 1u);
    close(exportFd_);
    exportFd_ = -1;
    EXPECT_GE(state_.dmabuf_registry->slots[registration->registration_token.handle]
                  .buffer_fd, 0);

    vrtd_req_dmabuf_unregister unregisterBody = {
        .registration_token = registration->registration_token,
    };
    auto unregisterResponse = request(VRTD_REQ_DMABUF_UNREGISTER,
                                      unregisterBody);
    EXPECT_EQ(unregisterResponse.header.ret, VRTD_RET_OK);
    EXPECT_EQ(state_.dmabuf_registry->slots[registration->registration_token.handle]
                  .state, DMABUF_REGISTRATION_FREE);
}

TEST_F(DmabufProtocolTest, TransferCompletesC2hIntoRegisteredRange)
{
    std::array<unsigned char, 8192> fill;
    fill.fill(0xa5);
    ASSERT_EQ(pwrite(exportFd_, fill.data(), fill.size(), 0),
              static_cast<ssize_t>(fill.size()));
    vrtd_req_dmabuf_register registerBody = {
        .dev_number = 0,
        .offset = 1024,
        .length = 4096,
    };
    auto registered = request(
        VRTD_REQ_DMABUF_REGISTER, registerBody, exportFd_);
    ASSERT_EQ(registered.header.ret, VRTD_RET_OK);
    auto* registration = reinterpret_cast<vrtd_resp_dmabuf_register*>(
        registered.body.data());
    vrtd_req_dmabuf_transfer transferBody = {
        .direction = VRTD_DMABUF_TRANSFER_C2H,
        .registration_token = registration->registration_token,
        .offset = 256,
        .length = 512,
        .device_address = 0x4000,
        .request_cookie = 0x123456789abcdef0,
    };

    auto transferred = request(VRTD_REQ_DMABUF_TRANSFER, transferBody);
    ASSERT_EQ(transferred.header.ret, VRTD_RET_OK);
    ASSERT_EQ(transferred.header.size, sizeof(vrtd_resp_dmabuf_transfer));
    auto* completion = reinterpret_cast<vrtd_resp_dmabuf_transfer*>(
        transferred.body.data());
    EXPECT_EQ(completion->request_cookie, transferBody.request_cookie);
    EXPECT_EQ(completion->bytes_completed, transferBody.length);
    std::array<unsigned char, 514> result{};
    ASSERT_EQ(pread(exportFd_, result.data(), result.size(), 1279),
              static_cast<ssize_t>(result.size()));
    EXPECT_EQ(result.front(), 0xa5);
    EXPECT_TRUE(std::all_of(result.begin() + 1, result.end() - 1,
                            [](unsigned char byte) { return byte == 0; }));
    EXPECT_EQ(result.back(), 0xa5);

    vrtd_req_dmabuf_unregister unregisterBody = {
        .registration_token = registration->registration_token,
    };
    EXPECT_EQ(request(VRTD_REQ_DMABUF_UNREGISTER, unregisterBody).header.ret,
              VRTD_RET_OK);
}

TEST_F(DmabufProtocolTest, TransferRejectsMalformedRequests)
{
    vrtd_req_dmabuf_transfer transferBody = registeredTransfer();

    transferBody.flags = 1;
    EXPECT_EQ(request(VRTD_REQ_DMABUF_TRANSFER, transferBody).header.ret,
              VRTD_RET_INVALID_ARGUMENT);
    transferBody.flags = 0;
    transferBody.reserved = 1;
    EXPECT_EQ(request(VRTD_REQ_DMABUF_TRANSFER, transferBody).header.ret,
              VRTD_RET_INVALID_ARGUMENT);
    transferBody.reserved = 0;
    struct {
        vrtd_req_dmabuf_transfer request;
        uint64_t trailing;
    } oversized = {.request = transferBody};
    EXPECT_EQ(request(VRTD_REQ_DMABUF_TRANSFER, oversized).header.ret,
              VRTD_RET_BAD_REQUEST);
}

TEST_F(DmabufProtocolTest, TransferRejectsHostToCardDirection)
{
    vrtd_req_dmabuf_transfer transferBody = registeredTransfer();

    transferBody.direction = VRTD_DMABUF_TRANSFER_H2C;
    EXPECT_EQ(request(VRTD_REQ_DMABUF_TRANSFER, transferBody).header.ret,
              VRTD_RET_UNSUPPORTED);
}

TEST_F(DmabufProtocolTest, TransferRejectsAnInjectedDescriptor)
{
    vrtd_req_dmabuf_transfer transferBody = registeredTransfer();

    /* A transfer carries no descriptor, so one arriving with it is a request
     * the daemon never asked for rather than a spare it can ignore. */
    EXPECT_EQ(request(VRTD_REQ_DMABUF_TRANSFER, transferBody,
                      exportFd_).header.ret,
              VRTD_RET_BAD_REQUEST);
    EXPECT_EQ(request(VRTD_REQ_DMABUF_TRANSFER, transferBody).header.ret,
              VRTD_RET_OK);
}

TEST_F(DmabufProtocolTest, TransferRejectsAnotherConnectionsToken)
{
    vrtd_req_dmabuf_transfer transferBody = registeredTransfer();

    int secondSockets[2] = {-1, -1};
    ASSERT_EQ(socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0,
                         secondSockets), 0);
    auto* secondClient = static_cast<client*>(calloc(1, sizeof(client)));
    ASSERT_NE(secondClient, nullptr);
    secondClient->fd = secondSockets[1];
    secondClient->in_fd = -1;
    secondClient->uid = getuid();
    secondClient->conn_id = 18;
    secondClient->state = &state_;
    secondClient->role = role_;
    ASSERT_GE(sd_event_add_io(event_, &secondClient->event_source,
                              secondClient->fd, EPOLLIN, on_client_io,
                              secondClient), 0);
    ASSERT_EQ(client_ptr_array_push_move(
                  &state_.clients, &secondClient), 0);
    auto foreign = requestFor(
        state_.clients.d[1], secondSockets[0], VRTD_REQ_DMABUF_TRANSFER,
        transferBody);
    EXPECT_EQ(foreign.header.ret, VRTD_RET_STALE_REGISTRATION_TOKEN);
    close(secondSockets[0]);
}

TEST_F(DmabufProtocolTest, TransferAfterUnregisterReportsStaleToken)
{
    vrtd_req_dmabuf_transfer transferBody = registeredTransfer();

    vrtd_req_dmabuf_unregister unregisterBody = {
        .registration_token = transferBody.registration_token,
    };
    ASSERT_EQ(request(VRTD_REQ_DMABUF_UNREGISTER, unregisterBody).header.ret,
              VRTD_RET_OK);
    EXPECT_EQ(request(VRTD_REQ_DMABUF_TRANSFER, transferBody).header.ret,
              VRTD_RET_STALE_REGISTRATION_TOKEN);
}

TEST_F(DmabufProtocolTest, RejectsFlagsReservedAndMissingFd)
{
    vrtd_req_dmabuf_register requestBody = {
        .dev_number = 0,
        .length = 4096,
    };
    requestBody.flags = 1;
    auto response = request(VRTD_REQ_DMABUF_REGISTER, requestBody, exportFd_);
    EXPECT_EQ(response.header.ret, VRTD_RET_INVALID_ARGUMENT);

    requestBody.flags = 0;
    requestBody.reserved[0] = 1;
    response = request(VRTD_REQ_DMABUF_REGISTER, requestBody, exportFd_);
    EXPECT_EQ(response.header.ret, VRTD_RET_INVALID_ARGUMENT);

    requestBody.reserved[0] = 0;
    response = request(VRTD_REQ_DMABUF_REGISTER, requestBody);
    EXPECT_EQ(response.header.ret, VRTD_RET_BAD_REQUEST);
    EXPECT_EQ(state_.dmabuf_registry->slots[0].state,
              DMABUF_REGISTRATION_FREE);
}

TEST_F(DmabufProtocolTest, RejectedRegisterClosesReceivedFdAndKeepsSession)
{
    vrtd_req_dmabuf_register invalid = {
        .flags = 1,
        .dev_number = 0,
        .length = 4096,
    };
    /* the first rejection settles descriptors the daemon opens once per
     * process, such as the journal socket, so they are not counted below */
    ASSERT_EQ(request(VRTD_REQ_DMABUF_REGISTER, invalid, exportFd_).header.ret,
              VRTD_RET_INVALID_ARGUMENT);

    size_t before = openFdCount();
    ASSERT_GT(before, 0u);
    auto rejected = request(VRTD_REQ_DMABUF_REGISTER, invalid, exportFd_);
    EXPECT_EQ(rejected.header.ret, VRTD_RET_INVALID_ARGUMENT);
    EXPECT_EQ(openFdCount(), before);

    vrtd_req_dmabuf_register valid = {
        .dev_number = 0,
        .length = 4096,
    };
    auto registered = request(VRTD_REQ_DMABUF_REGISTER, valid, exportFd_);
    ASSERT_EQ(registered.header.ret, VRTD_RET_OK);
    auto* body = reinterpret_cast<vrtd_resp_dmabuf_register*>(
        registered.body.data());
    vrtd_req_dmabuf_unregister unregister = {
        .registration_token = body->registration_token,
    };
    EXPECT_EQ(request(VRTD_REQ_DMABUF_UNREGISTER, unregister).header.ret,
              VRTD_RET_OK);
}

TEST_F(DmabufProtocolTest, UnregisterRejectsInjectedFdWithoutRevoking)
{
    vrtd_req_dmabuf_register registerBody = {
        .dev_number = 0,
        .length = 4096,
    };
    auto registered = request(
        VRTD_REQ_DMABUF_REGISTER, registerBody, exportFd_);
    ASSERT_EQ(registered.header.ret, VRTD_RET_OK);
    auto* body = reinterpret_cast<vrtd_resp_dmabuf_register*>(
        registered.body.data());
    vrtd_req_dmabuf_unregister unregisterBody = {
        .registration_token = body->registration_token,
    };

    size_t before = openFdCount();
    auto rejected = request(
        VRTD_REQ_DMABUF_UNREGISTER, unregisterBody, exportFd_);
    EXPECT_EQ(rejected.header.ret, VRTD_RET_BAD_REQUEST);
    EXPECT_EQ(openFdCount(), before);

    auto accepted = request(VRTD_REQ_DMABUF_UNREGISTER, unregisterBody);
    EXPECT_EQ(accepted.header.ret, VRTD_RET_OK);
}

TEST_F(DmabufProtocolTest, StaleRegistrationTokenCannotAffectReusedHandle)
{
    vrtd_req_dmabuf_register registerBody = {
        .dev_number = 0,
        .length = 4096,
    };
    auto first = request(VRTD_REQ_DMABUF_REGISTER, registerBody, exportFd_);
    ASSERT_EQ(first.header.ret, VRTD_RET_OK);
    auto firstRegistration = *reinterpret_cast<vrtd_resp_dmabuf_register*>(
        first.body.data());
    vrtd_req_dmabuf_unregister firstUnregister = {
        .registration_token = firstRegistration.registration_token,
    };
    ASSERT_EQ(request(VRTD_REQ_DMABUF_UNREGISTER, firstUnregister).header.ret,
              VRTD_RET_OK);

    auto second = request(VRTD_REQ_DMABUF_REGISTER, registerBody, exportFd_);
    ASSERT_EQ(second.header.ret, VRTD_RET_OK);
    auto secondRegistration = *reinterpret_cast<vrtd_resp_dmabuf_register*>(
        second.body.data());
    EXPECT_EQ(secondRegistration.registration_token.handle,
              firstRegistration.registration_token.handle);
    EXPECT_NE(secondRegistration.registration_token.generation,
              firstRegistration.registration_token.generation);

    EXPECT_EQ(request(VRTD_REQ_DMABUF_UNREGISTER, firstUnregister).header.ret,
              VRTD_RET_STALE_REGISTRATION_TOKEN);
    vrtd_req_dmabuf_unregister secondUnregister = {
        .registration_token = secondRegistration.registration_token,
    };
    EXPECT_EQ(request(VRTD_REQ_DMABUF_UNREGISTER, secondUnregister).header.ret,
              VRTD_RET_OK);
}

TEST_F(DmabufProtocolTest, InvalidDescriptorDoesNotConsumeQuotaOrSession)
{
    int directoryFd = open("/tmp", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    ASSERT_GE(directoryFd, 0);
    vrtd_req_dmabuf_register registerBody = {
        .dev_number = 0,
        .length = 1,
    };
    auto rejected = request(
        VRTD_REQ_DMABUF_REGISTER, registerBody, directoryFd);
    close(directoryFd);
    EXPECT_EQ(rejected.header.ret, VRTD_RET_INVALID_ARGUMENT);

    registerBody.length = 4096;
    auto accepted = request(
        VRTD_REQ_DMABUF_REGISTER, registerBody, exportFd_);
    ASSERT_EQ(accepted.header.ret, VRTD_RET_OK);
    auto* body = reinterpret_cast<vrtd_resp_dmabuf_register*>(
        accepted.body.data());
    vrtd_req_dmabuf_unregister unregisterBody = {
        .registration_token = body->registration_token,
    };
    EXPECT_EQ(request(VRTD_REQ_DMABUF_UNREGISTER, unregisterBody).header.ret,
              VRTD_RET_OK);
}

TEST_F(DmabufProtocolTest, QuotaErrorIsTypedAndUnregisterReleasesCharge)
{
    ASSERT_EQ(dmabuf_registry_update_quotas(
                  state_.dmabuf_registry, 1, 8192,
                  VRTD_DMABUF_MAX_REGISTRATIONS, UINT64_MAX), 0);
    vrtd_req_dmabuf_register registerBody = {
        .dev_number = 0,
        .length = 4096,
    };
    auto first = request(VRTD_REQ_DMABUF_REGISTER, registerBody, exportFd_);
    ASSERT_EQ(first.header.ret, VRTD_RET_OK);
    auto firstRegistration = *reinterpret_cast<vrtd_resp_dmabuf_register*>(
        first.body.data());

    auto rejected = request(
        VRTD_REQ_DMABUF_REGISTER, registerBody, exportFd_);
    EXPECT_EQ(rejected.header.ret, VRTD_RET_QUOTA_EXCEEDED);
    EXPECT_EQ(rejected.header.size, 0u);

    vrtd_req_dmabuf_unregister unregisterBody = {
        .registration_token = firstRegistration.registration_token,
    };
    ASSERT_EQ(request(VRTD_REQ_DMABUF_UNREGISTER, unregisterBody).header.ret,
              VRTD_RET_OK);

    auto retry = request(VRTD_REQ_DMABUF_REGISTER, registerBody, exportFd_);
    ASSERT_EQ(retry.header.ret, VRTD_RET_OK);
    auto* retryRegistration = reinterpret_cast<vrtd_resp_dmabuf_register*>(
        retry.body.data());
    unregisterBody.registration_token = retryRegistration->registration_token;
    EXPECT_EQ(request(VRTD_REQ_DMABUF_UNREGISTER, unregisterBody).header.ret,
              VRTD_RET_OK);
}

TEST_F(DmabufProtocolTest, RegistrationTokenFollowsConnectionIdentity)
{
    vrtd_req_dmabuf_register registerBody = {
        .dev_number = 0,
        .length = 4096,
    };
    auto registered = request(
        VRTD_REQ_DMABUF_REGISTER, registerBody, exportFd_);
    ASSERT_EQ(registered.header.ret, VRTD_RET_OK);
    auto* registration = reinterpret_cast<vrtd_resp_dmabuf_register*>(
        registered.body.data());
    vrtd_req_dmabuf_unregister unregisterBody = {
        .registration_token = registration->registration_token,
    };

    state_.clients.d[0]->conn_id = 18;
    auto rejected = request(VRTD_REQ_DMABUF_UNREGISTER, unregisterBody);
    EXPECT_EQ(rejected.header.ret, VRTD_RET_STALE_REGISTRATION_TOKEN);
    EXPECT_EQ(rejected.header.size, 0u);

    state_.clients.d[0]->conn_id = 17;
    auto accepted = request(VRTD_REQ_DMABUF_UNREGISTER, unregisterBody);
    EXPECT_EQ(accepted.header.ret, VRTD_RET_OK);
}

TEST_F(DmabufProtocolTest, AnotherConnectionCannotUseRegistrationToken)
{
    int secondSockets[2] = {-1, -1};
    ASSERT_EQ(socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0,
                         secondSockets), 0);
    auto* secondClient = static_cast<client*>(calloc(1, sizeof(client)));
    ASSERT_NE(secondClient, nullptr);
    secondClient->fd = secondSockets[1];
    secondSockets[1] = -1;
    secondClient->in_fd = -1;
    secondClient->uid = getuid();
    secondClient->conn_id = 18;
    secondClient->state = &state_;
    secondClient->role = role_;
    ASSERT_GE(sd_event_add_io(event_, &secondClient->event_source,
                              secondClient->fd, EPOLLIN, on_client_io,
                              secondClient), 0);
    ASSERT_EQ(client_ptr_array_push_move(
                  &state_.clients, &secondClient), 0);

    vrtd_req_dmabuf_register registerBody = {
        .dev_number = 0,
        .length = 4096,
    };
    auto registered = request(
        VRTD_REQ_DMABUF_REGISTER, registerBody, exportFd_);
    ASSERT_EQ(registered.header.ret, VRTD_RET_OK);
    auto* registration = reinterpret_cast<vrtd_resp_dmabuf_register*>(
        registered.body.data());
    vrtd_req_dmabuf_unregister unregisterBody = {
        .registration_token = registration->registration_token,
    };

    auto rejected = requestFor(
        state_.clients.d[1], secondSockets[0], VRTD_REQ_DMABUF_UNREGISTER,
        unregisterBody);
    EXPECT_EQ(rejected.header.ret, VRTD_RET_STALE_REGISTRATION_TOKEN);
    auto accepted = request(VRTD_REQ_DMABUF_UNREGISTER, unregisterBody);
    EXPECT_EQ(accepted.header.ret, VRTD_RET_OK);

    close(secondSockets[0]);
}

/*
 * Once per opcode on purpose. The size check is written out in each handler,
 * and the dma-buf ones are the only handlers that reject a body longer than
 * the request rather than merely shorter, so nothing else would notice one of
 * them relaxing to match its neighbours.
 */
TEST_F(DmabufProtocolTest, RejectsOversizedRequestBodies)
{
    struct {
        vrtd_req_dmabuf_register request;
        uint64_t trailing;
    } oversizedRegister = {
        .request = {
            .dev_number = 0,
            .length = 4096,
        },
        .trailing = 1,
    };
    auto response = request(
        VRTD_REQ_DMABUF_REGISTER, oversizedRegister, exportFd_);
    EXPECT_EQ(response.header.ret, VRTD_RET_BAD_REQUEST);

    struct {
        vrtd_req_dmabuf_unregister request;
        uint64_t trailing;
    } oversizedUnregister = {
        .request = {
        },
        .trailing = 1,
    };
    response = request(VRTD_REQ_DMABUF_UNREGISTER, oversizedUnregister);
    EXPECT_EQ(response.header.ret, VRTD_RET_BAD_REQUEST);
}

TEST_F(DmabufProtocolTest, DmabufRegistrationRequiresRawMemAccess)
{
    role_->device_policies.d[0]->raw_mem_access = false;
    vrtd_req_dmabuf_register registerBody = {
        .dev_number = 0,
        .length = 4096,
    };
    EXPECT_EQ(request(
                  VRTD_REQ_DMABUF_REGISTER, registerBody, exportFd_).header.ret,
              VRTD_RET_AUTH_ERROR);
}

TEST_F(DmabufProtocolTest, ExistingCapabilitySurvivesRoleInvalidation)
{
    vrtd_req_dmabuf_register registerBody = {
        .dev_number = 0,
        .length = 4096,
    };
    auto registered = request(
        VRTD_REQ_DMABUF_REGISTER, registerBody, exportFd_);
    ASSERT_EQ(registered.header.ret, VRTD_RET_OK);
    auto* registration = reinterpret_cast<vrtd_resp_dmabuf_register*>(
        registered.body.data());

    role_->device_policies.d[0]->dmabuf = false;
    role_->device_policies.d[0]->raw_mem_access = false;
    EXPECT_EQ(request(
                  VRTD_REQ_DMABUF_REGISTER, registerBody, exportFd_).header.ret,
              VRTD_RET_AUTH_ERROR);

    vrtd_req_dmabuf_transfer transferBody = {
        .direction = VRTD_DMABUF_TRANSFER_C2H,
        .registration_token = registration->registration_token,
        .length = 4096,
    };
    EXPECT_EQ(request(VRTD_REQ_DMABUF_TRANSFER, transferBody).header.ret,
              VRTD_RET_OK);
}

TEST_F(DmabufProtocolTest, RejectsUnauthorizedRegister)
{
    role_->device_policies.d[0]->dmabuf = false;
    vrtd_req_dmabuf_register requestBody = {
        .dev_number = 0,
        .length = 4096,
    };
    auto response = request(VRTD_REQ_DMABUF_REGISTER, requestBody, exportFd_);
    EXPECT_EQ(response.header.ret, VRTD_RET_AUTH_ERROR);
    EXPECT_EQ(state_.dmabuf_registry->slots[0].state,
              DMABUF_REGISTRATION_FREE);
}

TEST_F(DmabufProtocolTest, UnavailableEndpointReturnsUnsupported)
{
    dmabuf_import_endpoint_put(device_->dmabuf_import_endpoint);
    device_->dmabuf_import_endpoint = nullptr;
    vrtd_req_dmabuf_register requestBody = {
        .dev_number = 0,
        .length = 4096,
    };

    auto response = request(VRTD_REQ_DMABUF_REGISTER, requestBody, exportFd_);
    EXPECT_EQ(response.header.ret, VRTD_RET_UNSUPPORTED);
    EXPECT_EQ(response.header.size, 0u);
    EXPECT_EQ(state_.clients.d[0]->pending_dmabuf_op, CLIENT_DMABUF_NONE);
}

TEST_F(DmabufProtocolTest, InvalidDeviceDoesNotBypassAuthorization)
{
    role_->device_policies.d[0]->dmabuf = false;
    vrtd_req_dmabuf_register requestBody = {
        .dev_number = UINT32_MAX,
        .length = 4096,
    };
    auto response = request(VRTD_REQ_DMABUF_REGISTER, requestBody, exportFd_);
    EXPECT_EQ(response.header.ret, VRTD_RET_AUTH_ERROR);
}

/*
 * The window summary is the only way to see how the loop spends its time, and
 * for most of its life it went to a log level the shipped unit discards, so
 * nothing could read it.  This pins the channel that replaced it.
 */
TEST_F(DmabufProtocolTest, WindowSummaryReachesTheServiceStatusLine)
{
    int notify = socket(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    ASSERT_GE(notify, 0);

    /* Abstract namespace, named per process so parallel test binaries do not
     * collide and nothing is left in the filesystem. */
    std::array<char, 64> name{};
    ASSERT_GT(std::snprintf(name.data(), name.size(), "vrtd-status-test-%d",
                            static_cast<int>(getpid())), 0);
    sockaddr_un address{};
    address.sun_family = AF_UNIX;
    std::strncpy(address.sun_path + 1, name.data(),
                 sizeof(address.sun_path) - 2);
    socklen_t addressLength = static_cast<socklen_t>(
        offsetof(sockaddr_un, sun_path) + 1 + std::strlen(name.data()));
    ASSERT_EQ(bind(notify, reinterpret_cast<sockaddr*>(&address),
                   addressLength), 0);

    std::array<char, 80> notifySocket{};
    ASSERT_GT(std::snprintf(notifySocket.data(), notifySocket.size(), "@%s",
                            name.data()), 0);
    ASSERT_EQ(setenv("NOTIFY_SOCKET", notifySocket.data(), 1), 0);

    vrtd_req_dmabuf_register registerBody = {
        .dev_number = 0,
        .length = 4096,
    };

    /* The first handler invocation only opens the window. */
    ASSERT_EQ(request(VRTD_REQ_DMABUF_REGISTER, registerBody,
                      exportFd_).header.ret, VRTD_RET_OK);

    /* The window is a wall-clock second and is not injectable, so wait it out
     * rather than reaching into the daemon to shorten it. */
    timespec pause = {.tv_sec = 1, .tv_nsec = 100 * 1000 * 1000};
    while (nanosleep(&pause, &pause) == -1 && errno == EINTR) {
    }

    ASSERT_EQ(request(VRTD_REQ_DMABUF_REGISTER, registerBody,
                      exportFd_).header.ret, VRTD_RET_OK);
    ASSERT_EQ(unsetenv("NOTIFY_SOCKET"), 0);

    std::array<char, 512> datagram{};
    ssize_t received = recv(notify, datagram.data(), datagram.size() - 1,
                            MSG_DONTWAIT);
    close(notify);
    ASSERT_GT(received, 0) << "no status update reached the notify socket";

    EXPECT_NE(std::strstr(datagram.data(), "STATUS=Async work over "), nullptr)
        << datagram.data();
    EXPECT_NE(std::strstr(datagram.data(), " visits, "), nullptr)
        << datagram.data();
    EXPECT_NE(std::strstr(datagram.data(), " completions, "), nullptr)
        << datagram.data();
}

TEST_F(DmabufProtocolTest, AuthorizedInvalidDeviceReturnsNoexist)
{
    vrtd_req_dmabuf_register requestBody = {
        .dev_number = UINT32_MAX,
        .length = 4096,
    };
    auto response = request(VRTD_REQ_DMABUF_REGISTER, requestBody, exportFd_);
    EXPECT_EQ(response.header.ret, VRTD_RET_NOEXIST);
}

TEST_F(DmabufProtocolTest, RejectsNonzeroRegistrationTokenReserved)
{
    vrtd_req_dmabuf_register requestBody = {
        .dev_number = 0,
        .length = 4096,
    };
    auto response = request(VRTD_REQ_DMABUF_REGISTER, requestBody, exportFd_);
    ASSERT_EQ(response.header.ret, VRTD_RET_OK);
    auto* registration = reinterpret_cast<vrtd_resp_dmabuf_register*>(
        response.body.data());
    vrtd_req_dmabuf_unregister unregisterBody = {
        .registration_token = registration->registration_token,
    };
    unregisterBody.registration_token.reserved = 1;
    auto unregisterResponse = request(
        VRTD_REQ_DMABUF_UNREGISTER, unregisterBody);
    EXPECT_EQ(unregisterResponse.header.ret, VRTD_RET_INVALID_ARGUMENT);
    EXPECT_EQ(state_.dmabuf_registry->slots[registration->registration_token.handle]
                  .state, DMABUF_REGISTRATION_IDLE);
}

TEST_F(DmabufProtocolTest, RegistrationAllocatesNoQpair)
{
    vrtd_req_dmabuf_register registerBody = {
        .dev_number = 0,
        .length = 4096,
    };
    auto registerResponse = request(
        VRTD_REQ_DMABUF_REGISTER, registerBody, exportFd_);
    ASSERT_EQ(registerResponse.header.ret, VRTD_RET_OK);
    auto* registration = reinterpret_cast<vrtd_resp_dmabuf_register*>(
        registerResponse.body.data());
    uint32_t handle = registration->registration_token.handle;
    EXPECT_EQ(registration->registration_token.reserved, 0u);
    EXPECT_GE(state_.dmabuf_registry->slots[handle].buffer_fd, 0);

    vrtd_req_dmabuf_unregister unregisterBody = {
        .registration_token = registration->registration_token,
    };
    auto unregisterResponse = request(
        VRTD_REQ_DMABUF_UNREGISTER, unregisterBody);
    EXPECT_EQ(unregisterResponse.header.ret, VRTD_RET_OK);
    EXPECT_EQ(state_.dmabuf_registry->slots[handle].state,
              DMABUF_REGISTRATION_FREE);
}

TEST_F(DmabufProtocolTest, DisconnectRevokesRegistration)
{
    vrtd_req_dmabuf_register requestBody = {
        .dev_number = 0,
        .length = 4096,
    };
    auto response = request(VRTD_REQ_DMABUF_REGISTER, requestBody, exportFd_);
    ASSERT_EQ(response.header.ret, VRTD_RET_OK);
    auto* registration = reinterpret_cast<vrtd_resp_dmabuf_register*>(
        response.body.data());
    uint32_t handle = registration->registration_token.handle;

    client_ptr_array_free(&state_.clients);
    state_.clients = client_ptr_array_init();
    EXPECT_EQ(state_.dmabuf_registry->slots[handle].state,
              DMABUF_REGISTRATION_CLOSING);
    for (int i = 0; i < 10000 &&
         state_.dmabuf_registry->slots[handle].state !=
             DMABUF_REGISTRATION_FREE; i++) {
        dmabuf_registry_revoke_owner(state_.dmabuf_registry, UINT64_MAX);
        sched_yield();
    }
    EXPECT_EQ(state_.dmabuf_registry->slots[handle].state,
              DMABUF_REGISTRATION_FREE);
}

}  // namespace
