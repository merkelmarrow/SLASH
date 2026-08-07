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
#include <cerrno>
#include <condition_variable>
#include <chrono>
#include <cstdint>
#include <fcntl.h>
#include <mutex>
#include <new>
#include <sys/mman.h>
#include <sys/stat.h>
#include <thread>
#include <unistd.h>
#include <string>
#include <vector>

extern "C" {
#include "device.h"
#include "dmabuf_registry.h"
#include "qdma_policy.h"
}

namespace {

struct FakeBackend {
    std::atomic<int> importCalls{0};
    std::atomic<int> activeImports{0};
    std::atomic<int> completedJobs{0};
    std::atomic<int> closeCalls{0};
    std::atomic<int> completedCloses{0};
    std::atomic<int> expectedCloses{0};
    std::atomic<int> threadCreateCalls{0};
    std::atomic<int> activeThreads{0};
    std::atomic<int> qdmaOpenCalls{0};
    std::atomic<int> qdmaCloseCalls{0};
    std::atomic<int> qpairAddCalls{0};
    std::atomic<int> qpairStartCalls{0};
    std::atomic<int> qpairGetFdCalls{0};
    std::atomic<int> qpairStopCalls{0};
    std::atomic<int> qpairDelCalls{0};
    std::atomic<int> transferCalls{0};
    std::atomic<int> qpairFd{-1};
    std::atomic<int> closeTargetFd{-1};
    /* Everything a job thread reads is atomic. A test sets these from the
     * main thread while jobs are already running, and a plain scalar shared
     * that way is a data race whatever the values happen to be. */
    std::atomic<int> qpairAddError{0};
    std::atomic<int> qpairStartError{0};
    std::atomic<int> qpairGetFdError{0};
    std::atomic<int> qpairStopError{0};
    std::atomic<int> qpairDelFailures{0};
    std::atomic<int> importError{0};
    std::atomic<int> transferError{0};
    std::atomic<ssize_t> transferResult{-1};
    std::atomic<uint64_t> transferOffset{0};
    std::atomic<uint64_t> transferDeviceAddress{0};
    std::atomic<uint64_t> transferLength{0};
    std::atomic<uint32_t> transferDirection{0};
    std::atomic<int> infoError{0};
    std::atomic<int> openError{0};
    std::atomic<bool> closeFails{false};
    std::atomic<bool> threadCreateFails{false};
    std::atomic<bool> blockImport{false};
    std::atomic<bool> blockFdSize{false};
    std::atomic<bool> blockClose{false};
    std::atomic<bool> blockQpairAdd{false};
    std::atomic<bool> blockQpairDel{false};
    std::atomic<bool> blockTransfer{false};
    /* These are only ever touched while holding the mutex the job waits on. */
    bool qpairAddEntered = false;
    bool allowQpairAdd = false;
    bool transferEntered = false;
    bool allowTransfer = false;
    bool fdSizeEntered = false;
    bool importEntered = false;
    bool closeEntered = false;
    bool allowImport = false;
    bool allowFdSize = false;
    bool allowClose = false;
    bool qpairDelEntered = false;
    bool allowQpairDel = false;
    struct slash_qdma_qpair_add lastQpair{};
    std::vector<std::string> qpairOps;
    std::atomic<dmabuf_registry*> lockProbeRegistry{nullptr};
    std::atomic<bool> registryLockHeldDuringDel{false};
    std::mutex mutex;
    std::condition_variable condition;
};

/* Owners in these tests belong to one user unless a test says otherwise. */
constexpr uid_t kOwnerUid = 1000;
constexpr uid_t kOtherUid = 1001;

struct RemovalBarrierContext {
    dmabuf_registry* registry;
    device* target;
    int result;
};

void* runRemovalBarrier(void* arg)
{
    auto* context = static_cast<RemovalBarrierContext*>(arg);
    context->result = dmabuf_registry_prepare_device_removal(
        context->registry, context->target);
    return nullptr;
}

FakeBackend* backend;

void traceQpairOp(const char* operation)
{
    std::lock_guard lock(backend->mutex);
    backend->qpairOps.emplace_back(operation);
}

enum class FakeJobKind {
    None,
    Registration,
};

thread_local FakeJobKind fakeJobKind = FakeJobKind::None;

struct FakeThreadContext {
    void* (*startRoutine)(void*);
    void* arg;
    FakeBackend* backend;
};

void* fakeThreadStart(void* arg)
{
    auto* context = static_cast<FakeThreadContext*>(arg);
    void* (*startRoutine)(void*) = context->startRoutine;
    void* routineArg = context->arg;
    FakeBackend* currentBackend = context->backend;
    delete context;

    fakeJobKind = FakeJobKind::None;
    void* result = startRoutine(routineArg);
    {
        std::lock_guard lock(currentBackend->mutex);
        if (fakeJobKind == FakeJobKind::Registration)
            currentBackend->completedJobs++;
        currentBackend->activeThreads--;
        currentBackend->condition.notify_all();
    }
    return result;
}

slash_qdma* fakeOpen(const char*)
{
    if (backend->openError != 0) {
        errno = backend->openError;
        return nullptr;
    }
    backend->qdmaOpenCalls++;
    traceQpairOp("open");
    return reinterpret_cast<slash_qdma*>(0x1);
}

int fakeInfoRead(slash_qdma*, slash_qdma_info*)
{
    if (backend->infoError != 0) {
        errno = backend->infoError;
        return -1;
    }
    traceQpairOp("info");
    return 0;
}

int fakeQdmaClose(slash_qdma*)
{
    FakeBackend* currentBackend = backend;
    std::lock_guard lock(currentBackend->mutex);
    currentBackend->qdmaCloseCalls++;
    currentBackend->qpairOps.emplace_back("close-control");
    currentBackend->condition.notify_all();
    return 0;
}

int fakeQpairAdd(slash_qdma*, struct slash_qdma_qpair_add* qpair)
{
    backend->qpairAddCalls++;
    traceQpairOp("add");
    {
        std::lock_guard lock(backend->mutex);
        backend->lastQpair = *qpair;
    }
    if (backend->blockQpairAdd) {
        std::unique_lock lock(backend->mutex);
        backend->qpairAddEntered = true;
        backend->condition.notify_all();
        backend->condition.wait(lock, [] { return backend->allowQpairAdd; });
    }
    if (backend->qpairAddError != 0) {
        errno = backend->qpairAddError;
        return -1;
    }
    qpair->qid = 7;
    return 0;
}

int fakeQpairStart(slash_qdma*, uint32_t)
{
    backend->qpairStartCalls++;
    traceQpairOp("start");
    if (backend->qpairStartError != 0) {
        errno = backend->qpairStartError;
        return -1;
    }
    return 0;
}

int fakeQpairGetFd(slash_qdma*, uint32_t, int)
{
    backend->qpairGetFdCalls++;
    traceQpairOp("get-fd");
    if (backend->qpairGetFdError != 0) {
        errno = backend->qpairGetFdError;
        return -1;
    }
    int fd = memfd_create("registry_qpair", MFD_CLOEXEC);
    if (fd >= 0) {
        backend->expectedCloses++;
        backend->qpairFd = fd;
    }
    return fd;
}

int fakeQpairStop(slash_qdma*, uint32_t)
{
    backend->qpairStopCalls++;
    traceQpairOp("stop");
    if (backend->qpairStopError != 0) {
        errno = backend->qpairStopError;
        return -1;
    }
    return 0;
}

int fakeQpairDel(slash_qdma*, uint32_t)
{
    backend->qpairDelCalls++;
    traceQpairOp("del");
    if (dmabuf_registry* probe = backend->lockProbeRegistry.load()) {
        if (pthread_mutex_trylock(&probe->lock) == 0)
            pthread_mutex_unlock(&probe->lock);
        else
            backend->registryLockHeldDuringDel = true;
    }
    if (backend->blockQpairDel) {
        std::unique_lock lock(backend->mutex);
        backend->qpairDelEntered = true;
        backend->condition.notify_all();
        backend->condition.wait(lock, [] { return backend->allowQpairDel; });
    }
    if (backend->qpairDelFailures-- > 0) {
        errno = EIO;
        return -1;
    }
    return 0;
}

ssize_t fakeTransfer(int, int, uint64_t offset, uint64_t deviceAddress,
                     uint64_t length, uint32_t direction)
{
    backend->transferCalls++;
    backend->transferOffset = offset;
    backend->transferDeviceAddress = deviceAddress;
    backend->transferLength = length;
    backend->transferDirection = direction;
    if (backend->blockTransfer) {
        std::unique_lock lock(backend->mutex);
        backend->transferEntered = true;
        backend->condition.notify_all();
        backend->condition.wait(lock, [] { return backend->allowTransfer; });
    }
    if (backend->transferError != 0) {
        errno = backend->transferError;
        return -1;
    }
    ssize_t result = backend->transferResult.load();
    return result >= 0 ? result : static_cast<ssize_t>(length);
}

struct CancelPrepareArgs {
    dmabuf_registry* registry;
    device* target;
};

void* runCancellablePrepare(void* arg)
{
    auto* args = static_cast<CancelPrepareArgs*>(arg);

    (void)dmabuf_registry_prepare_device_removal(args->registry, args->target);
    return nullptr;
}

int fakeImport(slash_qdma*, int dmabufFd, uint64_t, uint64_t,
               uint32_t* peer2peer, slash_qdma_transfer_hint* hint)
{
    fakeJobKind = FakeJobKind::Registration;
    backend->importCalls++;
    backend->activeImports++;
    if (backend->blockImport) {
        std::unique_lock lock(backend->mutex);
        backend->importEntered = true;
        backend->condition.notify_all();
        backend->condition.wait(lock, [] { return backend->allowImport; });
    }
    if (backend->importError != 0) {
        backend->activeImports--;
        errno = backend->importError;
        return -1;
    }
    *peer2peer = 1;
    *hint = SLASH_QDMA_TRANSFER_HINT_SINGLE_QPAIR;
    int fd = fcntl(dmabufFd, F_DUPFD_CLOEXEC, 0);
    if (fd >= 0)
        backend->expectedCloses++;
    backend->closeTargetFd = fd;
    backend->activeImports--;
    return fd;
}

int fakeFdSize(int fd, uint64_t* size)
{
    fakeJobKind = FakeJobKind::Registration;
    if (backend->blockFdSize) {
        std::unique_lock lock(backend->mutex);
        backend->fdSizeEntered = true;
        backend->condition.notify_all();
        backend->condition.wait(lock, [] { return backend->allowFdSize; });
    }
    struct stat st;

    if (fstat(fd, &st) != 0)
        return -1;
    if (st.st_size <= 0) {
        errno = EINVAL;
        return -1;
    }
    *size = static_cast<uint64_t>(st.st_size);
    return 0;
}

int fakeClose(int fd)
{
    FakeBackend* currentBackend = backend;
    currentBackend->closeCalls++;
    if (fd == currentBackend->qpairFd.exchange(-1))
        traceQpairOp("close-fd");
    if (currentBackend->blockClose &&
        fd == currentBackend->closeTargetFd.load()) {
        std::unique_lock lock(currentBackend->mutex);
        currentBackend->closeEntered = true;
        currentBackend->condition.notify_all();
        currentBackend->condition.wait(
            lock, [currentBackend] { return currentBackend->allowClose; });
    }
    int ret = close(fd);
    if (currentBackend->closeFails) {
        errno = EIO;
        ret = -1;
    }
    {
        std::lock_guard lock(currentBackend->mutex);
        currentBackend->completedCloses++;
        currentBackend->condition.notify_all();
    }
    return ret;
}

int fakeThreadCreate(pthread_t* thread, const pthread_attr_t* attr,
                     void* (*startRoutine)(void*), void* arg)
{
    backend->threadCreateCalls++;
    if (backend->threadCreateFails)
        return EAGAIN;
    auto* context = new (std::nothrow) FakeThreadContext{
        startRoutine, arg, backend};
    if (context == nullptr)
        return ENOMEM;
    backend->activeThreads++;
    int result = pthread_create(thread, attr, fakeThreadStart, context);
    if (result != 0) {
        backend->activeThreads--;
        delete context;
    }
    return result;
}

class RegistryTest : public ::testing::Test {
  protected:
    /*
     * A backstop against a job that never finishes, not a latency budget.
     * Every wait here normally ends in well under a millisecond, so the only
     * thing a tight value buys is a failure on a machine that was merely
     * busy, and this suite starts a thread per registration.
     */
    static constexpr auto kJobDeadline = std::chrono::seconds(30);

