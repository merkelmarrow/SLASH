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

#include <cerrno>
#include <fcntl.h>
#include <sys/mman.h>
#include <unistd.h>

#include <gtest/gtest.h>

extern "C" {
#include "device.h"
#include "dmabuf_registry.h"
#include "flash_worker.h"
}

TEST(FlashWorkerTest, UnknownJobReturnsEnoent) {
    struct flash_worker *worker = flash_worker_create(nullptr);
    ASSERT_NE(worker, nullptr);

    struct vrtd_cfgmem_program_status status {};
    errno = 0;
    EXPECT_EQ(flash_worker_poll_status(worker, 1, &status), -1);
    EXPECT_EQ(errno, ENOENT);

    cleanup_flash_worker(worker);
}

TEST(FlashWorkerTest, WrongOwnerStatusReturnsEacces) {
    struct flash_worker *worker = flash_worker_create(nullptr);
    ASSERT_NE(worker, nullptr);

    struct device device {};
    struct device_ptr_array devices = device_ptr_array_init();
    int fd = open("/dev/null", O_RDONLY | O_CLOEXEC);
    ASSERT_GE(fd, 0);

    uint64_t job_id = 0;
    ASSERT_EQ(flash_worker_submit_async(
        worker,
        &device,
        &devices,
        fd,
        0,
        0,
        111,
        &job_id
    ), 0);
    fd = -1; // Worker owns the fd after successful submit.

    struct vrtd_cfgmem_program_status status {};
    errno = 0;
    EXPECT_EQ(flash_worker_poll_status_for_owner(worker, job_id, 222, &status), -1);
    EXPECT_EQ(errno, EACCES);

    bool terminal = false;
    for (int i = 0; i < 1000; i++) {
        errno = 0;
        ASSERT_EQ(flash_worker_poll_status_for_owner(worker, job_id, 111, &status), 0);
        if (status.state == VRTD_CFGMEM_PROGRAM_STATE_DONE ||
            status.state == VRTD_CFGMEM_PROGRAM_STATE_FAILED) {
            terminal = true;
            break;
        }
        usleep(1000);
    }
    EXPECT_TRUE(terminal);

    cleanup_flash_worker(worker);
    device_ptr_array_free(&devices);
}

TEST(FlashWorkerTest, ResetJobCompletesWithoutInputFd) {
    struct flash_worker *worker = flash_worker_create(nullptr);
    ASSERT_NE(worker, nullptr);

    struct device device {};
    struct device_ptr_array devices = device_ptr_array_init();

    uint64_t job_id = 0;
    ASSERT_EQ(flash_worker_submit_reset_async(
        worker,
        &device,
        &devices,
        0,
        111,
        &job_id
    ), 0);
    EXPECT_NE(job_id, 0u);

    bool done = false;
    uint16_t result = VRTD_RET_OK;
    for (int i = 0; i < 1000; i++) {
        ASSERT_EQ(flash_worker_poll_result(worker, &done, &result), 0);
        if (done) {
            break;
        }
        usleep(1000);
    }

    EXPECT_TRUE(done);
    EXPECT_EQ(result, VRTD_RET_INTERNAL_ERROR);

    cleanup_flash_worker(worker);
    device_ptr_array_free(&devices);
}

TEST(FlashWorkerTest, FailedResetRestoresDmabufAdmission) {
    struct flash_worker *worker = flash_worker_create(nullptr);
    ASSERT_NE(worker, nullptr);
    struct dmabuf_registry *registry = dmabuf_registry_create(nullptr, nullptr);
    ASSERT_NE(registry, nullptr);
    struct device_ptr_array devices = device_ptr_array_init();
    auto *device = static_cast<struct device*>(
        calloc(1, sizeof(struct device)));
    ASSERT_NE(device, nullptr);
    device->path = strdup("@mock");
    device->buffers = buffer_ptr_array_init();
    device->dmabuf_registry = registry;
    device->dmabuf_import_endpoint =
        dmabuf_import_endpoint_create(registry, "@mock");
    ASSERT_NE(device->dmabuf_import_endpoint, nullptr);
    ASSERT_EQ(device_ptr_array_push(&devices, device), 0);

    uint64_t job_id = 0;
    ASSERT_EQ(flash_worker_submit_reset_async(
                  worker, device, &devices, 0, 111, &job_id), 0);
    bool done = false;
    uint16_t result = VRTD_RET_OK;
    for (int i = 0; i < 1000 && !done; i++) {
        ASSERT_EQ(flash_worker_poll_result(worker, &done, &result), 0);
        usleep(1000);
    }
    ASSERT_TRUE(done);
    ASSERT_EQ(result, VRTD_RET_INTERNAL_ERROR);

    int export_fd = memfd_create("failed_reset_dmabuf", MFD_CLOEXEC);
    ASSERT_GE(export_fd, 0);
    ASSERT_EQ(ftruncate(export_fd, 4096), 0);
    struct dmabuf_registry_ticket ticket{};
    ASSERT_EQ(dmabuf_registry_register_start(
                  registry, device, 111, 1000, export_fd, 0, 4096, &ticket),
              VRTD_RET_OK);

    dmabuf_registry_revoke_owner(registry, 111);
    cleanup_flash_worker(worker);
    device_ptr_array_free(&devices);
    cleanup_dmabuf_registry(registry);
}

