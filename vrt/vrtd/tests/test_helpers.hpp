/**
 * The MIT License (MIT)
 * Copyright (c) 2025-2026 Advanced Micro Devices, Inc. All rights reserved.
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
#ifndef VRTD_TEST_HELPERS_HPP
#define VRTD_TEST_HELPERS_HPP

#include <gtest/gtest.h>

#include <vrtd/wire.h>

#include <array>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <optional>
#include <string>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>
#include <utility>
#include <vector>

class ScopedEnv {
   public:
    explicit ScopedEnv(const char* name, std::optional<std::string> value = std::nullopt)
        : name_(name) {
        const char* prev = std::getenv(name);
        if (prev) {
            oldValue_ = prev;
        }
        if (value) {
            setenv(name, value->c_str(), 1);
        } else {
            unsetenv(name);
        }
    }

    ~ScopedEnv() {
        if (oldValue_) {
            setenv(name_.c_str(), oldValue_->c_str(), 1);
        } else {
            unsetenv(name_.c_str());
        }
    }

    ScopedEnv(const ScopedEnv&) = delete;
    ScopedEnv& operator=(const ScopedEnv&) = delete;

   private:
    std::string name_;
    std::optional<std::string> oldValue_;
};

inline std::filesystem::path makeTempDir(const std::string& prefix) {
    std::string tmpl = (std::filesystem::temp_directory_path() / (prefix + "-XXXXXX")).string();
    char* result = mkdtemp(tmpl.data());
    if (!result) {
        throw std::runtime_error("Failed to create temp directory");
    }
    return result;
}

inline std::string writeTempFile(const std::filesystem::path& dir, const std::string& name,
                                 const std::string& content) {
    auto path = dir / name;
    std::filesystem::create_directories(path.parent_path());
    std::ofstream ofs(path);
    if (!ofs) {
        throw std::runtime_error("Failed to create temp file: " + path.string());
    }
    ofs << content;
    ofs.close();
    return path.string();
}

/**
 * The daemon, replaced by a peer that the test scripts.
 *
 * Replies are queued before the call they answer, which keeps the exchanges
 * deterministic without threads but means the peer cannot read the sequence
 * number off the request first, as a daemon does. anchorSeqno() serves one
 * exchange to learn where libvrtd's numbering has reached, and the peer
 * follows it from there. Every call that reaches the wire needs a queued
 * reply, including a release performed by a destructor, otherwise it blocks.
 *
 * The peer end of the socket is owned by the caller, so a test is free to
 * close it mid-exchange to see what the client does.
 */
class ScriptedPeer {
   public:
    /** One request as the peer received it, owning any descriptor it carried. */
    class Request {
       public:
        vrtd_req_header header{};
        std::array<unsigned char, VRTD_MSG_MAX_SIZE> body{};
        ssize_t size = -1;
        int fd = -1;

        Request() = default;
        ~Request() { close(); }
        Request(Request&& other) noexcept { *this = std::move(other); }
        Request& operator=(Request&& other) noexcept {
            if (this != &other) {
                close();
                header = other.header;
                body = other.body;
                size = other.size;
                fd = std::exchange(other.fd, -1);
            }
            return *this;
        }
        Request(const Request&) = delete;
        Request& operator=(const Request&) = delete;

        /** Whether a whole request header arrived, rather than nothing. */
        bool arrived() const {
            return size >= static_cast<ssize_t>(sizeof(vrtd_req_header));
        }

        bool hasDescriptor() const { return fd >= 0; }

       private:
        void close() {
            if (fd >= 0) ::close(fd);
            fd = -1;
        }
    };

    explicit ScriptedPeer(int fd = -1) : fd_(fd) {}

    void bind(int fd) { fd_ = fd; }
    int fd() const { return fd_; }

    /**
     * Serves the one exchange @p call provokes, then numbers every later reply
     * from what that request carried. @p call must ask for the device count,
     * which is the cheapest request that needs no prior state.
     */
    void anchorSeqno(const std::function<void()>& call) {
        std::thread caller(call);
        Request first = receive(0);
        EXPECT_TRUE(first.arrived());
        vrtd_resp_get_num_devices body{};
        sendReply(VRTD_RET_OK, &body, sizeof(body), first.header.seqno);
        caller.join();
        nextSeqno_ = first.header.seqno + 1;
    }