    static auto deadline() {
        return std::chrono::steady_clock::now() + kJobDeadline;
    }

    /*
     * Jobs run on threads of their own, so a waiter that only yields is
     * contending for the core it is waiting on. Sleeping hands it over.
     */
    static void waitForJob() {
        std::this_thread::sleep_for(std::chrono::microseconds(50));
    }

    /*
     * Takes the registry lock from a thread of its own, which is what the
     * event loop has to do to serve anyone else while a transfer is in
     * flight.  Hold the transfer open inside the backend for as long as the
     * answer is wanted, and release it before this goes out of scope,
     * because the destructor joins.
     */
    class RegistryLockProbe {
      public:
        explicit RegistryLockProbe(dmabuf_registry* registry)
            : thread_([this, registry] {
                  (void) pthread_mutex_lock(&registry->lock);
                  (void) pthread_mutex_unlock(&registry->lock);
                  taken_.store(true);
              }) {}

        ~RegistryLockProbe() { thread_.join(); }

        /** Whether the lock came free rather than blocking indefinitely. */
        bool lockCameFree() {
            /* Nothing is being waited for here except an uncontended mutex,
             * because the transfer is parked, so this needs none of the
             * headroom a wait on a running job does. */
            auto end = std::chrono::steady_clock::now() +
                       std::chrono::seconds(5);
            while (!taken_.load() && std::chrono::steady_clock::now() < end)
                waitForJob();
            return taken_.load();
        }

      private:
        std::atomic<bool> taken_{false};
        std::thread thread_;
    };

    template <typename Predicate>
    void waitForBackend(Predicate predicate, const char* description) {
        std::unique_lock lock(backend_.mutex);
        ASSERT_TRUE(backend_.condition.wait_for(lock, kJobDeadline, predicate))
            << description;
    }

    /*
     * How long a drain is given before it reports ETIMEDOUT. A test that
     * expects the drain to finish wants headroom against a loaded machine and
     * never spends it, so the default is generous. RegistryTimeoutTest is for
     * the tests that expect it to run out, where every millisecond is spent.
     */
    virtual uint32_t shutdownTimeoutMs() const { return 2000; }

    void SetUp() override {
        backend = &backend_;
        ops_.qdma_open = fakeOpen;
        ops_.qdma_info_read = fakeInfoRead;
        ops_.qdma_close = fakeQdmaClose;
        ops_.qpair.add = fakeQpairAdd;
        ops_.qpair.start = fakeQpairStart;
        ops_.qpair.get_fd = fakeQpairGetFd;
        ops_.qpair.stop = fakeQpairStop;
        ops_.qpair.del = fakeQpairDel;
        ops_.qpair.transfer = fakeTransfer;
        ops_.buffer_import = fakeImport;
        ops_.fd_size = fakeFdSize;
        ops_.close_fd = fakeClose;
        ops_.thread_create = fakeThreadCreate;
        limits_.max_session_registrations = 4;
        limits_.max_session_bytes = 16384;
        limits_.max_user_registrations = VRTD_DMABUF_MAX_REGISTRATIONS;
        limits_.max_user_bytes = UINT64_MAX;
        limits_.shutdown_timeout_ms = shutdownTimeoutMs();
        registry_ = dmabuf_registry_create(&ops_, &limits_);
        ASSERT_NE(registry_, nullptr);
        device_.path = const_cast<char*>("@fake");
        device_.dmabuf_import_endpoint =
            dmabuf_import_endpoint_create(registry_, "@fake");
        ASSERT_NE(device_.dmabuf_import_endpoint, nullptr);
        otherDevice_.path = const_cast<char*>("@other");
        otherDevice_.dmabuf_import_endpoint =
            dmabuf_import_endpoint_create(registry_, "@other");
        ASSERT_NE(otherDevice_.dmabuf_import_endpoint, nullptr);
        exportFd_ = memfd_create("registry_export", MFD_CLOEXEC);
        ASSERT_GE(exportFd_, 0);
        ASSERT_EQ(ftruncate(exportFd_, 4096), 0);
    }

    void TearDown() override {
        dmabuf_import_endpoint_put(device_.dmabuf_import_endpoint);
        device_.dmabuf_import_endpoint = nullptr;
        dmabuf_import_endpoint_put(otherDevice_.dmabuf_import_endpoint);
        otherDevice_.dmabuf_import_endpoint = nullptr;
        if (registry_ != nullptr)
            cleanup_dmabuf_registry(registry_);
        {
            std::lock_guard lock(backend_.mutex);
            backend_.allowImport = true;
            backend_.allowFdSize = true;
            backend_.allowClose = true;
            backend_.allowTransfer = true;
        }
        backend_.condition.notify_all();
        waitForBackend([this] {
            return backend_.activeImports.load() == 0 &&
                   backend_.completedCloses.load() ==
                       backend_.expectedCloses.load() &&
                   backend_.qdmaCloseCalls.load() ==
                       backend_.qdmaOpenCalls.load() &&
                   backend_.activeThreads.load() == 0;
        }, "backend resources did not quiesce during teardown");
        if (exportFd_ >= 0)
            close(exportFd_);
        backend = nullptr;
    }

    /* Leaves the per-user limits wide, so a test that sets one is the only
     * thing that can make it bind. */
    int updateQuotas(uint32_t sessionObjects, uint64_t sessionBytes) {
        return dmabuf_registry_update_quotas(
            registry_, sessionObjects, sessionBytes,
            VRTD_DMABUF_MAX_REGISTRATIONS, UINT64_MAX);
    }

    uint16_t start(uint64_t owner = 1, uint64_t offset = 0,
                   uint64_t length = 4096, device* target = nullptr,
                   uid_t uid = kOwnerUid) {
        int fd = fcntl(exportFd_, F_DUPFD_CLOEXEC, 0);
        EXPECT_GE(fd, 0);
        uint16_t result = dmabuf_registry_register_start(
            registry_, target ? target : &device_, owner, uid, fd, offset,
            length, &lastTicket_);
        if (result != VRTD_RET_OK) {
            close(fd);
        } else {
            submittedJobs_++;
            backend_.expectedCloses++;
        }
        return result;
    }

    uint16_t waitForTicket(uint64_t owner, dmabuf_registry_ticket ticket,
                           vrtd_resp_dmabuf_register* response) {
        auto end = deadline();
        while (std::chrono::steady_clock::now() < end) {
            bool done = false;
            uint16_t result = dmabuf_registry_register_poll(
                registry_, owner, ticket, &done, response);
            if (done) {
                return result;
            }
            waitForJob();
        }
        ADD_FAILURE() << "import did not complete";
        return VRTD_RET_INTERNAL_ERROR;
    }

    uint16_t waitForResult(uint64_t owner,
                           vrtd_resp_dmabuf_register* response) {
        return waitForTicket(owner, lastTicket_, response);
    }

    /* Copied out rather than read in place: the job thread writes it, and
     * holding the lock across the assertions would deadlock against the
     * teardown the same lock serialises. */
    struct slash_qdma_qpair_add takeLastQpair() {
        std::lock_guard lock(backend_.mutex);
        return backend_.lastQpair;
    }

    void resetEndpointTrace() {
        dmabuf_import_endpoint_put(device_.dmabuf_import_endpoint);
        device_.dmabuf_import_endpoint = nullptr;
        dmabuf_import_endpoint_put(otherDevice_.dmabuf_import_endpoint);
        otherDevice_.dmabuf_import_endpoint = nullptr;
        std::lock_guard lock(backend_.mutex);
        backend_.qpairOps.clear();
    }

    void waitForImportJobCompletion() {
        waitForBackend([this] {
            return backend_.completedJobs.load() == submittedJobs_;
        }, "import job did not complete");
    }

    uint16_t unregisterBuffer(
        uint64_t owner,
        vrtd_dmabuf_registration_token registrationToken) {
        uint16_t result = dmabuf_registry_unregister_start(
            registry_, owner, registrationToken, &lastTicket_);
        if (result != VRTD_RET_OK)
            return result;
        auto end = deadline();
        while (std::chrono::steady_clock::now() < end) {
            bool done = false;
            result = dmabuf_registry_unregister_poll(
                registry_, owner, lastTicket_, &done);
            if (done)
                return result;
            waitForJob();
        }
        ADD_FAILURE() << "unregister did not complete";
        return VRTD_RET_INTERNAL_ERROR;
    }

    vrtd_req_dmabuf_transfer transferRequest(
        const vrtd_dmabuf_registration_token& token, uint64_t offset = 0,
        uint64_t length = 4096) {
        return {
            .direction = VRTD_DMABUF_TRANSFER_C2H,
            .registration_token = token,
            .offset = offset,
            .length = length,
            .device_address = 0x4000000000,
            .request_cookie = 0x12345678,
        };
    }

    uint16_t waitForTransfer(vrtd_resp_dmabuf_transfer* response) {
        auto end = deadline();
        while (std::chrono::steady_clock::now() < end) {
            bool done = false;
            uint16_t result = dmabuf_registry_transfer_poll(
                registry_, 1, lastTicket_, &done, response);
            if (done)
                return result;
            sched_yield();
        }
        ADD_FAILURE() << "transfer did not complete";
        return VRTD_RET_INTERNAL_ERROR;
    }

