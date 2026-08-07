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

#ifndef VRTD_DMABUF_REGISTRY_H
#define VRTD_DMABUF_REGISTRY_H

#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <sys/types.h>

#include <slash/qdma.h>
#include <vrtd/wire.h>

#include "completion.h"
#include "dmabuf_endpoint.h"

struct device;
struct dmabuf_import_job;
struct dmabuf_close_job;
struct dmabuf_transfer_job;

#define VRTD_DMABUF_MAX_REGISTRATIONS 256u
#define VRTD_DMABUF_DEFAULT_SESSION_REGISTRATIONS 64u
#define VRTD_DMABUF_DEFAULT_SESSION_BYTES (1ull << 30)
/*
 * Off by default: the pool is the only bound a lone user meets.
 *
 * Reserving pool for a second user costs the first one real capability, and on
 * a 256-slot pool any fraction is small enough to refuse a workload that works
 * today. Whether that trade is right depends on whether the host is shared,
 * which the daemon cannot know.
 */
#define VRTD_DMABUF_DEFAULT_USER_REGISTRATIONS VRTD_DMABUF_MAX_REGISTRATIONS
#define VRTD_DMABUF_DEFAULT_USER_BYTES UINT64_MAX
#define VRTD_DMABUF_DEFAULT_SHUTDOWN_TIMEOUT_MS 2000u

struct dmabuf_registry_limits {
    uint32_t max_session_registrations;
    uint64_t max_session_bytes;
    /* Charged across every connection a uid holds. A per-connection limit
     * alone lets one user open connections until the pool is gone. */
    uint32_t max_user_registrations;
    uint64_t max_user_bytes;
    uint32_t shutdown_timeout_ms;
};

struct dmabuf_registry_ticket {
    uint32_t handle;
    uint64_t generation;
};

enum dmabuf_registration_state {
    DMABUF_REGISTRATION_FREE = 0,
    DMABUF_REGISTRATION_REGISTERING,
    DMABUF_REGISTRATION_IDLE,
    DMABUF_REGISTRATION_TRANSFERRING,
    DMABUF_REGISTRATION_CLOSING,
    DMABUF_REGISTRATION_ABANDONED,
    DMABUF_REGISTRATION_RETIRED,
};

struct dmabuf_registration {
    enum dmabuf_registration_state state;
    uint64_t generation;
    uint64_t owner_conn_id;
    uint64_t quota_owner_conn_id;
    uid_t quota_owner_uid;
    struct dmabuf_import_endpoint *endpoint;
    uint64_t offset;
    uint64_t length;
    uint64_t exported_size;
    uint32_t peer2peer;
    enum slash_qdma_transfer_hint transfer_hint;
    int buffer_fd;
    struct dmabuf_import_job *job;
    struct dmabuf_transfer_job *transfer_job;
    struct dmabuf_close_job *close_job;
};

struct dmabuf_registry {
    pthread_mutex_t lock;
    /* Wakes the event loop once a job has published its result (non-owning).
     * Read by job threads, so it is fixed before the first job is created. */
    struct completion_signal *completion;
    /* Registry-owned references released immediately after unlocking. */
    struct dmabuf_import_endpoint *deferred_endpoint_releases[
        VRTD_DMABUF_MAX_REGISTRATIONS];
    uint32_t deferred_endpoint_release_count;
    struct dmabuf_task_group *task_group;
    struct dmabuf_registry_ops ops;
    struct dmabuf_registry_limits limits;
    struct dmabuf_registration slots[VRTD_DMABUF_MAX_REGISTRATIONS];
};

struct dmabuf_registry *dmabuf_registry_create(
    const struct dmabuf_registry_ops *ops,
    const struct dmabuf_registry_limits *limits);
/**
 * Release a registry during shutdown.
 *
 * On success, and on failure with @c ETIMEDOUT, the registry is released and
 * must not be used again. On failure with @c EAGAIN, cleanup work could not be
 * scheduled, the registry remains owned by the caller, and cleanup must be
 * retried.
 *
 * @c ETIMEDOUT means jobs are still running, since a client can hold one open
 * for as long as it likes. Those jobs reference nothing owned by the registry:
 * the endpoint, the task group and the completion signal each outlive it by
 * reference count, so the caller need not wait for them.
 */
int cleanup_dmabuf_registry(struct dmabuf_registry *registry);
/**
 * Point the registry at the signal that wakes the event loop.
 *
 * Without one, a finished job is only noticed the next time something else
 * wakes the loop, so this must be set before the first registration.
 */
void dmabuf_registry_set_completion(struct dmabuf_registry *registry,
                                    struct completion_signal *completion);
void dmabuf_registry_maintain(struct dmabuf_registry *registry);
int dmabuf_registry_update_quotas(
    struct dmabuf_registry *registry, uint32_t max_session_registrations,
    uint64_t max_session_bytes, uint32_t max_user_registrations,
    uint64_t max_user_bytes);

/**
 * Begin an asynchronous registration.
 *
 * On @c VRTD_RET_OK the registry owns @p dmabuf_fd and closes it. On any other
 * return the descriptor is untouched and the caller must close it.
 */
uint16_t dmabuf_registry_register_start(
    struct dmabuf_registry *registry, struct device *device,
    uint64_t owner_conn_id, uid_t owner_uid, int dmabuf_fd, uint64_t offset,
    uint64_t length, struct dmabuf_registry_ticket *ticket);
/**
 * Collect a registration once its import has finished.
 *
 * @c VRTD_RET_STALE_REGISTRATION_TOKEN here means the slot was revoked while
 * the import was still running, which a device removal or reset does. The
 * client never held this token, so the code reads oddly on the wire, but the
 * client's answer is the same either way: the registration it asked for does
 * not exist.
 */
uint16_t dmabuf_registry_register_poll(
    struct dmabuf_registry *registry, uint64_t owner_conn_id,
    struct dmabuf_registry_ticket ticket, bool *done,
    struct vrtd_resp_dmabuf_register *response);
uint16_t dmabuf_registry_unregister_start(
    struct dmabuf_registry *registry, uint64_t owner_conn_id,
    struct vrtd_dmabuf_registration_token registration_token,
    struct dmabuf_registry_ticket *ticket);
uint16_t dmabuf_registry_unregister_poll(
    struct dmabuf_registry *registry, uint64_t owner_conn_id,
    struct dmabuf_registry_ticket ticket, bool *done);
uint16_t dmabuf_registry_transfer_start(
    struct dmabuf_registry *registry, uint64_t owner_conn_id,
    const struct vrtd_req_dmabuf_transfer *request,
    struct dmabuf_registry_ticket *ticket);
uint16_t dmabuf_registry_transfer_poll(
    struct dmabuf_registry *registry, uint64_t owner_conn_id,
    struct dmabuf_registry_ticket ticket, bool *done,
    struct vrtd_resp_dmabuf_transfer *response);
void dmabuf_registry_revoke_owner(struct dmabuf_registry *registry,
                                  uint64_t owner_conn_id);
void dmabuf_registry_revoke_device(struct dmabuf_registry *registry,
                                   struct device *device);
bool dmabuf_registry_device_has_registrations(
    struct dmabuf_registry *registry, struct device *device);
/* Prepare and cancel serialize per endpoint. Open admission always implies
 * that its transfer queue pair is fully bound. */
int dmabuf_registry_prepare_device_removal(
    struct dmabuf_registry *registry, struct device *device);
void dmabuf_registry_cancel_device_removal(
    struct dmabuf_registry *registry, struct device *device);

#endif /* VRTD_DMABUF_REGISTRY_H */