TEST(FlashWorkerTest, ResetJobRevokesDmabufOnWorkerThread) {
    struct flash_worker *worker = flash_worker_create(nullptr);
    ASSERT_NE(worker, nullptr);
    struct dmabuf_registry *registry = dmabuf_registry_create(nullptr, nullptr);
    ASSERT_NE(registry, nullptr);

    struct device device{};
    device.dmabuf_registry = registry;
    device.dmabuf_import_endpoint =
        dmabuf_import_endpoint_create(registry, "@mock");
    ASSERT_NE(device.dmabuf_import_endpoint, nullptr);
    struct device_ptr_array devices = device_ptr_array_init();

    int export_fd = memfd_create("flash_worker_dmabuf", MFD_CLOEXEC);
    ASSERT_GE(export_fd, 0);
    ASSERT_EQ(ftruncate(export_fd, 4096), 0);
    int import_fd = fcntl(export_fd, F_DUPFD_CLOEXEC, 0);
    ASSERT_GE(import_fd, 0);
    struct dmabuf_registry_ticket ticket{};
    ASSERT_EQ(dmabuf_registry_register_start(
                  registry, &device, 111, 1000, import_fd, 0, 4096, &ticket),
              VRTD_RET_OK);
    struct vrtd_resp_dmabuf_register response{};
    bool registered = false;
    for (int i = 0; i < 1000 && !registered; i++) {
        ASSERT_EQ(dmabuf_registry_register_poll(
                      registry, 111, ticket, &registered, &response),
                  VRTD_RET_OK);
        usleep(1000);
    }
    ASSERT_TRUE(registered);

    uint64_t job_id = 0;
    ASSERT_EQ(flash_worker_submit_reset_async(
                  worker, &device, &devices, 0, 111, &job_id), 0);
    bool done = false;
    uint16_t result = VRTD_RET_OK;
    for (int i = 0; i < 1000 && !done; i++) {
        ASSERT_EQ(flash_worker_poll_result(worker, &done, &result), 0);
        usleep(1000);
    }
    ASSERT_TRUE(done);

    struct dmabuf_registry_ticket unregister_ticket{};
    EXPECT_EQ(dmabuf_registry_unregister_start(
                  registry, 111, response.registration_token,
                  &unregister_ticket),
              VRTD_RET_STALE_REGISTRATION_TOKEN);

    close(export_fd);
    cleanup_flash_worker(worker);
    dmabuf_import_endpoint_put(device.dmabuf_import_endpoint);
    cleanup_dmabuf_registry(registry);
    device_ptr_array_free(&devices);
}

TEST(FlashWorkerTest, RejectedResetSubmissionPreservesDmabuf) {
    struct dmabuf_registry *registry = dmabuf_registry_create(nullptr, nullptr);
    ASSERT_NE(registry, nullptr);
    struct device device{};
    device.dmabuf_registry = registry;
    device.dmabuf_import_endpoint =
        dmabuf_import_endpoint_create(registry, "@mock");
    ASSERT_NE(device.dmabuf_import_endpoint, nullptr);
    struct device_ptr_array devices = device_ptr_array_init();

    int export_fd = memfd_create("rejected_reset_dmabuf", MFD_CLOEXEC);
    ASSERT_GE(export_fd, 0);
    ASSERT_EQ(ftruncate(export_fd, 4096), 0);
    int import_fd = fcntl(export_fd, F_DUPFD_CLOEXEC, 0);
    ASSERT_GE(import_fd, 0);
    struct dmabuf_registry_ticket ticket{};
    ASSERT_EQ(dmabuf_registry_register_start(
                  registry, &device, 111, 1000, import_fd, 0, 4096, &ticket),
              VRTD_RET_OK);
    struct vrtd_resp_dmabuf_register response{};
    bool registered = false;
    for (int i = 0; i < 1000 && !registered; i++) {
        ASSERT_EQ(dmabuf_registry_register_poll(
                      registry, 111, ticket, &registered, &response),
                  VRTD_RET_OK);
        usleep(1000);
    }
    ASSERT_TRUE(registered);

    uint64_t job_id = 0;
    EXPECT_EQ(flash_worker_submit_reset_async(
                  nullptr, &device, &devices, 0, 111, &job_id), -1);
    struct dmabuf_registry_ticket unregister_ticket{};
    ASSERT_EQ(dmabuf_registry_unregister_start(
                  registry, 111, response.registration_token,
                  &unregister_ticket),
              VRTD_RET_OK);
    bool done = false;
    for (int i = 0; i < 1000 && !done; i++) {
        ASSERT_EQ(dmabuf_registry_unregister_poll(
                      registry, 111, unregister_ticket, &done), VRTD_RET_OK);
        usleep(1000);
    }
    EXPECT_TRUE(done);

    close(export_fd);
    dmabuf_import_endpoint_put(device.dmabuf_import_endpoint);
    cleanup_dmabuf_registry(registry);
    device_ptr_array_free(&devices);
}