    FakeBackend backend_{};
    dmabuf_registry_ops ops_{};
    dmabuf_registry_limits limits_{};
    dmabuf_registry* registry_ = nullptr;
    device device_{};
    device otherDevice_{};
    int exportFd_ = -1;
    int submittedJobs_ = 0;
    dmabuf_registry_ticket lastTicket_{};
};

/* For tests that block the backend and wait for the deadline to run out. */
class RegistryTimeoutTest : public RegistryTest {
  protected:
    uint32_t shutdownTimeoutMs() const override { return 20; }
};

TEST_F(RegistryTest, AsyncRegisterAndUnregisterOwnsImportedFd)
{
    ASSERT_EQ(start(1, 1024, 2048), VRTD_RET_OK);
    vrtd_resp_dmabuf_register response{};
    ASSERT_EQ(waitForResult(1, &response), VRTD_RET_OK);
    EXPECT_EQ(response.registration_token.handle, 0u);
    EXPECT_EQ(response.registration_token.generation, 1u);
    EXPECT_EQ(response.length, 2048u);
    EXPECT_EQ(response.exported_size, 4096u);
    EXPECT_EQ(response.peer2peer, 1u);
    EXPECT_GE(registry_->slots[0].buffer_fd, 0);

    EXPECT_EQ(unregisterBuffer(1, response.registration_token),
              VRTD_RET_OK);
    EXPECT_EQ(registry_->slots[0].state, DMABUF_REGISTRATION_FREE);
}

TEST_F(RegistryTest, TransferCompletesExactlyAndRejectsConcurrentUse)
{
    ASSERT_EQ(start(), VRTD_RET_OK);
    vrtd_resp_dmabuf_register registration{};
    ASSERT_EQ(waitForResult(1, &registration), VRTD_RET_OK);
    auto request = transferRequest(registration.registration_token);
    backend_.blockTransfer = true;

    ASSERT_EQ(dmabuf_registry_transfer_start(
                  registry_, 1, &request, &lastTicket_), VRTD_RET_OK);
    waitForBackend([this] { return backend_.transferEntered; },
                   "transfer did not enter backend");
    {
        /* The transfer is now stopped inside the backend, which is the state
         * the event loop has to be able to serve other clients through. */
        RegistryLockProbe probe(registry_);
        EXPECT_TRUE(probe.lockCameFree())
            << "the registry lock was held while the transfer blocked";
        EXPECT_EQ(dmabuf_registry_transfer_start(
                      registry_, 1, &request, &lastTicket_), VRTD_RET_BUSY);
        EXPECT_EQ(dmabuf_registry_unregister_start(
                      registry_, 1, registration.registration_token,
                      &lastTicket_), VRTD_RET_BUSY);
        {
            std::lock_guard lock(backend_.mutex);
            backend_.allowTransfer = true;
        }
        backend_.condition.notify_all();
    }
    vrtd_resp_dmabuf_transfer response{};
    EXPECT_EQ(waitForTransfer(&response), VRTD_RET_OK);
    EXPECT_EQ(response.request_cookie, request.request_cookie);
    EXPECT_EQ(response.bytes_completed, request.length);
    EXPECT_EQ(backend_.transferOffset, request.offset);
    EXPECT_EQ(backend_.transferDeviceAddress, request.device_address);
    EXPECT_EQ(backend_.transferLength, request.length);
    EXPECT_EQ(backend_.transferDirection, SLASH_QDMA_XFER_C2H);
    EXPECT_EQ(unregisterBuffer(1, registration.registration_token),
              VRTD_RET_OK);
}

TEST_F(RegistryTest, TransferValidatesRegisteredRangeAndDirection)
{
    ASSERT_EQ(start(), VRTD_RET_OK);
    vrtd_resp_dmabuf_register registration{};
    ASSERT_EQ(waitForResult(1, &registration), VRTD_RET_OK);
    auto request = transferRequest(registration.registration_token, 1024, 3072);

    ASSERT_EQ(dmabuf_registry_transfer_start(
                  registry_, 1, &request, &lastTicket_), VRTD_RET_OK);
    vrtd_resp_dmabuf_transfer response{};
    EXPECT_EQ(waitForTransfer(&response), VRTD_RET_OK);

    request = transferRequest(registration.registration_token, 4096, 1);
    EXPECT_EQ(dmabuf_registry_transfer_start(
                  registry_, 1, &request, &lastTicket_),
              VRTD_RET_INVALID_ARGUMENT);
    request = transferRequest(registration.registration_token, 0, 0);
    EXPECT_EQ(dmabuf_registry_transfer_start(
                  registry_, 1, &request, &lastTicket_),
              VRTD_RET_INVALID_ARGUMENT);
    request = transferRequest(registration.registration_token, 0,
                              static_cast<uint64_t>(UINT_MAX) + 1);
    EXPECT_EQ(dmabuf_registry_transfer_start(
                  registry_, 1, &request, &lastTicket_),
              VRTD_RET_INVALID_ARGUMENT);
    request = transferRequest(registration.registration_token, 0,
                              static_cast<uint64_t>(INT_MAX) + 1);
    registry_->slots[registration.registration_token.handle].length =
        static_cast<uint64_t>(INT_MAX) + 1;
    EXPECT_EQ(dmabuf_registry_transfer_start(
                  registry_, 1, &request, &lastTicket_),
              VRTD_RET_INVALID_ARGUMENT);
    registry_->slots[registration.registration_token.handle].length = 4096;
    request.offset = UINT64_MAX;
    request.length = 2;
    EXPECT_EQ(dmabuf_registry_transfer_start(
                  registry_, 1, &request, &lastTicket_),
              VRTD_RET_INVALID_ARGUMENT);
    request = transferRequest(registration.registration_token, 0, 1);
    request.device_address = UINT64_MAX;
    EXPECT_EQ(dmabuf_registry_transfer_start(
                  registry_, 1, &request, &lastTicket_),
              VRTD_RET_INVALID_ARGUMENT);
    request = transferRequest(registration.registration_token, 0, 1);
    request.direction = VRTD_DMABUF_TRANSFER_H2C;
    EXPECT_EQ(dmabuf_registry_transfer_start(
                  registry_, 1, &request, &lastTicket_),
              VRTD_RET_UNSUPPORTED);
    request = transferRequest(registration.registration_token, 0, 1);
    request.direction = UINT32_MAX;
    EXPECT_EQ(dmabuf_registry_transfer_start(
                  registry_, 1, &request, &lastTicket_),
              VRTD_RET_INVALID_ARGUMENT);
    request = transferRequest(registration.registration_token, 0, 1);
    request.flags = 1;
    EXPECT_EQ(dmabuf_registry_transfer_start(
                  registry_, 1, &request, &lastTicket_),
              VRTD_RET_INVALID_ARGUMENT);
    request.flags = 0;
    request.reserved = 1;
    EXPECT_EQ(dmabuf_registry_transfer_start(
                  registry_, 1, &request, &lastTicket_),
              VRTD_RET_INVALID_ARGUMENT);
    request = transferRequest(registration.registration_token, 0, 1);
    EXPECT_EQ(dmabuf_registry_transfer_start(
                  registry_, 2, &request, &lastTicket_),
              VRTD_RET_STALE_REGISTRATION_TOKEN);
    request.registration_token.generation++;
    EXPECT_EQ(dmabuf_registry_transfer_start(
                  registry_, 1, &request, &lastTicket_),
              VRTD_RET_STALE_REGISTRATION_TOKEN);
    EXPECT_EQ(unregisterBuffer(1, registration.registration_token),
              VRTD_RET_OK);
}

TEST_F(RegistryTest, TransferRejectsOffsetPastRegisteredRange)
{
    ASSERT_EQ(start(), VRTD_RET_OK);
    vrtd_resp_dmabuf_register registration{};
    ASSERT_EQ(waitForResult(1, &registration), VRTD_RET_OK);

    /* An offset beyond the registration leaves nothing for the length check
     * to measure against, so it has to be refused on its own. */
    auto request = transferRequest(registration.registration_token, 8192, 1);
    EXPECT_EQ(dmabuf_registry_transfer_start(
                  registry_, 1, &request, &lastTicket_),
              VRTD_RET_INVALID_ARGUMENT);
    EXPECT_EQ(backend_.transferCalls.load(), 0);

    EXPECT_EQ(unregisterBuffer(1, registration.registration_token),
              VRTD_RET_OK);
}

TEST_F(RegistryTest, TransferReportsShortAndFailedCompletion)
{
    ASSERT_EQ(start(), VRTD_RET_OK);
    vrtd_resp_dmabuf_register registration{};
    ASSERT_EQ(waitForResult(1, &registration), VRTD_RET_OK);
    auto request = transferRequest(registration.registration_token);
    vrtd_resp_dmabuf_transfer response{};

    backend_.transferResult = 1024;
    ASSERT_EQ(dmabuf_registry_transfer_start(
                  registry_, 1, &request, &lastTicket_), VRTD_RET_OK);
    EXPECT_EQ(waitForTransfer(&response), VRTD_RET_TRANSFER_FAILED);
    EXPECT_EQ(response.request_cookie, request.request_cookie);
    EXPECT_EQ(response.bytes_completed, 1024u);

    backend_.transferResult = -1;
    backend_.transferError = EIO;
    ASSERT_EQ(dmabuf_registry_transfer_start(
                  registry_, 1, &request, &lastTicket_), VRTD_RET_OK);
    EXPECT_EQ(waitForTransfer(&response), VRTD_RET_TRANSFER_FAILED);
    EXPECT_EQ(response.request_cookie, request.request_cookie);
    EXPECT_EQ(response.bytes_completed, 0u);
    EXPECT_EQ(unregisterBuffer(1, registration.registration_token),
              VRTD_RET_OK);
}

TEST_F(RegistryTest, TransferRejectsImpossibleOverCompletion)
{
    ASSERT_EQ(start(), VRTD_RET_OK);
    vrtd_resp_dmabuf_register registration{};
    ASSERT_EQ(waitForResult(1, &registration), VRTD_RET_OK);
    auto request = transferRequest(registration.registration_token);
    backend_.transferResult = static_cast<ssize_t>(request.length + 1);

    ASSERT_EQ(dmabuf_registry_transfer_start(
                  registry_, 1, &request, &lastTicket_), VRTD_RET_OK);
    vrtd_resp_dmabuf_transfer response{};
    EXPECT_EQ(waitForTransfer(&response), VRTD_RET_TRANSFER_FAILED);
    EXPECT_EQ(response.bytes_completed, 0u);
    EXPECT_EQ(unregisterBuffer(1, registration.registration_token),
              VRTD_RET_OK);
}

struct TransferErrorCase {
    int error;
    uint16_t expected;
};

class RegistryTransferErrorTest :
    public RegistryTest,
    public testing::WithParamInterface<TransferErrorCase> {};

TEST_P(RegistryTransferErrorTest, MapsTypedBackendErrors)
{
    ASSERT_EQ(start(), VRTD_RET_OK);
    vrtd_resp_dmabuf_register registration{};
    ASSERT_EQ(waitForResult(1, &registration), VRTD_RET_OK);
    auto request = transferRequest(registration.registration_token);
    backend_.transferError = GetParam().error;

    ASSERT_EQ(dmabuf_registry_transfer_start(
                  registry_, 1, &request, &lastTicket_), VRTD_RET_OK);
    vrtd_resp_dmabuf_transfer response{};
    EXPECT_EQ(waitForTransfer(&response), GetParam().expected);
    EXPECT_EQ(response.bytes_completed, 0u);
}

INSTANTIATE_TEST_SUITE_P(
    TransferErrors, RegistryTransferErrorTest,
    testing::Values(
        TransferErrorCase{ENODEV, VRTD_RET_NOEXIST},
        TransferErrorCase{ENXIO, VRTD_RET_NOEXIST},
        TransferErrorCase{EBUSY, VRTD_RET_BUSY},
        TransferErrorCase{EOPNOTSUPP, VRTD_RET_UNSUPPORTED}));

TEST_F(RegistryTest, TransferLaunchFailureLeavesRegistrationUsable)
{
    ASSERT_EQ(start(), VRTD_RET_OK);
    vrtd_resp_dmabuf_register registration{};
    ASSERT_EQ(waitForResult(1, &registration), VRTD_RET_OK);
    auto request = transferRequest(registration.registration_token);
    backend_.threadCreateFails = true;

    EXPECT_EQ(dmabuf_registry_transfer_start(
                  registry_, 1, &request, &lastTicket_), VRTD_RET_BUSY);
    backend_.threadCreateFails = false;
    EXPECT_EQ(unregisterBuffer(1, registration.registration_token),
              VRTD_RET_OK);
}

TEST_F(RegistryTest, DisconnectDrainsTransferBeforeClosingRegistration)
{
    ASSERT_EQ(start(), VRTD_RET_OK);
    vrtd_resp_dmabuf_register registration{};
    ASSERT_EQ(waitForResult(1, &registration), VRTD_RET_OK);
    auto request = transferRequest(registration.registration_token);
    backend_.blockTransfer = true;
    ASSERT_EQ(dmabuf_registry_transfer_start(
                  registry_, 1, &request, &lastTicket_), VRTD_RET_OK);
    waitForBackend([this] { return backend_.transferEntered; },
                   "disconnect transfer did not enter backend");

    dmabuf_registry_revoke_owner(registry_, 1);
    EXPECT_EQ(registry_->slots[registration.registration_token.handle].state,
              DMABUF_REGISTRATION_TRANSFERRING);
    {
        std::lock_guard lock(backend_.mutex);
        backend_.allowTransfer = true;
    }
    backend_.condition.notify_all();
    auto end = deadline();
    while (registry_->slots[registration.registration_token.handle].state !=
               DMABUF_REGISTRATION_FREE &&
           std::chrono::steady_clock::now() < end) {
        dmabuf_registry_maintain(registry_);
        sched_yield();
    }
    EXPECT_EQ(registry_->slots[registration.registration_token.handle].state,
              DMABUF_REGISTRATION_FREE);
}

TEST_F(RegistryTimeoutTest, DeviceRemovalWaitsForTransfer)
{
    ASSERT_EQ(start(), VRTD_RET_OK);
    vrtd_resp_dmabuf_register registration{};
    ASSERT_EQ(waitForResult(1, &registration), VRTD_RET_OK);
    auto request = transferRequest(registration.registration_token);
    backend_.blockTransfer = true;
    ASSERT_EQ(dmabuf_registry_transfer_start(
                  registry_, 1, &request, &lastTicket_), VRTD_RET_OK);
    waitForBackend([this] { return backend_.transferEntered; },
                   "removal transfer did not enter backend");

    errno = 0;
    EXPECT_EQ(dmabuf_registry_prepare_device_removal(
                  registry_, &device_), -1);
    EXPECT_EQ(errno, ETIMEDOUT);
    {
        std::lock_guard lock(backend_.mutex);
        backend_.allowTransfer = true;
    }
    backend_.condition.notify_all();
    auto end = deadline();
    while (std::chrono::steady_clock::now() < end) {
        if (dmabuf_registry_prepare_device_removal(
                registry_, &device_) == 0)
            return;
        sched_yield();
    }
    FAIL() << "device removal did not drain transfer";
}

TEST_F(RegistryTimeoutTest, DeviceCleanupRetainsEndpointDuringTransfer)
{
    auto* target = static_cast<device*>(calloc(1, sizeof(device)));
    ASSERT_NE(target, nullptr);
    target->path = strdup("@transfer-ephemeral");
    target->buffers = buffer_ptr_array_init();
    target->dmabuf_registry = registry_;
    target->dmabuf_import_endpoint =
        dmabuf_import_endpoint_create(registry_, target->path);
    ASSERT_NE(target->dmabuf_import_endpoint, nullptr);
    int closesBefore = backend_.qdmaCloseCalls.load();
    ASSERT_EQ(start(1, 0, 4096, target), VRTD_RET_OK);
    vrtd_resp_dmabuf_register registration{};
    ASSERT_EQ(waitForResult(1, &registration), VRTD_RET_OK);
    auto request = transferRequest(registration.registration_token);
    backend_.blockTransfer = true;
    ASSERT_EQ(dmabuf_registry_transfer_start(
                  registry_, 1, &request, &lastTicket_), VRTD_RET_OK);
    waitForBackend([this] { return backend_.transferEntered; },
                   "device cleanup transfer did not enter backend");

    cleanup_device(target);
    EXPECT_EQ(backend_.qdmaCloseCalls.load(), closesBefore);
    {
        std::lock_guard lock(backend_.mutex);
        backend_.allowTransfer = true;
    }
    backend_.condition.notify_all();
    auto end = deadline();
    while (backend_.qdmaCloseCalls.load() == closesBefore &&
           std::chrono::steady_clock::now() < end) {
        dmabuf_registry_maintain(registry_);
        sched_yield();
    }
    EXPECT_EQ(backend_.qdmaCloseCalls.load(), closesBefore + 1);
}

TEST_F(RegistryTest, ShutdownDrainsTransferAndDeferredClose)
{
    ASSERT_EQ(start(), VRTD_RET_OK);
    vrtd_resp_dmabuf_register registration{};
    ASSERT_EQ(waitForResult(1, &registration), VRTD_RET_OK);
    auto request = transferRequest(registration.registration_token);
    ASSERT_EQ(dmabuf_registry_transfer_start(
                  registry_, 1, &request, &lastTicket_), VRTD_RET_OK);
    waitForBackend([this] { return backend_.activeThreads.load() == 0; },
                   "transfer did not finish before shutdown");

    EXPECT_EQ(cleanup_dmabuf_registry(registry_), 0);
    registry_ = nullptr;
}

TEST_F(RegistryTimeoutTest, ShutdownTimeoutRetainsTransferOwnership)
{
    ASSERT_EQ(start(), VRTD_RET_OK);
    vrtd_resp_dmabuf_register registration{};
    ASSERT_EQ(waitForResult(1, &registration), VRTD_RET_OK);
    auto request = transferRequest(registration.registration_token);
    backend_.blockTransfer = true;
    ASSERT_EQ(dmabuf_registry_transfer_start(
                  registry_, 1, &request, &lastTicket_), VRTD_RET_OK);
    waitForBackend([this] { return backend_.transferEntered; },
                   "shutdown transfer did not enter backend");

    errno = 0;
    EXPECT_EQ(cleanup_dmabuf_registry(registry_), -1);
    EXPECT_EQ(errno, ETIMEDOUT);
    registry_ = nullptr;
}

TEST_F(RegistryTest, RegisterUsesPreboundDeviceEndpoint)
{
    int openCalls = backend_.qdmaOpenCalls.load();
    ASSERT_EQ(start(), VRTD_RET_OK);
    vrtd_resp_dmabuf_register response{};
    ASSERT_EQ(waitForResult(1, &response), VRTD_RET_OK);
    EXPECT_EQ(backend_.qdmaOpenCalls.load(), openCalls);
    EXPECT_EQ(unregisterBuffer(1, response.registration_token), VRTD_RET_OK);
}

TEST_F(RegistryTest, EndpointCreationPropagatesOpenAndProbeErrors)
{
    backend_.openError = ENODEV;
    errno = 0;
    EXPECT_EQ(dmabuf_import_endpoint_create(registry_, "@gone"), nullptr);
    EXPECT_EQ(errno, ENODEV);
    backend_.openError = 0;

    int closes = backend_.qdmaCloseCalls.load();
    backend_.infoError = ENOTTY;
    errno = 0;
    EXPECT_EQ(dmabuf_import_endpoint_create(registry_, "@wrong"), nullptr);
    EXPECT_EQ(errno, ENOTTY);
    EXPECT_EQ(backend_.qdmaCloseCalls.load(), closes + 1);
    backend_.infoError = 0;
}

TEST_F(RegistryTest, EndpointOwnsC2hTransferQpair)
{
    resetEndpointTrace();
    auto* endpoint = dmabuf_import_endpoint_create(registry_, "@new");
    ASSERT_NE(endpoint, nullptr);
    struct slash_qdma_qpair_add lastQpair = takeLastQpair();
    EXPECT_EQ(lastQpair.mode, VRTD_QDMA_Q_MODE_MM);
    EXPECT_EQ(lastQpair.dir_mask, VRTD_QDMA_DIR_C2H);
    EXPECT_EQ(lastQpair.mm_channel, VRTD_QDMA_DMABUF_CHANNEL);
    dmabuf_import_endpoint_put(endpoint);
    EXPECT_EQ(backend_.qpairOps,
              (std::vector<std::string>{"open", "info", "add", "start",
                                        "get-fd", "close-fd", "stop", "del",
                                        "close-control"}));
}

TEST_F(RegistryTest, EndpointAcquisitionFailuresUnwindInReverseOrder)
{
    struct FailureCase {
        std::atomic<int> FakeBackend::*error;
        std::vector<std::string> operations;
    } cases[] = {
        {&FakeBackend::qpairAddError, {"open", "info", "add", "close-control"}},
        {&FakeBackend::qpairStartError, {"open", "info", "add", "start", "del", "close-control"}},
        {&FakeBackend::qpairGetFdError, {"open", "info", "add", "start", "get-fd", "stop", "del", "close-control"}},
    };

    resetEndpointTrace();
    for (const auto& test : cases) {
        backend_.*(test.error) = EIO;
        EXPECT_EQ(dmabuf_import_endpoint_create(registry_, "@failed"), nullptr);
        EXPECT_EQ(backend_.qpairOps, test.operations);
        backend_.*(test.error) = 0;
        backend_.qpairOps.clear();
    }
}

TEST_F(RegistryTest, EndpointRetriesDeleteAndRediscoveryDoesNotLeak)
{
    resetEndpointTrace();
    int addCalls = backend_.qpairAddCalls.load();
    int delCalls = backend_.qpairDelCalls.load();
    backend_.qpairStopError = EIO;
    backend_.qpairDelFailures = 2;
    auto* first = dmabuf_import_endpoint_create(registry_, "@first");
    ASSERT_NE(first, nullptr);
    dmabuf_import_endpoint_put(first);
    EXPECT_EQ(backend_.qpairDelCalls.load() - delCalls, 3);

    backend_.qpairStopError = 0;
    auto* second = dmabuf_import_endpoint_create(registry_, "@second");
    ASSERT_NE(second, nullptr);
    dmabuf_import_endpoint_put(second);
    EXPECT_EQ(backend_.qdmaOpenCalls.load(), backend_.qdmaCloseCalls.load());
    EXPECT_EQ(backend_.qpairAddCalls.load() - addCalls, 2);
    EXPECT_EQ(backend_.qpairDelCalls.load() - delCalls, 4);
}

TEST_F(RegistryTest, PersistentDeleteFailureRestoresAdmissionUntilRetry)
{
    backend_.qpairDelFailures = 3;
    errno = 0;
    EXPECT_EQ(dmabuf_registry_prepare_device_removal(registry_, &device_), -1);
    EXPECT_EQ(start(), VRTD_RET_OK);
    dmabuf_registry_revoke_owner(registry_, 1);

    EXPECT_EQ(dmabuf_registry_prepare_device_removal(registry_, &device_), 0);
    dmabuf_registry_cancel_device_removal(registry_, &device_);
    EXPECT_EQ(start(), VRTD_RET_OK);
    dmabuf_registry_revoke_owner(registry_, 1);
}

TEST_F(RegistryTest, FailedRebindMakesRegistrationUnsupported)
{
    ASSERT_EQ(dmabuf_registry_prepare_device_removal(registry_, &device_), 0);
    backend_.qpairAddError = ENOSPC;
    dmabuf_registry_cancel_device_removal(registry_, &device_);
    EXPECT_EQ(start(), VRTD_RET_UNSUPPORTED);
}

TEST_F(RegistryTest, FailedUnbindRestoresRegistrationAdmission)
{
    backend_.qpairDelFailures = 64;
    EXPECT_NE(dmabuf_registry_prepare_device_removal(registry_, &device_), 0);
    backend_.qpairDelFailures = 0;
    EXPECT_NE(start(), VRTD_RET_BUSY);
}

TEST_F(RegistryTest, EndpointRecoversAfterTransientDeleteFailure)
{
    backend_.qpairDelFailures = 64;
    EXPECT_NE(dmabuf_registry_prepare_device_removal(registry_, &device_), 0);
    backend_.qpairDelFailures = 0;
    dmabuf_registry_cancel_device_removal(registry_, &device_);
    EXPECT_EQ(start(), VRTD_RET_OK);
}

/*
 * The daemon really does cancel a thread inside prepare_device_removal().
 * flash_worker_run() runs deferred and normally uncancellable, enables
 * cancellation for the dma-buf quiescence window only, and calls
 * dmabuf_registry_prepare_device_removal() inside it.  That waits for jobs to
 * drain in task_group_wait_for_change(), which blocks in
 * pthread_cond_timedwait(), a cancellation point, while holding the endpoint
 * lifecycle lock.  flash_worker_release_resources() cancels that thread on
 * shutdown and on device teardown.  Without the cleanup handler the lock stays
 * held for the life of the process and every later reset or removal of the
 * device blocks on it forever.
 */
TEST_F(RegistryTest, CancelledPrepareReleasesEndpointLock)
{
    CancelPrepareArgs args{registry_, &device_};
    pthread_t worker;

    backend_.blockQpairDel = true;
    ASSERT_EQ(pthread_create(&worker, nullptr, runCancellablePrepare, &args),
              0);
    waitForBackend([this] { return backend_.qpairDelEntered; },
                   "unbind did not start");
    ASSERT_EQ(pthread_cancel(worker), 0);
    /* Cancellation is disabled across the unbind, so the request stays pending
     * until prepare_device_removal() re-enables it, which is the shape the
     * daemon sees too. */
    {
        std::lock_guard lock(backend_.mutex);
        backend_.allowQpairDel = true;
    }
    backend_.condition.notify_all();

    struct timespec join_deadline;
    ASSERT_EQ(clock_gettime(CLOCK_REALTIME, &join_deadline), 0);
    join_deadline.tv_sec += 3;
    void* retval = nullptr;
    int joined = pthread_timedjoin_np(worker, &retval, &join_deadline);
    backend_.blockQpairDel = false;
    EXPECT_EQ(joined, 0) << "cancelled prepare did not unwind";
    if (joined != 0) {
        /* The endpoint lock is stranded, so leak it rather than hang teardown. */
        device_.dmabuf_import_endpoint = nullptr;
        return;
    }
    ASSERT_EQ(retval, PTHREAD_CANCELED) << "the cancel was never delivered";
    EXPECT_EQ(start(), VRTD_RET_OK);

    /* A held lifecycle lock is only visible through what it blocks, so ask for
     * the removal it would block and give up on it rather than hang. */
    RemovalBarrierContext later{registry_, &device_, -1};
    pthread_t follower;
    ASSERT_EQ(pthread_create(&follower, nullptr, runRemovalBarrier, &later), 0);
    struct timespec follow_deadline;
    ASSERT_EQ(clock_gettime(CLOCK_REALTIME, &follow_deadline), 0);
    follow_deadline.tv_sec += 3;
    if (pthread_timedjoin_np(follower, nullptr, &follow_deadline) != 0) {
        ADD_FAILURE() << "a later removal blocked on the endpoint lock";
        (void)pthread_detach(follower);
        device_.dmabuf_import_endpoint = nullptr;
        return;
    }
    EXPECT_EQ(later.result, 0);
    dmabuf_registry_cancel_device_removal(registry_, &device_);
}

TEST_F(RegistryTest, ConcurrentCancelAndPrepareLeaveConsistentAdmission)
{
    ASSERT_EQ(dmabuf_registry_prepare_device_removal(registry_, &device_), 0);

    backend_.blockQpairAdd = true;
    std::thread canceller([this] {
        dmabuf_registry_cancel_device_removal(registry_, &device_);
    });
    waitForBackend([this] { return backend_.qpairAddEntered; },
                   "rebind did not start");

    /* The second quiesce blocks on the endpoint lifecycle lock the rebind
     * holds, which nothing outside the registry can observe, so whether it
     * gets there before the rebind is released is the scheduler's choice.
     * Both orders have to end with admission and transfer readiness agreeing,
     * which is what is asserted, so neither is forced here. */
    std::thread preparer([this] {
        EXPECT_EQ(dmabuf_registry_prepare_device_removal(registry_, &device_),
                  0);
    });
    /* Let the blocked rebind finish. */
    {
        std::lock_guard lock(backend_.mutex);
        backend_.allowQpairAdd = true;
    }
    backend_.condition.notify_all();
    canceller.join();
    preparer.join();
    backend_.blockQpairAdd = false;

    /* Admission and transfer readiness must agree once both settle. */
    EXPECT_NE(start(), VRTD_RET_UNSUPPORTED);
}

TEST_F(RegistryTest, RegistrationTeardownDoesNotRunQpairOpsUnderRegistryLock)
{
    vrtd_resp_dmabuf_register response{};
    ASSERT_EQ(start(), VRTD_RET_OK);
    ASSERT_EQ(waitForResult(1, &response), VRTD_RET_OK);

    /* Leave the registry slot holding the last endpoint reference. */
    dmabuf_import_endpoint_put(device_.dmabuf_import_endpoint);
    device_.dmabuf_import_endpoint = nullptr;

    backend_.lockProbeRegistry = registry_;
    dmabuf_registry_revoke_owner(registry_, 1);
    auto end = deadline();
    while (std::chrono::steady_clock::now() < end &&
           registry_->slots[response.registration_token.handle].state !=
               DMABUF_REGISTRATION_FREE) {
        dmabuf_registry_maintain(registry_);
        waitForJob();
    }
    backend_.lockProbeRegistry = nullptr;
    EXPECT_EQ(registry_->slots[response.registration_token.handle].state,
              DMABUF_REGISTRATION_FREE);
    EXPECT_FALSE(backend_.registryLockHeldDuringDel.load());
}

TEST_F(RegistryTest, QpairTeardownDoesNotRunUnderTheRegistryLock)
{
    vrtd_resp_dmabuf_register response{};
    ASSERT_EQ(start(), VRTD_RET_OK);
    ASSERT_EQ(waitForResult(1, &response), VRTD_RET_OK);

    /* Leave the registry slot holding the last endpoint reference. */
    dmabuf_import_endpoint_put(device_.dmabuf_import_endpoint);
    device_.dmabuf_import_endpoint = nullptr;
    dmabuf_import_endpoint_put(otherDevice_.dmabuf_import_endpoint);
    otherDevice_.dmabuf_import_endpoint = nullptr;

    backend_.lockProbeRegistry = registry_;
    (void)cleanup_dmabuf_registry(registry_);
    registry_ = nullptr;
    backend_.lockProbeRegistry = nullptr;
    EXPECT_FALSE(backend_.registryLockHeldDuringDel.load());
}

TEST_F(RegistryTest, DescriptorCloseFailureStillDeletesQpair)
{
    resetEndpointTrace();
    backend_.closeFails = true;
    int delCalls = backend_.qpairDelCalls.load();
    auto* endpoint = dmabuf_import_endpoint_create(registry_, "@close-fails");
    ASSERT_NE(endpoint, nullptr);
    dmabuf_import_endpoint_put(endpoint);
    EXPECT_EQ(backend_.qpairDelCalls.load(), delCalls + 1);
}

TEST_F(RegistryTest, BlockedImportDoesNotBlockOwnerRevocation)
{
    backend_.blockImport = true;
    ASSERT_EQ(start(), VRTD_RET_OK);
    waitForBackend([this] { return backend_.importEntered; },
                   "import did not enter backend");

    dmabuf_registry_revoke_owner(registry_, 1);
    EXPECT_EQ(registry_->slots[0].state, DMABUF_REGISTRATION_ABANDONED);
    EXPECT_EQ(registry_->slots[0].owner_conn_id, 0u);

    {
        std::lock_guard lock(backend_.mutex);
        backend_.allowImport = true;
    }
    backend_.condition.notify_all();
    auto end = deadline();
    while (backend_.closeCalls.load() < 2 &&
           std::chrono::steady_clock::now() < end)
        waitForJob();
    EXPECT_GE(backend_.closeCalls, 2);
}

TEST_F(RegistryTest, BlockedMetadataDoesNotBlockOwnerRevocation)
{
    backend_.blockFdSize = true;
    ASSERT_EQ(start(), VRTD_RET_OK);
    waitForBackend([this] { return backend_.fdSizeEntered; },
                   "metadata lookup did not enter backend");

    dmabuf_registry_revoke_owner(registry_, 1);
    EXPECT_EQ(registry_->slots[0].state, DMABUF_REGISTRATION_ABANDONED);
    EXPECT_EQ(registry_->slots[0].owner_conn_id, 0u);

    {
        std::lock_guard lock(backend_.mutex);
        backend_.allowFdSize = true;
    }
    backend_.condition.notify_all();
}

TEST_F(RegistryTest, BlockedCloseDoesNotBlockOwnerRevocation)
{
    ASSERT_EQ(start(), VRTD_RET_OK);
    vrtd_resp_dmabuf_register response{};
    ASSERT_EQ(waitForResult(1, &response), VRTD_RET_OK);
    backend_.blockClose = true;

    dmabuf_registry_revoke_owner(registry_, 1);
    EXPECT_EQ(registry_->slots[0].state, DMABUF_REGISTRATION_CLOSING);
    EXPECT_EQ(registry_->slots[0].owner_conn_id, 0u);
    waitForBackend([this] { return backend_.closeEntered; },
                   "close did not enter backend");
    EXPECT_TRUE(dmabuf_registry_device_has_registrations(
        registry_, &device_));
    {
        std::lock_guard lock(backend_.mutex);
        backend_.allowClose = true;
    }
    backend_.condition.notify_all();
}

TEST_F(RegistryTest, BlockedCloseDoesNotStallAnotherRegistration)
{
    ASSERT_EQ(start(1), VRTD_RET_OK);
    vrtd_resp_dmabuf_register first{};
    ASSERT_EQ(waitForResult(1, &first), VRTD_RET_OK);
    int firstFd = registry_->slots[first.registration_token.handle].buffer_fd;
    ASSERT_GE(firstFd, 0);

    ASSERT_EQ(start(1), VRTD_RET_OK);
    vrtd_resp_dmabuf_register second{};
    ASSERT_EQ(waitForResult(1, &second), VRTD_RET_OK);
    int secondFd = registry_->slots[second.registration_token.handle].buffer_fd;
    ASSERT_GE(secondFd, 0);

    backend_.closeTargetFd = firstFd;
    backend_.blockClose = true;
    dmabuf_registry_revoke_owner(registry_, 1);
    waitForBackend([this] { return backend_.closeEntered; },
                   "first close did not enter backend");
    auto end = deadline();
    while (fcntl(secondFd, F_GETFD) != -1 &&
           std::chrono::steady_clock::now() < end)
        waitForJob();
    EXPECT_EQ(fcntl(secondFd, F_GETFD), -1);
    EXPECT_EQ(errno, EBADF);
    EXPECT_NE(fcntl(firstFd, F_GETFD), -1);

    {
        std::lock_guard lock(backend_.mutex);
        backend_.allowClose = true;
    }
    backend_.condition.notify_all();
}

TEST_F(RegistryTest, BlockedCloseRetainsSessionQuota)
{
    limits_.max_session_registrations = 1;
    registry_->limits.max_session_registrations = 1;
    ASSERT_EQ(start(1), VRTD_RET_OK);
    vrtd_resp_dmabuf_register response{};
    ASSERT_EQ(waitForResult(1, &response), VRTD_RET_OK);
    backend_.blockClose = true;

    dmabuf_registry_revoke_owner(registry_, 1);
    waitForBackend([this] { return backend_.closeEntered; },
                   "quota-retaining close did not enter backend");
    EXPECT_EQ(start(1), VRTD_RET_QUOTA_EXCEEDED);

    {
        std::lock_guard lock(backend_.mutex);
        backend_.allowClose = true;
    }
    backend_.condition.notify_all();
}

TEST_F(RegistryTest, RevokedCompletedImportRetainsSessionQuota)
{
    limits_.max_session_bytes = 4096;
    registry_->limits.max_session_bytes = 4096;
    backend_.blockClose = true;
    ASSERT_EQ(start(1), VRTD_RET_OK);
    waitForImportJobCompletion();

    dmabuf_registry_revoke_owner(registry_, 1);
    EXPECT_EQ(registry_->slots[0].state, DMABUF_REGISTRATION_CLOSING);
    ASSERT_EQ(start(1), VRTD_RET_OK);
    vrtd_resp_dmabuf_register response{};
    EXPECT_EQ(waitForResult(1, &response), VRTD_RET_QUOTA_EXCEEDED);

    {
        std::lock_guard lock(backend_.mutex);
        backend_.allowClose = true;
    }
    backend_.condition.notify_all();
}

TEST_F(RegistryTest, TicketsCorrelateConcurrentSameOwnerImports)
{
    int firstFd = fcntl(exportFd_, F_DUPFD_CLOEXEC, 0);
    int secondFd = fcntl(exportFd_, F_DUPFD_CLOEXEC, 0);
    ASSERT_GE(firstFd, 0);
    ASSERT_GE(secondFd, 0);
    dmabuf_registry_ticket firstTicket{};
    dmabuf_registry_ticket secondTicket{};
    ASSERT_EQ(dmabuf_registry_register_start(
                  registry_, &device_, 1, kOwnerUid, firstFd, 0, 1024,
                  &firstTicket),
              VRTD_RET_OK);
    ASSERT_EQ(dmabuf_registry_register_start(
                  registry_, &device_, 1, kOwnerUid, secondFd, 1024, 1024,
                  &secondTicket),
              VRTD_RET_OK);
    backend_.expectedCloses += 2;
    submittedJobs_ += 2;
    EXPECT_NE(firstTicket.handle, secondTicket.handle);

    vrtd_resp_dmabuf_register second{};
    bool done = false;
    auto end = deadline();
    while (!done && std::chrono::steady_clock::now() < end) {
        ASSERT_EQ(dmabuf_registry_register_poll(
                      registry_, 1, secondTicket, &done, &second), VRTD_RET_OK);
        waitForJob();
    }
    ASSERT_TRUE(done);
    vrtd_resp_dmabuf_register first{};
    done = false;
    end = deadline();
    while (!done && std::chrono::steady_clock::now() < end) {
        ASSERT_EQ(dmabuf_registry_register_poll(
                      registry_, 1, firstTicket, &done, &first), VRTD_RET_OK);
        waitForJob();
    }
    ASSERT_TRUE(done);
    EXPECT_EQ(first.registration_token.handle, firstTicket.handle);
    EXPECT_EQ(second.registration_token.handle, secondTicket.handle);
    dmabuf_registry_revoke_owner(registry_, 1);
}

TEST_F(RegistryTest, WrongOwnerPollDoesNotConsumeRegistration)
{
    backend_.blockFdSize = true;
    ASSERT_EQ(start(11), VRTD_RET_OK);
    dmabuf_registry_ticket ticket = lastTicket_;
    waitForBackend([this] { return backend_.fdSizeEntered; },
                   "metadata lookup did not enter backend");

    bool done = false;
    vrtd_resp_dmabuf_register response{};
    EXPECT_EQ(dmabuf_registry_register_poll(
                  registry_, 12, ticket, &done, &response),
              VRTD_RET_STALE_REGISTRATION_TOKEN);
    EXPECT_TRUE(done);

    {
        std::lock_guard lock(backend_.mutex);
        backend_.allowFdSize = true;
    }
    backend_.condition.notify_all();
    EXPECT_EQ(waitForTicket(11, ticket, &response), VRTD_RET_OK);
    EXPECT_EQ(unregisterBuffer(11, response.registration_token), VRTD_RET_OK);
}

TEST_F(RegistryTest, DuplicateUnregisterDoesNotConsumeFirstCompletion)
{
    ASSERT_EQ(start(11), VRTD_RET_OK);
    vrtd_resp_dmabuf_register response{};
    ASSERT_EQ(waitForResult(11, &response), VRTD_RET_OK);

    dmabuf_registry_ticket firstTicket{};
    ASSERT_EQ(dmabuf_registry_unregister_start(
                  registry_, 11, response.registration_token, &firstTicket),
              VRTD_RET_OK);
    dmabuf_registry_ticket duplicateTicket{};
    EXPECT_EQ(dmabuf_registry_unregister_start(
                  registry_, 11, response.registration_token, &duplicateTicket),
              VRTD_RET_STALE_REGISTRATION_TOKEN);

    auto end = deadline();
    while (std::chrono::steady_clock::now() < end) {
        bool done = false;
        uint16_t result = dmabuf_registry_unregister_poll(
            registry_, 11, firstTicket, &done);
        ASSERT_EQ(result, VRTD_RET_OK);
        if (done)
            return;
        waitForJob();
    }
    FAIL() << "first unregister did not complete";
}

TEST_F(RegistryTest, ConcurrentMetadataCannotOvercommitByteQuota)
{
    ASSERT_EQ(updateQuotas(2, 4096), 0);
    int firstFd = fcntl(exportFd_, F_DUPFD_CLOEXEC, 0);
    int secondFd = fcntl(exportFd_, F_DUPFD_CLOEXEC, 0);
    ASSERT_GE(firstFd, 0);
    ASSERT_GE(secondFd, 0);
    dmabuf_registry_ticket firstTicket{};
    dmabuf_registry_ticket secondTicket{};
    ASSERT_EQ(dmabuf_registry_register_start(
                  registry_, &device_, 1, kOwnerUid, firstFd, 0, 4096,
                  &firstTicket),
              VRTD_RET_OK);
    ASSERT_EQ(dmabuf_registry_register_start(
                  registry_, &device_, 1, kOwnerUid, secondFd, 0, 4096,
                  &secondTicket),
              VRTD_RET_OK);
    backend_.expectedCloses += 2;

    vrtd_resp_dmabuf_register firstResponse{};
    vrtd_resp_dmabuf_register secondResponse{};
    uint16_t firstResult = waitForTicket(1, firstTicket, &firstResponse);
    uint16_t secondResult = waitForTicket(1, secondTicket, &secondResponse);
    EXPECT_TRUE(
        (firstResult == VRTD_RET_OK &&
         secondResult == VRTD_RET_QUOTA_EXCEEDED) ||
        (firstResult == VRTD_RET_QUOTA_EXCEEDED &&
         secondResult == VRTD_RET_OK));

    const vrtd_dmabuf_registration_token registrationToken =
        firstResult == VRTD_RET_OK ? firstResponse.registration_token
                                   : secondResponse.registration_token;
    EXPECT_EQ(unregisterBuffer(1, registrationToken), VRTD_RET_OK);
}

TEST_F(RegistryTest, SimultaneousStartsRespectObjectQuota)
{
    constexpr int requestCount = 16;
    constexpr uint32_t objectLimit = 4;
    ASSERT_EQ(updateQuotas(objectLimit, limits_.max_session_bytes), 0);
    std::array<uint16_t, requestCount> results{};
    std::array<dmabuf_registry_ticket, requestCount> tickets{};
    std::array<int, requestCount> fds{};
    std::vector<std::thread> threads;
    std::mutex startMutex;
    std::condition_variable startCondition;
    bool startNow = false;

    for (int i = 0; i < requestCount; i++) {
        fds[i] = fcntl(exportFd_, F_DUPFD_CLOEXEC, 0);
        ASSERT_GE(fds[i], 0);
        threads.emplace_back([&, i] {
            {
                std::unique_lock lock(startMutex);
                startCondition.wait(lock, [&] { return startNow; });
            }
            results[i] = dmabuf_registry_register_start(
                registry_, &device_, 1, kOwnerUid, fds[i], 0, 4096,
                &tickets[i]);
        });
    }
    {
        std::lock_guard lock(startMutex);
        startNow = true;
    }
    startCondition.notify_all();
    for (auto& thread : threads)
        thread.join();

    uint32_t admitted = 0;
    std::vector<vrtd_dmabuf_registration_token> registrationTokens;
    for (int i = 0; i < requestCount; i++) {
        if (results[i] != VRTD_RET_OK) {
            EXPECT_EQ(results[i], VRTD_RET_QUOTA_EXCEEDED);
            close(fds[i]);
            continue;
        }
        admitted++;
        backend_.expectedCloses++;
        vrtd_resp_dmabuf_register response{};
        ASSERT_EQ(waitForTicket(1, tickets[i], &response), VRTD_RET_OK);
        registrationTokens.push_back(response.registration_token);
    }
    EXPECT_EQ(admitted, objectLimit);
    for (const auto registrationToken : registrationTokens)
        EXPECT_EQ(unregisterBuffer(1, registrationToken), VRTD_RET_OK);
}

TEST_F(RegistryTest, FailedImportReleasesQuotaForRetry)
{
    ASSERT_EQ(updateQuotas(1, 4096), 0);
    backend_.importError = EIO;
    ASSERT_EQ(start(1), VRTD_RET_OK);
    vrtd_resp_dmabuf_register response{};
    EXPECT_EQ(waitForResult(1, &response), VRTD_RET_INTERNAL_ERROR);

    backend_.importError = 0;
    ASSERT_EQ(start(1), VRTD_RET_OK);
    ASSERT_EQ(waitForResult(1, &response), VRTD_RET_OK);
    EXPECT_EQ(unregisterBuffer(1, response.registration_token), VRTD_RET_OK);
}

TEST_F(RegistryTest, InvalidQuotaUpdateLeavesPreviousLimitsActive)
{
    ASSERT_EQ(updateQuotas(1, 4096), 0);
    errno = 0;
    EXPECT_EQ(dmabuf_registry_update_quotas(
                  registry_, 0, 8192, 1, 4096), -1);
    EXPECT_EQ(errno, EINVAL);
    errno = 0;
    EXPECT_EQ(dmabuf_registry_update_quotas(
                  registry_, VRTD_DMABUF_MAX_REGISTRATIONS + 1, 8192, 1, 4096),
              -1);
    EXPECT_EQ(errno, EINVAL);
    errno = 0;
    EXPECT_EQ(dmabuf_registry_update_quotas(
                  registry_, 2, 0, 1, 4096), -1);
    EXPECT_EQ(errno, EINVAL);

    ASSERT_EQ(start(1), VRTD_RET_OK);
    EXPECT_EQ(start(1), VRTD_RET_QUOTA_EXCEEDED);
    vrtd_resp_dmabuf_register response{};
    ASSERT_EQ(waitForResult(1, &response), VRTD_RET_OK);
    EXPECT_EQ(unregisterBuffer(1, response.registration_token), VRTD_RET_OK);
}

TEST_F(RegistryTest, PendingRevocationStalesTicketAndEventuallyReleasesQuota)
{
    ASSERT_EQ(updateQuotas(1, 4096), 0);
    backend_.blockFdSize = true;
    ASSERT_EQ(start(1), VRTD_RET_OK);
    dmabuf_registry_ticket revokedTicket = lastTicket_;
    waitForBackend([this] { return backend_.fdSizeEntered; },
                   "metadata lookup did not enter backend");

    dmabuf_registry_revoke_owner(registry_, 1);
    bool done = false;
    vrtd_resp_dmabuf_register response{};
    EXPECT_EQ(dmabuf_registry_register_poll(
                  registry_, 1, revokedTicket, &done, &response),
              VRTD_RET_STALE_REGISTRATION_TOKEN);
    EXPECT_TRUE(done);
    EXPECT_EQ(start(1), VRTD_RET_QUOTA_EXCEEDED);

    {
        std::lock_guard lock(backend_.mutex);
        backend_.allowFdSize = true;
    }
    backend_.condition.notify_all();
    auto end = deadline();
    while (std::chrono::steady_clock::now() < end) {
        dmabuf_registry_maintain(registry_);
        if (start(1) == VRTD_RET_OK) {
            ASSERT_EQ(waitForResult(1, &response), VRTD_RET_OK);
            EXPECT_EQ(unregisterBuffer(1, response.registration_token), VRTD_RET_OK);
            return;
        }
        waitForJob();
    }
    FAIL() << "revoked registration did not release quota";
}

TEST_F(RegistryTest, UnschedulableCloseRetainsQuotaUntilCleanupCanRun)
{
    ASSERT_EQ(updateQuotas(1, 4096), 0);
    ASSERT_EQ(start(1), VRTD_RET_OK);
    vrtd_resp_dmabuf_register response{};
    ASSERT_EQ(waitForResult(1, &response), VRTD_RET_OK);
    backend_.threadCreateFails = true;

    dmabuf_registry_revoke_owner(registry_, 1);
    EXPECT_EQ(registry_->slots[0].state, DMABUF_REGISTRATION_IDLE);
    EXPECT_EQ(start(1), VRTD_RET_QUOTA_EXCEEDED);

    backend_.threadCreateFails = false;
    auto end = deadline();
    while (std::chrono::steady_clock::now() < end) {
        dmabuf_registry_maintain(registry_);
        if (start(1) == VRTD_RET_OK) {
            ASSERT_EQ(waitForResult(1, &response), VRTD_RET_OK);
            EXPECT_EQ(unregisterBuffer(1, response.registration_token), VRTD_RET_OK);
            return;
        }
        waitForJob();
    }
    FAIL() << "unschedulable close did not release quota";
}

TEST_F(RegistryTest, UnregisterCanRetryAfterCloseThreadFailure)
{
    ASSERT_EQ(start(1), VRTD_RET_OK);
    vrtd_resp_dmabuf_register response{};
    ASSERT_EQ(waitForResult(1, &response), VRTD_RET_OK);
    backend_.threadCreateFails = true;

    dmabuf_registry_ticket ticket{};
    EXPECT_EQ(dmabuf_registry_unregister_start(
                  registry_, 1, response.registration_token, &ticket),
              VRTD_RET_BUSY);

    backend_.threadCreateFails = false;
    EXPECT_EQ(unregisterBuffer(1, response.registration_token), VRTD_RET_OK);
}

TEST_F(RegistryTest, QuotaReductionRejectsPendingOversizedObjectAndReleasesIt)
{
    backend_.blockFdSize = true;
    ASSERT_EQ(start(1), VRTD_RET_OK);
    dmabuf_registry_ticket ticket = lastTicket_;
    waitForBackend([this] { return backend_.fdSizeEntered; },
                   "metadata lookup did not enter backend");
    ASSERT_EQ(updateQuotas(1, 2048), 0);

    {
        std::lock_guard lock(backend_.mutex);
        backend_.allowFdSize = true;
    }
    backend_.condition.notify_all();
    vrtd_resp_dmabuf_register response{};
    EXPECT_EQ(waitForTicket(1, ticket, &response), VRTD_RET_QUOTA_EXCEEDED);

    ASSERT_EQ(updateQuotas(1, 4096), 0);
    auto end = deadline();
    while (std::chrono::steady_clock::now() < end) {
        dmabuf_registry_maintain(registry_);
        if (start(1) == VRTD_RET_OK) {
            ASSERT_EQ(waitForResult(1, &response), VRTD_RET_OK);
            EXPECT_EQ(unregisterBuffer(1, response.registration_token), VRTD_RET_OK);
            return;
        }
        waitForJob();
    }
    FAIL() << "quota rejection did not release registration";
}

TEST_F(RegistryTest, CompletedImportRevocationClosesAsynchronously)
{
    backend_.blockClose = true;
    ASSERT_EQ(start(), VRTD_RET_OK);
    waitForImportJobCompletion();

    dmabuf_registry_revoke_owner(registry_, 1);
    EXPECT_EQ(registry_->slots[0].state, DMABUF_REGISTRATION_CLOSING);
    waitForBackend([this] { return backend_.closeEntered; },
                   "revocation close did not enter backend");
    {
        std::lock_guard lock(backend_.mutex);
        backend_.allowClose = true;
    }
    backend_.condition.notify_all();
}

TEST_F(RegistryTest, OrphanCloseRetriesAfterThreadCreationFailure)
{
    ASSERT_EQ(start(), VRTD_RET_OK);
    vrtd_resp_dmabuf_register response{};
    ASSERT_EQ(waitForResult(1, &response), VRTD_RET_OK);
    int importedFd = registry_->slots[0].buffer_fd;
    ASSERT_GE(importedFd, 0);
    int threadCreateCalls = backend_.threadCreateCalls.load();
    backend_.threadCreateFails = true;

    dmabuf_registry_revoke_owner(registry_, 1);
    EXPECT_EQ(registry_->slots[0].state, DMABUF_REGISTRATION_IDLE);
    EXPECT_EQ(registry_->slots[0].owner_conn_id, 0u);
    EXPECT_GT(backend_.threadCreateCalls.load(), threadCreateCalls);
    backend_.threadCreateFails = false;
    auto end = deadline();
    while (registry_->slots[0].state != DMABUF_REGISTRATION_FREE &&
           std::chrono::steady_clock::now() < end) {
        dmabuf_registry_maintain(registry_);
        waitForJob();
    }

    EXPECT_EQ(registry_->slots[0].state, DMABUF_REGISTRATION_FREE);
    EXPECT_EQ(fcntl(importedFd, F_GETFD), -1);
    EXPECT_EQ(errno, EBADF);
}

TEST_F(RegistryTest, CompletedUnpolledImportRetriesCloseTaskCreation)
{
    ASSERT_EQ(start(), VRTD_RET_OK);
    waitForImportJobCompletion();
    int threadCreateCalls = backend_.threadCreateCalls.load();
    backend_.threadCreateFails = true;

    dmabuf_registry_revoke_owner(registry_, 1);
    auto end = deadline();
    while (backend_.threadCreateCalls.load() == threadCreateCalls &&
        std::chrono::steady_clock::now() < end) {
        dmabuf_registry_maintain(registry_);
        waitForJob();
    }
    EXPECT_GT(backend_.threadCreateCalls.load(), threadCreateCalls);
    backend_.threadCreateFails = false;
    end = deadline();
    while (registry_->slots[0].state != DMABUF_REGISTRATION_FREE &&
           std::chrono::steady_clock::now() < end) {
        dmabuf_registry_maintain(registry_);
        waitForJob();
    }

    EXPECT_EQ(registry_->slots[0].state, DMABUF_REGISTRATION_FREE);
}

TEST_F(RegistryTimeoutTest, DeviceRevocationAbandonsBlockedImport)
{
    backend_.blockImport = true;
    ASSERT_EQ(start(1, 0, 4096, &device_), VRTD_RET_OK);
    waitForBackend([this] { return backend_.importEntered; },
                   "device-revoked import did not enter backend");
    dmabuf_registry_revoke_device(registry_, &device_);
    EXPECT_EQ(registry_->slots[0].state, DMABUF_REGISTRATION_ABANDONED);
}

TEST_F(RegistryTimeoutTest, DeviceCleanupWhileImportBlockedRetainsEndpointLifetime)
{
    auto* target = static_cast<device*>(calloc(1, sizeof(device)));
    ASSERT_NE(target, nullptr);
    target->path = strdup("@ephemeral");
    target->buffers = buffer_ptr_array_init();
    target->dmabuf_registry = registry_;
    target->dmabuf_import_endpoint =
        dmabuf_import_endpoint_create(registry_, "@ephemeral");
    ASSERT_NE(target->dmabuf_import_endpoint, nullptr);
    int closesBefore = backend_.qdmaCloseCalls.load();

    backend_.blockImport = true;
    ASSERT_EQ(start(1, 0, 4096, target), VRTD_RET_OK);
    waitForBackend([this] { return backend_.importEntered; },
                   "device cleanup import did not enter backend");

    cleanup_device(target);
    EXPECT_EQ(backend_.qdmaCloseCalls.load(), closesBefore);

    {
        std::lock_guard lock(backend_.mutex);
        backend_.allowImport = true;
    }
    backend_.condition.notify_all();
    waitForBackend([this] {
        return backend_.activeImports.load() == 0;
    }, "device cleanup import did not finish");
    auto end = deadline();
    while (backend_.qdmaCloseCalls.load() == closesBefore &&
           std::chrono::steady_clock::now() < end) {
        dmabuf_registry_maintain(registry_);
        waitForJob();
    }
    EXPECT_EQ(backend_.qdmaCloseCalls.load(), closesBefore + 1);
}

TEST_F(RegistryTest, DeviceRemovalBarrierDrainsLiveRegistration)
{
    ASSERT_EQ(start(1, 0, 4096, &device_), VRTD_RET_OK);
    vrtd_resp_dmabuf_register response{};
    ASSERT_EQ(waitForResult(1, &response), VRTD_RET_OK);

    EXPECT_EQ(dmabuf_registry_prepare_device_removal(
                  registry_, &device_), 0);
    EXPECT_EQ(registry_->slots[response.registration_token.handle].state,
              DMABUF_REGISTRATION_FREE);
    EXPECT_EQ(unregisterBuffer(1, response.registration_token),
              VRTD_RET_STALE_REGISTRATION_TOKEN);
    EXPECT_EQ(start(1, 0, 4096, &device_), VRTD_RET_BUSY);
}

TEST_F(RegistryTest, CancelledRemovalBarrierDoesNotStrandTaskGroupLock)
{
    backend_.blockImport = true;
    ASSERT_EQ(start(1, 0, 4096, &device_), VRTD_RET_OK);
    waitForBackend([this] { return backend_.importEntered; },
                   "cancelled removal import did not enter backend");

    RemovalBarrierContext context{registry_, &device_, 0};
    pthread_t thread;
    ASSERT_EQ(pthread_create(&thread, nullptr, runRemovalBarrier, &context), 0);
    auto end = deadline();
    vrtd_resp_dmabuf_register response{};
    uint16_t pollResult = VRTD_RET_OK;
    while (pollResult != VRTD_RET_STALE_REGISTRATION_TOKEN &&
           std::chrono::steady_clock::now() < end) {
        bool done = false;
        pollResult = dmabuf_registry_register_poll(
            registry_, 1, lastTicket_, &done, &response);
        waitForJob();
    }
    ASSERT_EQ(pollResult, VRTD_RET_STALE_REGISTRATION_TOKEN);
    ASSERT_EQ(pthread_cancel(thread), 0);
    void* threadResult = nullptr;
    ASSERT_EQ(pthread_join(thread, &threadResult), 0);
    ASSERT_EQ(threadResult, PTHREAD_CANCELED);
    EXPECT_EQ(start(2, 0, 4096, &device_), VRTD_RET_OK);

    {
        std::lock_guard lock(backend_.mutex);
        backend_.allowImport = true;
    }
    backend_.condition.notify_all();
    waitForBackend([this] { return backend_.activeImports.load() == 0; },
                   "import could not finish after barrier cancellation");
}

TEST_F(RegistryTest, DeviceBusyProbeDoesNotRevokeRegistration)
{
    ASSERT_EQ(start(1, 0, 4096, &device_), VRTD_RET_OK);
    vrtd_resp_dmabuf_register response{};
    ASSERT_EQ(waitForResult(1, &response), VRTD_RET_OK);

    EXPECT_TRUE(dmabuf_registry_device_has_registrations(
        registry_, &device_));
    EXPECT_EQ(unregisterBuffer(1, response.registration_token), VRTD_RET_OK);
    EXPECT_FALSE(dmabuf_registry_device_has_registrations(
        registry_, &device_));
}

TEST_F(RegistryTimeoutTest, DeviceRemovalBarrierRejectsBlockedImport)
{
    backend_.blockImport = true;
    ASSERT_EQ(start(1, 0, 4096, &device_), VRTD_RET_OK);
    waitForBackend([this] { return backend_.importEntered; },
                   "removal import did not enter backend");

    errno = 0;
    EXPECT_EQ(dmabuf_registry_prepare_device_removal(
                  registry_, &device_), -1);
    EXPECT_EQ(errno, ETIMEDOUT);
    EXPECT_EQ(start(2, 0, 4096, &device_), VRTD_RET_OK);

    {
        std::lock_guard lock(backend_.mutex);
        backend_.allowImport = true;
    }
    backend_.condition.notify_all();
    auto end = deadline();
    while (std::chrono::steady_clock::now() < end) {
        if (dmabuf_registry_prepare_device_removal(
                registry_, &device_) == 0)
            return;
        waitForJob();
    }
    FAIL() << "device removal barrier did not drain after import release";
}

TEST_F(RegistryTest, DeviceRemovalBarrierIgnoresOtherDeviceImport)
{
    backend_.blockImport = true;
    ASSERT_EQ(start(1, 0, 4096, &otherDevice_), VRTD_RET_OK);
    waitForBackend([this] { return backend_.importEntered; },
                   "other-device import did not enter backend");

    EXPECT_EQ(dmabuf_registry_prepare_device_removal(
                  registry_, &device_), 0);

    {
        std::lock_guard lock(backend_.mutex);
        backend_.allowImport = true;
    }
    backend_.condition.notify_all();
}

TEST_F(RegistryTest, RegistrationTokenIsOwnerAndGenerationScoped)
{
    ASSERT_EQ(start(11), VRTD_RET_OK);
    vrtd_resp_dmabuf_register response{};
    ASSERT_EQ(waitForResult(11, &response), VRTD_RET_OK);
    EXPECT_EQ(unregisterBuffer(12, response.registration_token),
              VRTD_RET_STALE_REGISTRATION_TOKEN);
    auto wrongGeneration = response.registration_token;
    wrongGeneration.generation++;
    EXPECT_EQ(unregisterBuffer(11, wrongGeneration),
              VRTD_RET_STALE_REGISTRATION_TOKEN);
    auto badReserved = response.registration_token;
    badReserved.reserved = 1;
    EXPECT_EQ(unregisterBuffer(11, badReserved),
              VRTD_RET_STALE_REGISTRATION_TOKEN);
    EXPECT_EQ(unregisterBuffer(11, response.registration_token),
              VRTD_RET_OK);
}

TEST_F(RegistryTest, CloseFailureStillRetiresRegistrationToken)
{
    ASSERT_EQ(start(), VRTD_RET_OK);
    vrtd_resp_dmabuf_register response{};
    ASSERT_EQ(waitForResult(1, &response), VRTD_RET_OK);
    backend_.closeFails = true;
    EXPECT_EQ(unregisterBuffer(1, response.registration_token),
              VRTD_RET_INTERNAL_ERROR);
    EXPECT_EQ(registry_->slots[0].state, DMABUF_REGISTRATION_FREE);
    EXPECT_EQ(unregisterBuffer(1, response.registration_token),
              VRTD_RET_STALE_REGISTRATION_TOKEN);
    backend_.closeFails = false;
}

TEST_F(RegistryTest, GenerationExhaustionRetiresSlot)
{
    registry_->slots[0].generation = UINT64_MAX;
    ASSERT_EQ(start(), VRTD_RET_OK);
    vrtd_resp_dmabuf_register response{};
    ASSERT_EQ(waitForResult(1, &response), VRTD_RET_OK);
    ASSERT_EQ(unregisterBuffer(1, response.registration_token),
              VRTD_RET_OK);
    EXPECT_EQ(registry_->slots[0].state, DMABUF_REGISTRATION_RETIRED);

    ASSERT_EQ(start(), VRTD_RET_OK);
    ASSERT_EQ(waitForResult(1, &response), VRTD_RET_OK);
    EXPECT_EQ(response.registration_token.handle, 1u);
}

TEST_F(RegistryTest, RejectsInvalidRanges)
{
    vrtd_resp_dmabuf_register response{};

    ASSERT_EQ(start(1, 4096, 1), VRTD_RET_OK);
    EXPECT_EQ(waitForResult(1, &response), VRTD_RET_INVALID_ARGUMENT);
    ASSERT_EQ(start(1, UINT64_MAX, 2), VRTD_RET_OK);
    EXPECT_EQ(waitForResult(1, &response), VRTD_RET_INVALID_ARGUMENT);
    EXPECT_EQ(start(1, 0, 0), VRTD_RET_INVALID_ARGUMENT);
}

struct ErrorCase {
    int error;
    uint16_t expected;
};

class RegistryImportErrorTest : public RegistryTest,
                                public testing::WithParamInterface<ErrorCase> {};

TEST_P(RegistryImportErrorTest, MapsImportErrors)
{
    backend_.importError = GetParam().error;
    ASSERT_EQ(start(), VRTD_RET_OK);
    vrtd_resp_dmabuf_register response{};
    EXPECT_EQ(waitForResult(1, &response), GetParam().expected);
    EXPECT_EQ(registry_->slots[0].state, DMABUF_REGISTRATION_FREE);
}

INSTANTIATE_TEST_SUITE_P(
    ImportErrors, RegistryImportErrorTest,
    testing::Values(ErrorCase{EINVAL, VRTD_RET_INVALID_ARGUMENT},
                    ErrorCase{EBADF, VRTD_RET_INVALID_ARGUMENT},
                    ErrorCase{E2BIG, VRTD_RET_INVALID_ARGUMENT},
                    ErrorCase{EOVERFLOW, VRTD_RET_INVALID_ARGUMENT},
                    ErrorCase{EOPNOTSUPP, VRTD_RET_UNSUPPORTED},
                    ErrorCase{ENOTTY, VRTD_RET_UNSUPPORTED},
                    ErrorCase{ENOSYS, VRTD_RET_UNSUPPORTED},
                    ErrorCase{ENODEV, VRTD_RET_NOEXIST},
                    ErrorCase{ENOENT, VRTD_RET_NOEXIST},
                    ErrorCase{ENXIO, VRTD_RET_NOEXIST},
                    ErrorCase{EAGAIN, VRTD_RET_BUSY},
                    ErrorCase{ENOMEM, VRTD_RET_BUSY},
                    ErrorCase{ENOSPC, VRTD_RET_BUSY},
                    ErrorCase{EMFILE, VRTD_RET_BUSY},
                    ErrorCase{ENFILE, VRTD_RET_BUSY},
                    ErrorCase{EIO, VRTD_RET_INTERNAL_ERROR}));

TEST_F(RegistryTest, EnforcesObjectAndByteQuotas)
{
    for (uint32_t i = 0; i < limits_.max_session_registrations; i++) {
        ASSERT_EQ(start(1, 0, 1), VRTD_RET_OK);
        vrtd_resp_dmabuf_register response{};
        ASSERT_EQ(waitForResult(1, &response), VRTD_RET_OK);
    }
    EXPECT_EQ(start(1, 0, 1), VRTD_RET_QUOTA_EXCEEDED);
    EXPECT_EQ(start(2, 0, 1), VRTD_RET_OK);
}

/*
 * One process per registration is a normal shape, so a per-user default is also
 * a limit on how many processes one user can run. Nothing but the pool may
 * refuse them, and the refusal when the pool does run out says the pool is what
 * ran out.
 */
TEST_F(RegistryTest, DefaultQuotasLetOneUserFillThePool)
{
    ASSERT_EQ(dmabuf_registry_update_quotas(
                  registry_, VRTD_DMABUF_DEFAULT_SESSION_REGISTRATIONS,
                  VRTD_DMABUF_DEFAULT_SESSION_BYTES,
                  VRTD_DMABUF_DEFAULT_USER_REGISTRATIONS,
                  VRTD_DMABUF_DEFAULT_USER_BYTES), 0);

    for (uint32_t i = 0; i < VRTD_DMABUF_MAX_REGISTRATIONS; i++) {
        /* A connection each, so the per-session limit is never the one tested. */
        uint64_t owner = i + 1;
        ASSERT_EQ(start(owner, 0, 4096), VRTD_RET_OK) << "registration " << i;
        vrtd_resp_dmabuf_register response{};
        ASSERT_EQ(waitForResult(owner, &response), VRTD_RET_OK)
            << "registration " << i;
    }

    EXPECT_EQ(start(VRTD_DMABUF_MAX_REGISTRATIONS + 1, 0, 4096),
              VRTD_RET_BUSY);
}

TEST_F(RegistryTest, UpdatedQuotasApplyToFutureRegistrations)
{
    ASSERT_EQ(start(1), VRTD_RET_OK);
    vrtd_resp_dmabuf_register response{};
    ASSERT_EQ(waitForResult(1, &response), VRTD_RET_OK);

    ASSERT_EQ(updateQuotas(1, 8192), 0);
    EXPECT_EQ(start(1), VRTD_RET_QUOTA_EXCEEDED);

    ASSERT_EQ(updateQuotas(2, 4096), 0);
    ASSERT_EQ(start(1), VRTD_RET_OK);
    EXPECT_EQ(waitForResult(1, &response), VRTD_RET_QUOTA_EXCEEDED);
}

TEST_F(RegistryTest, ByteQuotaRejectsFirstByteBeyondLimit)
{
    ASSERT_EQ(start(1), VRTD_RET_OK);
    vrtd_resp_dmabuf_register response{};
    ASSERT_EQ(waitForResult(1, &response), VRTD_RET_OK);
    ASSERT_EQ(response.exported_size, 4096u);

    /* One byte short of room for a second export of the same size. */
    ASSERT_EQ(updateQuotas(4, 8191), 0);
    ASSERT_EQ(start(1), VRTD_RET_OK);
    EXPECT_EQ(waitForResult(1, &response), VRTD_RET_QUOTA_EXCEEDED);

    ASSERT_EQ(updateQuotas(4, 8192), 0);
    ASSERT_EQ(start(1), VRTD_RET_OK);
    EXPECT_EQ(waitForResult(1, &response), VRTD_RET_OK);
    EXPECT_EQ(unregisterBuffer(1, response.registration_token), VRTD_RET_OK);
}

TEST_F(RegistryTest, ByteQuotaHoldsAfterLimitLoweredBelowCharge)
{
    for (int i = 0; i < 2; i++) {
        ASSERT_EQ(start(1), VRTD_RET_OK);
        vrtd_resp_dmabuf_register response{};
        ASSERT_EQ(waitForResult(1, &response), VRTD_RET_OK);
    }

    /* Lowering the limit under what is already charged must not leave a
     * negative allowance that wraps into an unlimited one. */
    ASSERT_EQ(updateQuotas(4, 4096), 0);
    ASSERT_EQ(start(1), VRTD_RET_OK);
    vrtd_resp_dmabuf_register response{};
    EXPECT_EQ(waitForResult(1, &response), VRTD_RET_QUOTA_EXCEEDED);
}

TEST_F(RegistryTest, ByteQuotaRejectsOverflowingCharge)
{
    uint64_t handles[2] = {0, 0};
    for (uint64_t& handle : handles) {
        ASSERT_EQ(start(1), VRTD_RET_OK);
        vrtd_resp_dmabuf_register response{};
        ASSERT_EQ(waitForResult(1, &response), VRTD_RET_OK);
        handle = response.registration_token.handle;
    }

    /* Charges that sum past the width of the counter must not wrap back into
     * a small total that then looks like plenty of headroom. */
    registry_->slots[handles[0]].exported_size = UINT64_MAX;
    registry_->slots[handles[1]].exported_size = 2;
    ASSERT_EQ(updateQuotas(4, UINT64_MAX), 0);

    ASSERT_EQ(start(1), VRTD_RET_OK);
    vrtd_resp_dmabuf_register response{};
    EXPECT_EQ(waitForResult(1, &response), VRTD_RET_QUOTA_EXCEEDED);
}

TEST_F(RegistryTest, ObjectQuotaIsChargedToTheUserAcrossConnections)
{
    ASSERT_EQ(dmabuf_registry_update_quotas(
                  registry_, 4, limits_.max_session_bytes, 2, UINT64_MAX), 0);

    ASSERT_EQ(start(1), VRTD_RET_OK);
    vrtd_resp_dmabuf_register first{};
    ASSERT_EQ(waitForResult(1, &first), VRTD_RET_OK);
    ASSERT_EQ(start(2), VRTD_RET_OK);
    vrtd_resp_dmabuf_register second{};
    ASSERT_EQ(waitForResult(2, &second), VRTD_RET_OK);

    /* Two connections of one user have spent that user's whole allowance even
     * though neither is near its own session limit. */
    EXPECT_EQ(start(3), VRTD_RET_QUOTA_EXCEEDED);

    /* Another user still gets in, which is what the per-user limit is for. */
    ASSERT_EQ(start(4, 0, 4096, nullptr, kOtherUid), VRTD_RET_OK);
    vrtd_resp_dmabuf_register other{};
    EXPECT_EQ(waitForResult(4, &other), VRTD_RET_OK);
}

TEST_F(RegistryTest, ByteQuotaIsChargedToTheUserAcrossConnections)
{
    ASSERT_EQ(dmabuf_registry_update_quotas(
                  registry_, 4, limits_.max_session_bytes,
                  VRTD_DMABUF_MAX_REGISTRATIONS, 8192), 0);

    ASSERT_EQ(start(1), VRTD_RET_OK);
    vrtd_resp_dmabuf_register first{};
    ASSERT_EQ(waitForResult(1, &first), VRTD_RET_OK);
    ASSERT_EQ(start(2), VRTD_RET_OK);
    vrtd_resp_dmabuf_register second{};
    ASSERT_EQ(waitForResult(2, &second), VRTD_RET_OK);

    ASSERT_EQ(start(3), VRTD_RET_OK);
    vrtd_resp_dmabuf_register third{};
    EXPECT_EQ(waitForResult(3, &third), VRTD_RET_QUOTA_EXCEEDED);

    ASSERT_EQ(start(4, 0, 4096, nullptr, kOtherUid), VRTD_RET_OK);
    vrtd_resp_dmabuf_register other{};
    EXPECT_EQ(waitForResult(4, &other), VRTD_RET_OK);
}

TEST_F(RegistryTest, GlobalSlotExhaustionReturnsBusy)
{
    for (uint32_t i = 0; i < VRTD_DMABUF_MAX_REGISTRATIONS; i++)
        registry_->slots[i].state = DMABUF_REGISTRATION_RETIRED;
    EXPECT_EQ(start(99, 0, 1), VRTD_RET_BUSY);
    for (uint32_t i = 0; i < VRTD_DMABUF_MAX_REGISTRATIONS; i++)
        registry_->slots[i].state = DMABUF_REGISTRATION_FREE;
}

TEST(RegistryConstruction, RejectsInvalidConfiguration)
{
    dmabuf_registry_ops ops{};
    dmabuf_registry_limits limits{};
    errno = 0;
    EXPECT_EQ(dmabuf_registry_create(&ops, nullptr), nullptr);
    EXPECT_EQ(errno, EINVAL);

    limits.max_session_registrations = VRTD_DMABUF_MAX_REGISTRATIONS + 1;
    limits.max_session_bytes = 1;
    EXPECT_EQ(dmabuf_registry_create(nullptr, &limits), nullptr);
    EXPECT_EQ(errno, EINVAL);
}

TEST_F(RegistryTest, ConstructionDoesNotCreateWorker)
{
    EXPECT_EQ(cleanup_dmabuf_registry(registry_), 0);
    registry_ = nullptr;
    backend_.threadCreateFails = true;

    registry_ = dmabuf_registry_create(&ops_, &limits_);
    ASSERT_NE(registry_, nullptr);
    EXPECT_EQ(backend_.threadCreateCalls.load(), 0);
    backend_.threadCreateFails = false;
}

TEST_F(RegistryTimeoutTest, ShutdownTimesOutSafelyOnBlockedClose)
{
    ASSERT_EQ(start(), VRTD_RET_OK);
    vrtd_resp_dmabuf_register response{};
    ASSERT_EQ(waitForResult(1, &response), VRTD_RET_OK);
    backend_.blockClose = true;
    dmabuf_registry_revoke_owner(registry_, 1);
    waitForBackend([this] { return backend_.closeEntered; },
                   "shutdown close did not enter backend");

    errno = 0;
    EXPECT_EQ(cleanup_dmabuf_registry(registry_), -1);
    EXPECT_EQ(errno, ETIMEDOUT);
    registry_ = nullptr;
}

TEST_F(RegistryTest, ShutdownRetainsFdWhenCloseTaskCreationFails)
{
    ASSERT_EQ(start(), VRTD_RET_OK);
    vrtd_resp_dmabuf_register response{};
    ASSERT_EQ(waitForResult(1, &response), VRTD_RET_OK);
    int importedFd = registry_->slots[0].buffer_fd;
    ASSERT_GE(importedFd, 0);
    backend_.threadCreateFails = true;

    errno = 0;
    ASSERT_EQ(cleanup_dmabuf_registry(registry_), -1);
    ASSERT_EQ(errno, EAGAIN);
    EXPECT_NE(fcntl(importedFd, F_GETFD), -1);

    dmabuf_registry_maintain(registry_);
    EXPECT_EQ(registry_->slots[0].close_job, nullptr);

    backend_.threadCreateFails = false;
    EXPECT_EQ(cleanup_dmabuf_registry(registry_), 0);
    registry_ = nullptr;
    EXPECT_EQ(fcntl(importedFd, F_GETFD), -1);
    EXPECT_EQ(errno, EBADF);
}

TEST_F(RegistryTest, ShutdownRetainsCompletedUnpolledImportOnCloseFailure)
{
    ASSERT_EQ(start(), VRTD_RET_OK);
    waitForImportJobCompletion();
    backend_.threadCreateFails = true;

    errno = 0;
    ASSERT_EQ(cleanup_dmabuf_registry(registry_), -1);
    ASSERT_EQ(errno, EAGAIN);

    backend_.threadCreateFails = false;
    EXPECT_EQ(cleanup_dmabuf_registry(registry_), 0);
    registry_ = nullptr;
}

TEST_F(RegistryTimeoutTest, ShutdownTimesOutSafelyOnBlockedImport)
{
    backend_.blockImport = true;
    ASSERT_EQ(start(), VRTD_RET_OK);
    waitForBackend([this] { return backend_.importEntered; },
                   "shutdown import did not enter backend");

    errno = 0;
    EXPECT_EQ(cleanup_dmabuf_registry(registry_), -1);
    EXPECT_EQ(errno, ETIMEDOUT);
    registry_ = nullptr;

    {
        std::lock_guard lock(backend_.mutex);
        backend_.allowImport = true;
    }
    backend_.condition.notify_all();
}

}  // namespace