    /** Queue a reply for the call not yet made, numbered as that call will. */
    void queueResponse(uint16_t ret, const void* body, size_t size,
                       int attachedFd = -1) {
        sendReply(ret, body, size, nextSeqno_++, attachedFd);
    }

    /** Queue a reply carrying a sequence number other than the pending call's. */
    void queueResponseWithSeqno(uint16_t ret, const void* body, size_t size,
                                uint32_t seqno) {
        nextSeqno_++;
        sendReply(ret, body, size, seqno);
    }

    void queueError(uint16_t ret) { queueResponse(ret, nullptr, 0); }

    /** The sequence number of the request answered before the pending one. */
    uint32_t previousSeqno() const { return nextSeqno_ - 1; }

    /** The sequence number the call not yet made will carry. */
    uint32_t nextSeqno() const { return nextSeqno_; }

    void sendReply(uint16_t ret, const void* body, size_t size, uint32_t seqno,
                   int attachedFd = -1) {
        vrtd_resp_header header = {
            .size = static_cast<uint16_t>(size),
            .ret = ret,
            .seqno = seqno,
        };
        iovec iov[] = {
            {.iov_base = &header, .iov_len = sizeof(header)},
            {.iov_base = const_cast<void*>(body), .iov_len = size},
        };
        alignas(cmsghdr) std::array<char, CMSG_SPACE(sizeof(int))> control{};
        msghdr msg = {.msg_iov = iov, .msg_iovlen = size != 0 ? 2u : 1u};
        if (attachedFd >= 0) {
            msg.msg_control = control.data();
            msg.msg_controllen = control.size();
            cmsghdr* cmsg = CMSG_FIRSTHDR(&msg);
            cmsg->cmsg_level = SOL_SOCKET;
            cmsg->cmsg_type = SCM_RIGHTS;
            cmsg->cmsg_len = CMSG_LEN(sizeof(int));
            std::memcpy(CMSG_DATA(cmsg), &attachedFd, sizeof(attachedFd));
        }
        ASSERT_EQ(sendmsg(fd_, &msg, MSG_NOSIGNAL),
                  static_cast<ssize_t>(sizeof(header) + size));
    }

    /** Take whatever the client has already sent, without waiting for more. */
    Request takeRequest() { return receive(MSG_DONTWAIT); }

    /** Wait for the next request, for tests that need one to be in flight. */
    Request awaitRequest() { return receive(0); }

    /** Drains and returns the opcodes the client sent, in order. */
    std::vector<uint16_t> takeOpcodes() {
        std::vector<uint16_t> opcodes;
        for (;;) {
            Request request = takeRequest();
            // A closed client end reports end of file rather than EAGAIN.
            if (!request.arrived()) return opcodes;
            opcodes.push_back(request.header.opcode);
        }
    }

   private:
    Request receive(int flags) {
        Request request;
        if (fd_ < 0) return request;
        iovec iov[] = {
            {.iov_base = &request.header, .iov_len = sizeof(request.header)},
            {.iov_base = request.body.data(), .iov_len = request.body.size()},
        };
        alignas(cmsghdr) std::array<char, CMSG_SPACE(sizeof(int))> control{};
        msghdr msg = {
            .msg_iov = iov,
            .msg_iovlen = 2,
            .msg_control = control.data(),
            .msg_controllen = control.size(),
        };
        request.size = recvmsg(fd_, &msg, flags | MSG_CMSG_CLOEXEC);
        for (cmsghdr* cmsg = CMSG_FIRSTHDR(&msg); cmsg != nullptr;
             cmsg = CMSG_NXTHDR(&msg, cmsg)) {
            if (cmsg->cmsg_level == SOL_SOCKET && cmsg->cmsg_type == SCM_RIGHTS)
                std::memcpy(&request.fd, CMSG_DATA(cmsg), sizeof(request.fd));
        }
        return request;
    }

    int fd_ = -1;
    uint32_t nextSeqno_ = 0;
};

#endif  // VRTD_TEST_HELPERS_HPP
