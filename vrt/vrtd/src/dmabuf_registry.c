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
 * @file dmabuf_registry.c
 * @brief Client-registered dma-buf ranges and the card-to-host transfers into them.
 *
 * A client exports a dma-buf, sends the descriptor over SCM_RIGHTS and names a
 * range within it.  The registry imports that range into the device's QDMA
 * function and returns a token the client presents to ask for a transfer into
 * it.  Everything here runs on behalf of unprivileged clients that do not
 * trust each other.
 *
 * ## Slots, tokens and generations
 *
 * Registrations occupy a fixed table of @c VRTD_DMABUF_MAX_REGISTRATIONS slots.
 * A token is a capability: the slot index plus the generation that slot held
 * when the token was issued.  Releasing a slot advances its generation, so a
 * token kept across the release names nothing and cannot reach whatever
 * occupies the slot next.  A slot whose generation cannot advance any further
 * is retired rather than wrapped, because a reused generation would make an
 * old token valid again.
 *
 * ## Slot lifecycle
 *
 *   FREE -> REGISTERING -> IDLE -> TRANSFERRING -> IDLE -> CLOSING -> FREE
 *
 * REGISTERING, TRANSFERRING and CLOSING each own exactly one job, so a slot
 * never has more than one outstanding.  ABANDONED holds a slot whose owner
 * disconnected while its import was still running: the result is discarded
 * when it arrives and the slot is released then, since nothing may free a
 * descriptor the kernel is still importing.
 *
 * A request naming a slot that already owns a job is answered @c VRTD_RET_BUSY.
 * The socket path cannot produce one, since a connection holds at most one
 * request in flight, but this is a library interface reachable from the tests
 * and from device teardown, where the guard is what stops a second job
 * overwriting the first one's pointer.
 *
 * ## Threading
 *
 * Every entry point may be called from the event loop, and none of the work
 * this does is safe to run there: an import, a transfer and even a close can
 * all block.  Each job therefore runs on its own detached thread, publishes
 * its result under the job's own lock, and raises the daemon's completion
 * signal so the loop comes back to collect it (completion.h explains why that
 * ordering cannot lose one).  The registry lock covers the slot table alone
 * and is never held across anything that can block.
 *
 * Dropping a slot's endpoint reference can tear down a queue pair, so those
 * references are handed to registry_unlock() and released once the lock is
 * gone.
 *
 * ## Quotas
 *
 * Admission is charged to the connection and to the uid behind it, as an
 * object count and as a byte total.  The byte total depends on the exported
 * size, which is only known once the job has run, so it is settled on
 * completion and the buffer handed straight back if it does not fit.
 *
 * ## Teardown
 *
 * A device can be removed or reset while registrations are live.
 * dmabuf_registry_prepare_device_removal() closes admission for the endpoint,
 * revokes everything registered against it and waits for the jobs already
 * running to drain.  If that does not finish in time, admission is restored so
 * the device stays usable.  cleanup_dmabuf_registry() does the same for the
 * whole registry at shutdown and reports @c EAGAIN when a close could not be
 * scheduled, so the caller can retry rather than leak the descriptor.
 */

#define _GNU_SOURCE

#include "dmabuf_registry.h"
#include "device.h"
#include "dmabuf_endpoint.h"

#include <assert.h>
#include <errno.h>
#include <limits.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

struct dmabuf_close_job {
    pthread_mutex_t lock;
    atomic_uint references;
    struct dmabuf_registry_ops ops;
    struct dmabuf_task_group *task_group;
    struct completion_signal *completion;
    int fd;
    int error;
    bool done;
};

struct dmabuf_import_job {
    pthread_mutex_t lock;
    atomic_uint references;
    struct dmabuf_registry_ops ops;
    struct dmabuf_task_group *task_group;
    struct completion_signal *completion;
    struct dmabuf_import_endpoint *endpoint;
    int dmabuf_fd;
    uint64_t offset;
    uint64_t length;
    int imported_fd;
    int error;
    uint64_t exported_size;
    uint32_t peer2peer;
    enum slash_qdma_transfer_hint transfer_hint;
    bool done;
    bool abandoned;
};

struct dmabuf_transfer_job {
    atomic_uint references;
    struct dmabuf_task_group *task_group;
    struct completion_signal *completion;
    struct dmabuf_import_endpoint *endpoint;
    int transfer_fd;
    int buffer_fd;
    struct vrtd_req_dmabuf_transfer request;
    ssize_t bytes_completed;
    atomic_bool done;
};

static void registration_advance(
    struct dmabuf_registry *registry,
    struct dmabuf_registration *registration);
static bool registration_start_close_locked(
    struct dmabuf_registry *registry,
    struct dmabuf_registration *registration, bool orphaned);
static void registration_discard_fd_locked(
    struct dmabuf_registry *registry,
    struct dmabuf_registration *registration, int fd);
static uint16_t import_error_to_vrtd_ret(int error);
static bool quota_limits_are_valid(
    uint32_t max_session_registrations, uint64_t max_session_bytes,
    uint32_t max_user_registrations, uint64_t max_user_bytes);

static void registry_lock(struct dmabuf_registry *registry)
{
    pthread_check(pthread_mutex_lock(&registry->lock));
}

/*
 * Unlocks the registry and then drops the endpoint references parked while it
 * was held.
 *
 * An endpoint's last reference tears down its qpair, which blocks, so the put
 * cannot run under the registry lock. Doing it here rather than at each of the
 * unlock sites means no caller has to remember, and the parked list is bounded
 * by the slot count because a slot can park at most one reference.
 */
static void registry_unlock(struct dmabuf_registry *registry)
{
    struct dmabuf_import_endpoint *releases[VRTD_DMABUF_MAX_REGISTRATIONS];
    uint32_t release_count = registry->deferred_endpoint_release_count;
    uint32_t i;

    registry->deferred_endpoint_release_count = 0;
    memcpy(releases, registry->deferred_endpoint_releases,
           release_count * sizeof(*releases));
    pthread_check(pthread_mutex_unlock(&registry->lock));
    for (i = 0; i < release_count; i++)
        dmabuf_import_endpoint_put(releases[i]);
}

static void endpoint_put_after_registry_unlock(
    struct dmabuf_registry *registry,
    struct dmabuf_import_endpoint *endpoint)
{
    if (endpoint == NULL)
        return;
    if (registry->deferred_endpoint_release_count >=
        VRTD_DMABUF_MAX_REGISTRATIONS)
        abort();
    registry->deferred_endpoint_releases[
        registry->deferred_endpoint_release_count++] = endpoint;
}

static int production_fd_size(int fd, uint64_t *size)
{
    struct stat st;

    if (fstat(fd, &st) != 0)
        return -1;
    if (st.st_size <= 0) {
        errno = EINVAL;
        return -1;
    }
    *size = (uint64_t)st.st_size;
    return 0;
}

static const struct dmabuf_registry_ops production_ops = {
    .qdma_open = slash_qdma_open,
    .qdma_info_read = slash_qdma_info_read,
    .qdma_close = slash_qdma_close,
    .qpair = {
        .add = slash_qdma_qpair_add,
        .start = slash_qdma_qpair_start,
        .get_fd = slash_qdma_qpair_get_fd,
        .stop = slash_qdma_qpair_stop,
        .del = slash_qdma_qpair_del,
        .transfer = slash_qdma_qpair_transfer,
    },
    .buffer_import = slash_qdma_buffer_import,
    .fd_size = production_fd_size,
    .close_fd = close,
    .thread_create = pthread_create,
};

static void transfer_job_release(struct dmabuf_transfer_job *job)
{
    if (atomic_fetch_sub_explicit(&job->references, 1,
                                  memory_order_acq_rel) != 1)
        return;
    if (job->buffer_fd >= 0)
        (void)job->endpoint->ops.close_fd(job->buffer_fd);
    dmabuf_import_endpoint_put(job->endpoint);
    cleanup_completion_signal(job->completion);
    free(job);
}

static void *transfer_job_run(void *arg)
{
    struct dmabuf_transfer_job *job = arg;
    struct dmabuf_task_group *task_group = job->task_group;
    /* Publishing the result hands the job to the event loop, which may free it
     * from under us, so everything read afterwards is captured first. */
    struct completion_signal *completion = job->completion;
    ssize_t completed = job->endpoint->ops.qpair.transfer(
        job->transfer_fd, job->buffer_fd, job->request.offset,
        job->request.device_address, job->request.length,
        SLASH_QDMA_XFER_C2H);

    job->bytes_completed = completed < 0 ? -(errno ? errno : EIO) : completed;
    atomic_store_explicit(&job->done, true, memory_order_release);
    completion_signal_raise(completion);
    transfer_job_release(job);
    task_group_done(task_group);
    return NULL;
}

static struct dmabuf_transfer_job *transfer_job_create(
    struct dmabuf_registry *registry, struct dmabuf_registration *registration,
    const struct vrtd_req_dmabuf_transfer *request)
{
    struct dmabuf_transfer_job *job = calloc(1, sizeof(*job));
    pthread_attr_t attr;
    pthread_t thread;
    int result;

    if (job == NULL)
        return NULL;
    job->task_group = registry->task_group;
    job->completion = registry->completion;
    completion_signal_get(job->completion);
    job->endpoint = registration->endpoint;
    dmabuf_import_endpoint_get(job->endpoint);
    pthread_check(pthread_mutex_lock(&job->endpoint->lock));
    job->transfer_fd = job->endpoint->transfer_fd;
    pthread_check(pthread_mutex_unlock(&job->endpoint->lock));
    if (job->transfer_fd < 0)
        goto fail;
    job->buffer_fd = registration->buffer_fd;
    job->request = *request;
    atomic_init(&job->references, 2);
    atomic_init(&job->done, false);
    if (pthread_attr_init(&attr) != 0)
        goto fail;
    result = pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    if (result != 0) {
        pthread_attr_destroy(&attr);
        errno = result;
        goto fail;
    }
    result = pthread_attr_setstacksize(&attr, 256 * 1024);
    if (result != 0) {
        pthread_attr_destroy(&attr);
        errno = result;
        goto fail;
    }
    task_group_start(job->task_group);
    result = registry->ops.thread_create(
        &thread, &attr, transfer_job_run, job);
    pthread_attr_destroy(&attr);
    if (result != 0) {
        task_group_done(job->task_group);
        errno = result;
        goto fail;
    }
    registration->buffer_fd = -1;
    return job;
fail:
    dmabuf_import_endpoint_put(job->endpoint);
    cleanup_completion_signal(job->completion);
    free(job);
    return NULL;
}

static void import_job_release(struct dmabuf_import_job *job)
{
    if (atomic_fetch_sub_explicit(&job->references, 1,
                                  memory_order_acq_rel) != 1)
        return;
    if (job->dmabuf_fd >= 0)
        (void)job->ops.close_fd(job->dmabuf_fd);
    if (job->imported_fd >= 0)
        (void)job->ops.close_fd(job->imported_fd);
    dmabuf_import_endpoint_put(job->endpoint);
    cleanup_completion_signal(job->completion);
    pthread_mutex_destroy(&job->lock);
    free(job);
}

static void *import_job_run(void *arg)
{
    struct dmabuf_import_job *job = arg;
    struct dmabuf_task_group *task_group = job->task_group;
    /* Publishing the result hands the job to the event loop, which may free it
     * from under us, so everything read afterwards is captured first. */
    struct completion_signal *completion = job->completion;
    int imported_fd = -1;
    int error;
    uint64_t exported_size = 0;
    uint32_t peer2peer = 0;
    enum slash_qdma_transfer_hint transfer_hint = 0;

    /* The exported size bounds the registered range and is what the byte
     * quotas charge, so it is read before the range is offered to the kernel. */
    if (job->ops.fd_size(job->dmabuf_fd, &exported_size) != 0) {
        error = errno;
    } else if (job->offset > exported_size ||
               job->length > exported_size - job->offset) {
        error = EINVAL;
    } else {
        imported_fd = job->ops.buffer_import(
            job->endpoint->qdma, job->dmabuf_fd, job->offset, job->length,
            &peer2peer, &transfer_hint);
        error = errno;
    }
    (void)job->ops.close_fd(job->dmabuf_fd);

    pthread_check(pthread_mutex_lock(&job->lock));
    job->dmabuf_fd = -1;
    if (job->abandoned) {
        pthread_check(pthread_mutex_unlock(&job->lock));
        if (imported_fd >= 0)
            (void)job->ops.close_fd(imported_fd);
        pthread_check(pthread_mutex_lock(&job->lock));
        job->done = true;
        pthread_check(pthread_mutex_unlock(&job->lock));
        completion_signal_raise(completion);
        import_job_release(job);
        task_group_done(task_group);
        return NULL;
    }
    job->imported_fd = imported_fd;
    job->error = error;
    job->exported_size = exported_size;
    job->peer2peer = peer2peer;
    job->transfer_hint = transfer_hint;
    job->done = true;
    pthread_check(pthread_mutex_unlock(&job->lock));
    completion_signal_raise(completion);
    import_job_release(job);
    task_group_done(task_group);
    return NULL;
}

static struct dmabuf_import_job *import_job_create(
    const struct dmabuf_registry_ops *ops,
    struct dmabuf_task_group *task_group,
    struct completion_signal *completion,
    struct dmabuf_import_endpoint *endpoint,
    int dmabuf_fd, uint64_t offset, uint64_t length)
{
    struct dmabuf_import_job *job = calloc(1, sizeof(*job));
    pthread_attr_t attr;
    pthread_t thread;
    int pthread_ret;

    if (job == NULL)
        return NULL;
    job->ops = *ops;
    job->task_group = task_group;
    job->completion = completion;
    completion_signal_get(completion);
    job->endpoint = endpoint;
    dmabuf_import_endpoint_get(endpoint);
    job->dmabuf_fd = dmabuf_fd;
    job->offset = offset;
    job->length = length;
    job->imported_fd = -1;
    atomic_init(&job->references, 2);
    if (pthread_mutex_init(&job->lock, NULL) != 0)
        goto fail;
    if (pthread_attr_init(&attr) != 0)
        goto fail_mutex;
    if (pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED) != 0) {
        pthread_attr_destroy(&attr);
        goto fail_mutex;
    }
    if (pthread_attr_setstacksize(&attr, 256 * 1024) != 0) {
        pthread_attr_destroy(&attr);
        goto fail_mutex;
    }
    task_group_start(task_group);
    pthread_ret = ops->thread_create(&thread, &attr, import_job_run, job);
    pthread_attr_destroy(&attr);
    if (pthread_ret != 0) {
        task_group_done(task_group);
        errno = pthread_ret;
        goto fail_mutex;
    }
    return job;

fail_mutex:
    pthread_mutex_destroy(&job->lock);
fail:
    dmabuf_import_endpoint_put(job->endpoint);
    cleanup_completion_signal(job->completion);
    free(job);
    return NULL;
}

static bool import_job_poll(
    struct dmabuf_import_job *job, int *imported_fd, int *error,
    uint64_t *exported_size,
    uint32_t *peer2peer, enum slash_qdma_transfer_hint *transfer_hint)
{
    bool done;

    pthread_check(pthread_mutex_lock(&job->lock));
    done = job->done;
    if (done) {
        *imported_fd = job->imported_fd;
        job->imported_fd = -1;
        *error = job->error;
        *exported_size = job->exported_size;
        *peer2peer = job->peer2peer;
        *transfer_hint = job->transfer_hint;
    }
    pthread_check(pthread_mutex_unlock(&job->lock));
    return done;
}

static void import_job_abandon(struct dmabuf_import_job *job)
{
    int imported_fd = -1;

    pthread_check(pthread_mutex_lock(&job->lock));
    job->abandoned = true;
    if (job->done) {
        imported_fd = job->imported_fd;
        job->imported_fd = -1;
    }
    pthread_check(pthread_mutex_unlock(&job->lock));
    if (imported_fd >= 0)
        (void)job->ops.close_fd(imported_fd);
    import_job_release(job);
}

static void close_job_release(struct dmabuf_close_job *job)
{
    if (atomic_fetch_sub_explicit(&job->references, 1,
                                  memory_order_acq_rel) != 1)
        return;
    if (job->fd >= 0)
        (void)job->ops.close_fd(job->fd);
    cleanup_completion_signal(job->completion);
    pthread_mutex_destroy(&job->lock);
    free(job);
}

static void *close_job_run(void *arg)
{
    struct dmabuf_close_job *job = arg;
    struct dmabuf_task_group *task_group = job->task_group;
    /* Publishing the result hands the job to the event loop, which may free it
     * from under us, so everything read afterwards is captured first. */
    struct completion_signal *completion = job->completion;
    int error = job->ops.close_fd(job->fd) == 0 ? 0 : errno;

    pthread_check(pthread_mutex_lock(&job->lock));
    job->fd = -1;
    job->error = error;
    job->done = true;
    pthread_check(pthread_mutex_unlock(&job->lock));
    completion_signal_raise(completion);
    close_job_release(job);
    task_group_done(task_group);
    return NULL;
}

static struct dmabuf_close_job *close_job_create(
    const struct dmabuf_registry_ops *ops,
    struct dmabuf_task_group *task_group,
    struct completion_signal *completion, int fd)
{
    struct dmabuf_close_job *job = calloc(1, sizeof(*job));
    pthread_attr_t attr;
    pthread_t thread;
    int pthread_ret;

    if (job == NULL)
        return NULL;
    job->ops = *ops;
    job->task_group = task_group;
    job->completion = completion;
    completion_signal_get(completion);
    job->fd = fd;
    atomic_init(&job->references, 2);
    pthread_ret = pthread_mutex_init(&job->lock, NULL);
    if (pthread_ret != 0)
        goto fail;
    pthread_ret = pthread_attr_init(&attr);
    if (pthread_ret != 0)
        goto fail_mutex;
    pthread_ret = pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    if (pthread_ret != 0) {
        pthread_attr_destroy(&attr);
        goto fail_mutex;
    }
    task_group_start(task_group);
    pthread_ret = ops->thread_create(&thread, &attr, close_job_run, job);
    pthread_attr_destroy(&attr);
    if (pthread_ret != 0) {
        task_group_done(task_group);
        errno = pthread_ret;
        goto fail_mutex;
    }
    return job;

fail_mutex:
    pthread_mutex_destroy(&job->lock);
fail:
    cleanup_completion_signal(job->completion);
    free(job);
    errno = pthread_ret;
    return NULL;
}

static bool close_job_poll(struct dmabuf_close_job *job, int *error)
{
    bool done;

    pthread_check(pthread_mutex_lock(&job->lock));
    done = job->done;
    if (done)
        *error = job->error;
    pthread_check(pthread_mutex_unlock(&job->lock));
    return done;
}

static bool transfer_job_finish_locked(
    struct dmabuf_registration *registration,
    struct vrtd_resp_dmabuf_transfer *response, uint16_t *result)
{
    struct dmabuf_transfer_job *job = registration->transfer_job;
    ssize_t completed;

    if (!atomic_load_explicit(&job->done, memory_order_acquire))
        return false;
    completed = job->bytes_completed;
    registration->buffer_fd = job->buffer_fd;
    job->buffer_fd = -1;
    registration->transfer_job = NULL;
    registration->state = DMABUF_REGISTRATION_IDLE;
    if (response != NULL) {
        int error = completed < 0 ? -(int)completed : 0;

        response->request_cookie = job->request.request_cookie;
        response->bytes_completed =
            completed < 0 || (uint64_t)completed > job->request.length ?
                0 : (uint64_t)completed;
        /* EIO from a transfer is the device refusing the DMA, which the client
         * can retry, so it does not share the import path's answer for it. */
        if (completed < 0)
            *result = error == EIO ? VRTD_RET_TRANSFER_FAILED :
                                      import_error_to_vrtd_ret(error);
        else if ((uint64_t)completed != job->request.length)
            *result = VRTD_RET_TRANSFER_FAILED;
        else
            *result = VRTD_RET_OK;
    }
    transfer_job_release(job);
    return true;
}

static void registration_abandon_import_locked(
    struct dmabuf_registry *registry,
    struct dmabuf_registration *registration)
{
    struct dmabuf_import_job *job = registration->job;
    int imported_fd = -1;
    bool done;

    pthread_check(pthread_mutex_lock(&job->lock));
    done = job->done;
    if (done) {
        imported_fd = job->imported_fd;
        job->imported_fd = -1;
    } else {
        job->abandoned = true;
    }
    pthread_check(pthread_mutex_unlock(&job->lock));
    if (!done) {
        registration->state = DMABUF_REGISTRATION_ABANDONED;
        registration->owner_conn_id = 0;
        return;
    }
    registration->job = NULL;
    /* the slot holds its charge against the session until it is released, and
     * only the job ever learns the size */
    registration->exported_size = job->exported_size;
    import_job_release(job);
    if (imported_fd < 0) {
        registration_advance(registry, registration);
        return;
    }
    registration->buffer_fd = imported_fd;
    registration->state = DMABUF_REGISTRATION_IDLE;
    registration->owner_conn_id = 0;
    registration_start_close_locked(registry, registration, true);
}

static void registration_advance(
    struct dmabuf_registry *registry,
    struct dmabuf_registration *registration)
{
    uint64_t generation = registration->generation;
    struct dmabuf_import_endpoint *endpoint = registration->endpoint;

    memset(registration, 0, sizeof(*registration));
    registration->buffer_fd = -1;
    endpoint_put_after_registry_unlock(registry, endpoint);
    if (generation == UINT64_MAX) {
        registration->generation = generation;
        registration->state = DMABUF_REGISTRATION_RETIRED;
    } else {
        registration->generation = generation + 1;
    }
}

static bool registration_start_close_locked(
    struct dmabuf_registry *registry,
    struct dmabuf_registration *registration, bool orphaned)
{
    struct dmabuf_close_job *job = close_job_create(
        &registry->ops, registry->task_group, registry->completion,
        registration->buffer_fd);

    if (job == NULL)
        return false;
    registration->state = DMABUF_REGISTRATION_CLOSING;
    registration->buffer_fd = -1;
    registration->close_job = job;
    if (orphaned)
        registration->owner_conn_id = 0;
    return true;
}

static void registration_discard_fd_locked(
    struct dmabuf_registry *registry,
    struct dmabuf_registration *registration, int fd)
{
    registration->buffer_fd = fd;
    registration->state = DMABUF_REGISTRATION_IDLE;
    registration->owner_conn_id = 0;
    (void)registration_start_close_locked(registry, registration, true);
}

static struct dmabuf_registration *find_free_slot(
    struct dmabuf_registry *registry, uint32_t *handle)
{
    uint32_t i;

    for (i = 0; i < VRTD_DMABUF_MAX_REGISTRATIONS; i++) {
        if (registry->slots[i].state == DMABUF_REGISTRATION_FREE) {
            *handle = i;
            return &registry->slots[i];
        }
    }
    return NULL;
}

/*
 * A connection belongs to exactly one uid, so everything charged to a session
 * is also charged to that user. The user totals are therefore the outer bound,
 * which is what lets a single overflow guard cover both.
 */
static bool owner_has_object_quota(struct dmabuf_registry *registry,
                                   uint64_t owner_conn_id, uid_t owner_uid)
{
    uint32_t session_objects = 0;
    uint32_t user_objects = 0;
    uint32_t i;

    for (i = 0; i < VRTD_DMABUF_MAX_REGISTRATIONS; i++) {
        struct dmabuf_registration *registration = &registry->slots[i];

        if (registration->quota_owner_conn_id == 0 ||
            registration->quota_owner_uid != owner_uid)
            continue;
        user_objects++;
        if (registration->quota_owner_conn_id == owner_conn_id)
            session_objects++;
    }
    if (session_objects >= registry->limits.max_session_registrations)
        return false;
    /*
     * A user allowance the pool exhausts first is not a constraint, and letting
     * it refuse here would report a spent quota where the shared pool is what
     * ran out.
     */
    if (registry->limits.max_user_registrations < VRTD_DMABUF_MAX_REGISTRATIONS &&
        user_objects >= registry->limits.max_user_registrations)
        return false;
    return true;
}

static bool quota_limits_are_valid(
    uint32_t max_session_registrations, uint64_t max_session_bytes,
    uint32_t max_user_registrations, uint64_t max_user_bytes)
{
    return max_session_registrations != 0 &&
           max_session_registrations <= VRTD_DMABUF_MAX_REGISTRATIONS &&
           max_session_bytes != 0 &&
           max_user_registrations != 0 &&
           max_user_registrations <= VRTD_DMABUF_MAX_REGISTRATIONS &&
           max_user_bytes != 0;
}

static bool quota_admits(uint64_t charged, uint64_t limit, uint64_t requested)
{
    if (charged > limit)
        return false;
    return requested <= limit - charged;
}

/*
 * Charges what has settled, which makes the byte limits soft where the object
 * limits are exact. A registration still importing has no exported size yet,
 * because that size comes from the descriptor the import reads, so several
 * requests admitted before any of them settles are all measured against the
 * same total and can overshoot the limit by one registration each.
 *
 * The object limits cap that overshoot, since a session cannot have more
 * imports in flight than its registration allowance. Making the bytes exact
 * would mean reserving a size that is not known until the import finishes, and
 * a reservation that has to guess is worse than an overshoot with a bound.
 */
static bool owner_has_byte_quota(struct dmabuf_registry *registry,
                                 uint64_t owner_conn_id, uid_t owner_uid,
                                 uint64_t exported_size)
{
    uint64_t session_bytes = 0;
    uint64_t user_bytes = 0;
    uint32_t i;

    for (i = 0; i < VRTD_DMABUF_MAX_REGISTRATIONS; i++) {
        struct dmabuf_registration *registration = &registry->slots[i];

        if (registration->quota_owner_conn_id == 0 ||
            registration->quota_owner_uid != owner_uid)
            continue;
        if (UINT64_MAX - user_bytes < registration->exported_size)
            return false;
        user_bytes += registration->exported_size;
        if (registration->quota_owner_conn_id == owner_conn_id)
            session_bytes += registration->exported_size;
    }
    return quota_admits(session_bytes, registry->limits.max_session_bytes,
                        exported_size) &&
           quota_admits(user_bytes, registry->limits.max_user_bytes,
                        exported_size);
}

static uint16_t import_error_to_vrtd_ret(int error)
{
    switch (error) {
    case EBADF:
    case EINVAL:
    case E2BIG:
    case EOVERFLOW:
        return VRTD_RET_INVALID_ARGUMENT;
    case ENOTTY:
    case ENOSYS:
    case EOPNOTSUPP:
        return VRTD_RET_UNSUPPORTED;
    case ENODEV:
    case ENOENT:
    case ENXIO:
        return VRTD_RET_NOEXIST;
    case EBUSY:
    case EAGAIN:
    case ENOMEM:
    case ENOSPC:
    case EMFILE:
    case ENFILE:
        return VRTD_RET_BUSY;
    default:
        return VRTD_RET_INTERNAL_ERROR;
    }
}

static void reap_orphaned_locked(struct dmabuf_registry *registry)
{
    uint32_t i;

    for (i = 0; i < VRTD_DMABUF_MAX_REGISTRATIONS; i++) {
        struct dmabuf_registration *registration = &registry->slots[i];
        struct dmabuf_import_job *job = NULL;

        switch (registration->state) {
        case DMABUF_REGISTRATION_IDLE:
            if (registration->owner_conn_id == 0)
                (void)registration_start_close_locked(
                    registry, registration, true);
            break;
        case DMABUF_REGISTRATION_TRANSFERRING:
            if (registration->owner_conn_id != 0)
                break;
            if (!transfer_job_finish_locked(registration, NULL, NULL))
                break;
            (void)registration_start_close_locked(
                registry, registration, true);
            break;
        case DMABUF_REGISTRATION_ABANDONED: {
            bool done;

            job = registration->job;
            pthread_check(pthread_mutex_lock(&job->lock));
            done = job->done;
            pthread_check(pthread_mutex_unlock(&job->lock));
            if (!done)
                break;
            registration->job = NULL;
            import_job_abandon(job);
            registration_advance(registry, registration);
            break;
        }
        case DMABUF_REGISTRATION_CLOSING: {
            struct dmabuf_close_job *close_job;
            int error;

            if (registration->owner_conn_id != 0)
                break;
            /* CLOSING is only entered once the job exists, under this lock. */
            close_job = registration->close_job;
            if (!close_job_poll(close_job, &error))
                break;
            registration->close_job = NULL;
            close_job_release(close_job);
            registration_advance(registry, registration);
            break;
        }
        default:
            break;
        }
    }
}

struct dmabuf_registry *dmabuf_registry_create(
    const struct dmabuf_registry_ops *ops,
    const struct dmabuf_registry_limits *limits)
{
    struct dmabuf_registry *registry = calloc(1, sizeof(*registry));
    int pthread_ret;
    uint32_t i;

    if (registry == NULL)
        return NULL;
    registry->ops = ops ? *ops : production_ops;
    if (!registry->ops.qdma_open || !registry->ops.qdma_info_read ||
        !registry->ops.qdma_close || !registry->ops.qpair.add ||
        !registry->ops.qpair.start || !registry->ops.qpair.get_fd ||
        !registry->ops.qpair.stop || !registry->ops.qpair.del ||
        !registry->ops.qpair.transfer ||
        !registry->ops.buffer_import || !registry->ops.fd_size ||
        !registry->ops.close_fd || !registry->ops.thread_create) {
        free(registry);
        errno = EINVAL;
        return NULL;
    }
    registry->limits = limits ? *limits : (struct dmabuf_registry_limits) {
        .max_session_registrations =
            VRTD_DMABUF_DEFAULT_SESSION_REGISTRATIONS,
        .max_session_bytes = VRTD_DMABUF_DEFAULT_SESSION_BYTES,
        .max_user_registrations = VRTD_DMABUF_DEFAULT_USER_REGISTRATIONS,
        .max_user_bytes = VRTD_DMABUF_DEFAULT_USER_BYTES,
        .shutdown_timeout_ms = VRTD_DMABUF_DEFAULT_SHUTDOWN_TIMEOUT_MS,
    };
    if (registry->limits.shutdown_timeout_ms == 0)
        registry->limits.shutdown_timeout_ms =
            VRTD_DMABUF_DEFAULT_SHUTDOWN_TIMEOUT_MS;
    if (!quota_limits_are_valid(registry->limits.max_session_registrations,
                                registry->limits.max_session_bytes,
                                registry->limits.max_user_registrations,
                                registry->limits.max_user_bytes)) {
        free(registry);
        errno = EINVAL;
        return NULL;
    }
    pthread_ret = pthread_mutex_init(&registry->lock, NULL);
    if (pthread_ret != 0)
        goto fail;
    registry->task_group = task_group_create();
    if (registry->task_group == NULL) {
        pthread_ret = errno != 0 ? errno : ENOMEM;
        goto fail_mutex;
    }
    for (i = 0; i < VRTD_DMABUF_MAX_REGISTRATIONS; i++) {
        registry->slots[i].generation = 1;
        registry->slots[i].buffer_fd = -1;
    }
    return registry;
fail_mutex:
    pthread_mutex_destroy(&registry->lock);
fail:
    free(registry);
    errno = pthread_ret;
    return NULL;
}

int cleanup_dmabuf_registry(struct dmabuf_registry *registry)
{
    struct dmabuf_import_endpoint *endpoint_guards[
        VRTD_DMABUF_MAX_REGISTRATIONS] = {0};
    uint32_t i;
    uint32_t endpoint_guard_count = 0;
    int wait_ret;
    int wait_error;
    bool unscheduled_close;

    if (registry == NULL)
        return 0;
    registry_lock(registry);
    for (i = 0; i < VRTD_DMABUF_MAX_REGISTRATIONS; i++) {
        struct dmabuf_registration *registration = &registry->slots[i];

        /* Hold endpoints across the unlocked task-group drain. Deferred
         * releases only move individual slot ownership outside the mutex. */
        if (registration->endpoint != NULL) {
            dmabuf_import_endpoint_get(registration->endpoint);
            endpoint_guards[endpoint_guard_count++] = registration->endpoint;
        }

        if (registration->state == DMABUF_REGISTRATION_REGISTERING ||
            registration->state == DMABUF_REGISTRATION_ABANDONED) {
            struct dmabuf_import_job *job = registration->job;

            if (registration->state == DMABUF_REGISTRATION_REGISTERING) {
                registration_abandon_import_locked(registry, registration);
                if (registration->state == DMABUF_REGISTRATION_ABANDONED) {
                    job = registration->job;
                    registration->job = NULL;
                    registration_advance(registry, registration);
                    import_job_release(job);
                }
            } else {
                registration->job = NULL;
                registration_advance(registry, registration);
                /* The imported descriptor may close synchronously. Shutdown
                 * has exclusive registry ownership, so avoid holding its lock
                 * across that potentially blocking operation. */
                registry_unlock(registry);
                import_job_abandon(job);
                registry_lock(registry);
            }
        } else if (registration->state == DMABUF_REGISTRATION_IDLE) {
            (void)registration_start_close_locked(
                registry, registration, true);
        } else if (registration->state == DMABUF_REGISTRATION_TRANSFERRING ||
                   registration->state == DMABUF_REGISTRATION_CLOSING) {
            /* A job already owns the slot, so orphan it and let the reaper
             * release it when that job finishes. */
            registration->owner_conn_id = 0;
        }
    }
    registry_unlock(registry);

    wait_ret = task_group_wait(
        registry->task_group, registry->limits.shutdown_timeout_ms);
    wait_error = wait_ret == 0 ? 0 : errno;

    registry_lock(registry);
    reap_orphaned_locked(registry);
    registry_unlock(registry);
    if (wait_ret == 0 && task_group_wait(
            registry->task_group, registry->limits.shutdown_timeout_ms) != 0) {
        wait_ret = -1;
        wait_error = errno;
    }
    registry_lock(registry);
    unscheduled_close = false;
    for (i = 0; i < VRTD_DMABUF_MAX_REGISTRATIONS; i++) {
        struct dmabuf_registration *registration = &registry->slots[i];

        if (registration->job != NULL) {
            struct dmabuf_import_job *job = registration->job;

            registration->job = NULL;
            import_job_abandon(job);
        }
        if (registration->close_job != NULL) {
            struct dmabuf_close_job *job = registration->close_job;

            registration->close_job = NULL;
            registration_advance(registry, registration);
            close_job_release(job);
            continue;
        }
        if (registration->transfer_job != NULL) {
            transfer_job_release(registration->transfer_job);
            registration->transfer_job = NULL;
        }
        if (registration->buffer_fd >= 0)
            unscheduled_close = true;
    }
    if (unscheduled_close) {
        registry_unlock(registry);
        for (i = 0; i < endpoint_guard_count; i++)
            dmabuf_import_endpoint_put(endpoint_guards[i]);
        errno = EAGAIN;
        return -1;
    }
    for (i = 0; i < VRTD_DMABUF_MAX_REGISTRATIONS; i++) {
        struct dmabuf_registration *registration = &registry->slots[i];

        endpoint_put_after_registry_unlock(registry, registration->endpoint);
        registration->endpoint = NULL;
    }
    registry_unlock(registry);
    for (i = 0; i < endpoint_guard_count; i++)
        dmabuf_import_endpoint_put(endpoint_guards[i]);
    pthread_mutex_destroy(&registry->lock);
    task_group_put(registry->task_group);
    free(registry);
    if (wait_ret == 0)
        return 0;
    errno = wait_error;
    return -1;
}

void dmabuf_registry_set_completion(struct dmabuf_registry *registry,
                                    struct completion_signal *completion)
{
    if (registry == NULL)
        return;
    registry_lock(registry);
    registry->completion = completion;
    registry_unlock(registry);
}

void dmabuf_registry_maintain(struct dmabuf_registry *registry)
{
    if (registry == NULL)
        return;
    registry_lock(registry);
    reap_orphaned_locked(registry);
    registry_unlock(registry);
}

int dmabuf_registry_update_quotas(
    struct dmabuf_registry *registry, uint32_t max_session_registrations,
    uint64_t max_session_bytes, uint32_t max_user_registrations,
    uint64_t max_user_bytes)
{
    if (registry == NULL ||
        !quota_limits_are_valid(max_session_registrations, max_session_bytes,
                                max_user_registrations, max_user_bytes)) {
        errno = EINVAL;
        return -1;
    }
    registry_lock(registry);
    registry->limits.max_session_registrations = max_session_registrations;
    registry->limits.max_session_bytes = max_session_bytes;
    registry->limits.max_user_registrations = max_user_registrations;
    registry->limits.max_user_bytes = max_user_bytes;
    registry_unlock(registry);
    return 0;
}

uint16_t dmabuf_registry_register_start(
    struct dmabuf_registry *registry, struct device *device,
    uint64_t owner_conn_id, uid_t owner_uid, int dmabuf_fd, uint64_t offset,
    uint64_t length, struct dmabuf_registry_ticket *ticket)
{
    struct dmabuf_registration *registration;
    struct dmabuf_import_job *job;
    uint32_t handle;

    if (registry == NULL || device == NULL ||
        device->dmabuf_import_endpoint == NULL ||
        owner_conn_id == 0 || dmabuf_fd < 0 || length == 0 || ticket == NULL)
        return VRTD_RET_INVALID_ARGUMENT;
    registry_lock(registry);
    reap_orphaned_locked(registry);
    int admission = atomic_load_explicit(
        &device->dmabuf_import_endpoint->admission, memory_order_acquire);
    if (admission == ENDPOINT_ADMISSION_QUIESCED) {
        registry_unlock(registry);
        return VRTD_RET_BUSY;
    }
    if (admission != ENDPOINT_ADMISSION_READY) {
        registry_unlock(registry);
        return VRTD_RET_UNSUPPORTED;
    }
    if (!owner_has_object_quota(registry, owner_conn_id, owner_uid)) {
        registry_unlock(registry);
        return VRTD_RET_QUOTA_EXCEEDED;
    }
    registration = find_free_slot(registry, &handle);
    if (registration == NULL) {
        registry_unlock(registry);
        return VRTD_RET_BUSY;
    }
    job = import_job_create(&registry->ops, registry->task_group,
                            registry->completion,
                            device->dmabuf_import_endpoint, dmabuf_fd,
                            offset, length);
    if (job == NULL) {
        registry_unlock(registry);
        return VRTD_RET_BUSY;
    }
    registration->state = DMABUF_REGISTRATION_REGISTERING;
    registration->owner_conn_id = owner_conn_id;
    registration->quota_owner_conn_id = owner_conn_id;
    registration->quota_owner_uid = owner_uid;
    registration->endpoint = device->dmabuf_import_endpoint;
    dmabuf_import_endpoint_get(registration->endpoint);
    registration->offset = offset;
    registration->length = length;
    registration->exported_size = 0;
    registration->job = job;
    ticket->handle = handle;
    ticket->generation = registration->generation;
    registry_unlock(registry);
    return VRTD_RET_OK;
}

uint16_t dmabuf_registry_register_poll(
    struct dmabuf_registry *registry, uint64_t owner_conn_id,
    struct dmabuf_registry_ticket ticket, bool *done,
    struct vrtd_resp_dmabuf_register *response)
{
    struct dmabuf_registration *registration;
    struct dmabuf_import_job *job;
    int imported_fd = -1;
    int error = 0;
    uint64_t exported_size = 0;

    if (registry == NULL || owner_conn_id == 0 || done == NULL ||
        response == NULL || ticket.handle >= VRTD_DMABUF_MAX_REGISTRATIONS ||
        ticket.generation == 0)
        return VRTD_RET_INVALID_ARGUMENT;
    *done = false;
    registry_lock(registry);
    registration = &registry->slots[ticket.handle];
    if (registration->state != DMABUF_REGISTRATION_REGISTERING ||
        registration->generation != ticket.generation ||
        registration->owner_conn_id != owner_conn_id) {
        registry_unlock(registry);
        *done = true;
        return VRTD_RET_STALE_REGISTRATION_TOKEN;
    }
    job = registration->job;
    if (!import_job_poll(job, &imported_fd, &error, &exported_size,
                         &registration->peer2peer,
                         &registration->transfer_hint)) {
        registry_unlock(registry);
        return VRTD_RET_OK;
    }
    registration->job = NULL;
    import_job_release(job);
    *done = true;
    if (imported_fd < 0) {
        registration_advance(registry, registration);
        registry_unlock(registry);
        return import_error_to_vrtd_ret(error);
    }
    /*
     * The exported size is only known once the job has run, so the byte quota
     * is settled here and the buffer handed straight back if it does not fit.
     * Admitting it first and charging afterwards would let a session hold more
     * than its limit.
     */
    if (!owner_has_byte_quota(registry, owner_conn_id,
                              registration->quota_owner_uid, exported_size)) {
        registration_discard_fd_locked(registry, registration, imported_fd);
        registry_unlock(registry);
        return VRTD_RET_QUOTA_EXCEEDED;
    }
    registration->exported_size = exported_size;
    registration->buffer_fd = imported_fd;
    registration->state = DMABUF_REGISTRATION_IDLE;
    response->registration_token.handle = ticket.handle;
    response->registration_token.reserved = 0;
    response->registration_token.generation = registration->generation;
    response->length = registration->length;
    response->exported_size = exported_size;
    response->peer2peer = registration->peer2peer;
    response->transfer_hint = registration->transfer_hint;
    registry_unlock(registry);
    return VRTD_RET_OK;
}

uint16_t dmabuf_registry_unregister_start(
    struct dmabuf_registry *registry, uint64_t owner_conn_id,
    struct vrtd_dmabuf_registration_token registration_token,
    struct dmabuf_registry_ticket *ticket)
{
    struct dmabuf_registration *registration;

    if (registry == NULL || owner_conn_id == 0 || ticket == NULL ||
        registration_token.reserved != 0 ||
        registration_token.generation == 0 ||
        registration_token.handle >= VRTD_DMABUF_MAX_REGISTRATIONS)
        return VRTD_RET_STALE_REGISTRATION_TOKEN;
    registry_lock(registry);
    registration = &registry->slots[registration_token.handle];
    /* Already transferring, so the slot's job pointer is taken. See above. */
    if (registration->state == DMABUF_REGISTRATION_TRANSFERRING &&
        registration->generation == registration_token.generation &&
        registration->owner_conn_id == owner_conn_id) {
        registry_unlock(registry);
        return VRTD_RET_BUSY;
    }
    if (registration->state != DMABUF_REGISTRATION_IDLE ||
        registration->generation != registration_token.generation ||
        registration->owner_conn_id != owner_conn_id) {
        registry_unlock(registry);
        return VRTD_RET_STALE_REGISTRATION_TOKEN;
    }
    ticket->handle = registration_token.handle;
    ticket->generation = registration_token.generation;
    if (!registration_start_close_locked(registry, registration, false)) {
        registry_unlock(registry);
        return VRTD_RET_BUSY;
    }
    registry_unlock(registry);
    return VRTD_RET_OK;
}

uint16_t dmabuf_registry_unregister_poll(
    struct dmabuf_registry *registry, uint64_t owner_conn_id,
    struct dmabuf_registry_ticket ticket, bool *done)
{
    struct dmabuf_registration *registration;
    int error;

    if (registry == NULL || owner_conn_id == 0 || done == NULL ||
        ticket.handle >= VRTD_DMABUF_MAX_REGISTRATIONS ||
        ticket.generation == 0)
        return VRTD_RET_INVALID_ARGUMENT;
    *done = false;
    registry_lock(registry);
    registration = &registry->slots[ticket.handle];
    if (registration->state != DMABUF_REGISTRATION_CLOSING ||
        registration->generation != ticket.generation ||
        registration->owner_conn_id != owner_conn_id) {
        registry_unlock(registry);
        *done = true;
        return VRTD_RET_STALE_REGISTRATION_TOKEN;
    }
    if (!close_job_poll(registration->close_job, &error)) {
        registry_unlock(registry);
        return VRTD_RET_OK;
    }
    struct dmabuf_close_job *close_job = registration->close_job;
    registration->close_job = NULL;
    registration_advance(registry, registration);
    registry_unlock(registry);
    close_job_release(close_job);
    *done = true;
    return error == 0 ? VRTD_RET_OK : VRTD_RET_INTERNAL_ERROR;
}

uint16_t dmabuf_registry_transfer_start(
    struct dmabuf_registry *registry, uint64_t owner_conn_id,
    const struct vrtd_req_dmabuf_transfer *request,
    struct dmabuf_registry_ticket *ticket)
{
    struct dmabuf_registration *registration;
    struct dmabuf_transfer_job *job;

    if (registry == NULL || owner_conn_id == 0 || request == NULL ||
        ticket == NULL || request->registration_token.reserved != 0 ||
        request->registration_token.generation == 0 ||
        request->registration_token.handle >= VRTD_DMABUF_MAX_REGISTRATIONS ||
        request->flags != 0 || request->reserved != 0 || request->length == 0 ||
        request->length > INT_MAX ||
        request->offset > UINT64_MAX - request->length ||
        request->device_address > UINT64_MAX - request->length)
        return VRTD_RET_INVALID_ARGUMENT;
    if (request->direction == VRTD_DMABUF_TRANSFER_H2C)
        return VRTD_RET_UNSUPPORTED;
    if (request->direction != VRTD_DMABUF_TRANSFER_C2H)
        return VRTD_RET_INVALID_ARGUMENT;
    registry_lock(registry);
    registration = &registry->slots[request->registration_token.handle];
    /* Already transferring, so the slot's job pointer is taken. See above. */
    if (registration->state == DMABUF_REGISTRATION_TRANSFERRING &&
        registration->generation == request->registration_token.generation &&
        registration->owner_conn_id == owner_conn_id) {
        registry_unlock(registry);
        return VRTD_RET_BUSY;
    }
    if (registration->state != DMABUF_REGISTRATION_IDLE ||
        registration->generation != request->registration_token.generation ||
        registration->owner_conn_id != owner_conn_id) {
        registry_unlock(registry);
        return VRTD_RET_STALE_REGISTRATION_TOKEN;
    }
    if (request->offset > registration->length ||
        request->length > registration->length - request->offset) {
        registry_unlock(registry);
        return VRTD_RET_INVALID_ARGUMENT;
    }
    int admission = atomic_load_explicit(
        &registration->endpoint->admission, memory_order_acquire);
    if (admission != ENDPOINT_ADMISSION_READY) {
        registry_unlock(registry);
        return admission == ENDPOINT_ADMISSION_QUIESCED ?
               VRTD_RET_BUSY : VRTD_RET_UNSUPPORTED;
    }
    job = transfer_job_create(registry, registration, request);
    if (job == NULL) {
        registry_unlock(registry);
        return VRTD_RET_BUSY;
    }
    registration->state = DMABUF_REGISTRATION_TRANSFERRING;
    registration->transfer_job = job;
    ticket->handle = request->registration_token.handle;
    ticket->generation = request->registration_token.generation;
    registry_unlock(registry);
    return VRTD_RET_OK;
}

uint16_t dmabuf_registry_transfer_poll(
    struct dmabuf_registry *registry, uint64_t owner_conn_id,
    struct dmabuf_registry_ticket ticket, bool *done,
    struct vrtd_resp_dmabuf_transfer *response)
{
    struct dmabuf_registration *registration;
    uint16_t result;

    if (done != NULL)
        *done = false;
    if (registry == NULL || owner_conn_id == 0 || done == NULL ||
        response == NULL || ticket.handle >= VRTD_DMABUF_MAX_REGISTRATIONS ||
        ticket.generation == 0)
        return VRTD_RET_INVALID_ARGUMENT;
    registry_lock(registry);
    registration = &registry->slots[ticket.handle];
    if (registration->state != DMABUF_REGISTRATION_TRANSFERRING ||
        registration->generation != ticket.generation ||
        registration->owner_conn_id != owner_conn_id) {
        registry_unlock(registry);
        *done = true;
        return VRTD_RET_STALE_REGISTRATION_TOKEN;
    }
    if (!transfer_job_finish_locked(registration, response, &result)) {
        registry_unlock(registry);
        return VRTD_RET_OK;
    }
    registry_unlock(registry);
    *done = true;
    return result;
}

static void revoke_matching(struct dmabuf_registry *registry,
                            uint64_t owner_conn_id, struct device *device)
{
    uint32_t i;

    registry_lock(registry);
    reap_orphaned_locked(registry);
    for (i = 0; i < VRTD_DMABUF_MAX_REGISTRATIONS; i++) {
        struct dmabuf_registration *registration = &registry->slots[i];

            if ((registration->state != DMABUF_REGISTRATION_REGISTERING &&
                 registration->state != DMABUF_REGISTRATION_IDLE &&
                 registration->state != DMABUF_REGISTRATION_TRANSFERRING &&
                 registration->state != DMABUF_REGISTRATION_CLOSING) ||
            (owner_conn_id != 0 &&
             registration->owner_conn_id != owner_conn_id) ||
            (device != NULL && registration->endpoint !=
                                device->dmabuf_import_endpoint))
            continue;
        if (registration->state == DMABUF_REGISTRATION_REGISTERING) {
            registration_abandon_import_locked(registry, registration);
        } else if (registration->state == DMABUF_REGISTRATION_TRANSFERRING) {
            registration->owner_conn_id = 0;
        } else if (registration->state == DMABUF_REGISTRATION_IDLE) {
            registration->owner_conn_id = 0;
            (void)registration_start_close_locked(
                registry, registration, true);
        } else {
            registration->owner_conn_id = 0;
        }
    }
    registry_unlock(registry);
}

void dmabuf_registry_revoke_owner(struct dmabuf_registry *registry,
                                  uint64_t owner_conn_id)
{
    if (registry != NULL && owner_conn_id != 0)
        revoke_matching(registry, owner_conn_id, NULL);
}

void dmabuf_registry_revoke_device(struct dmabuf_registry *registry,
                                   struct device *device)
{
    if (registry != NULL && device != NULL)
        revoke_matching(registry, 0, device);
}

bool dmabuf_registry_device_has_registrations(
    struct dmabuf_registry *registry, struct device *device)
{
    struct dmabuf_import_endpoint *endpoint;
    bool found = false;
    uint32_t i;

    if (registry == NULL || device == NULL ||
        device->dmabuf_import_endpoint == NULL)
        return false;
    endpoint = device->dmabuf_import_endpoint;
    registry_lock(registry);
    reap_orphaned_locked(registry);
    for (i = 0; i < VRTD_DMABUF_MAX_REGISTRATIONS; i++) {
        if (registry->slots[i].endpoint == endpoint) {
            found = true;
            break;
        }
    }
    registry_unlock(registry);
    return found;
}

struct endpoint_quiescence_cleanup {
    struct dmabuf_registry *registry;
    struct dmabuf_import_endpoint *endpoint;
};

static void cleanup_endpoint_quiescence(void *arg)
{
    struct endpoint_quiescence_cleanup *cleanup = arg;
    int bind_result;

    bind_result = dmabuf_import_endpoint_bind(cleanup->endpoint);
    atomic_store_explicit(&cleanup->endpoint->admission,
                          bind_result == 0 ? ENDPOINT_ADMISSION_READY :
                                             ENDPOINT_ADMISSION_UNSUPPORTED,
                          memory_order_release);
    pthread_check(pthread_mutex_unlock(&cleanup->endpoint->lifecycle_lock));
}

int dmabuf_registry_prepare_device_removal(
    struct dmabuf_registry *registry, struct device *device)
{
    struct dmabuf_import_endpoint *endpoint;
    uint64_t generations[VRTD_DMABUF_MAX_REGISTRATIONS] = {0};
    struct timespec deadline;
    uint32_t i;
    bool found = false;
    bool pending = false;
    bool restore_admission;
    int result = 0;
    int saved_error = 0;

    if (registry == NULL || device == NULL) {
        errno = EINVAL;
        return -1;
    }
    endpoint = device->dmabuf_import_endpoint;
    if (endpoint == NULL)
        return 0;

    /* Callers retain the owning device throughout this operation. */
    struct endpoint_quiescence_cleanup cleanup = {
        .registry = registry,
        .endpoint = endpoint,
    };
    pthread_check(pthread_mutex_lock(&endpoint->lifecycle_lock));
    atomic_store_explicit(&endpoint->admission, ENDPOINT_ADMISSION_QUIESCED,
                          memory_order_release);
    pthread_cleanup_push(cleanup_endpoint_quiescence, &cleanup);

    registry_lock(registry);
    for (i = 0; i < VRTD_DMABUF_MAX_REGISTRATIONS; i++) {
        if (registry->slots[i].endpoint == endpoint)
            generations[i] = registry->slots[i].generation;
        if (generations[i] != 0)
            found = true;
    }
    registry_unlock(registry);

    if (found)
        dmabuf_registry_revoke_device(registry, device);
    deadline_after_ms(&deadline, registry->limits.shutdown_timeout_ms);

    for (;;) {
        struct timespec now;

        dmabuf_registry_maintain(registry);
        pending = false;
        registry_lock(registry);
        for (i = 0; i < VRTD_DMABUF_MAX_REGISTRATIONS; i++) {
            struct dmabuf_registration *registration = &registry->slots[i];

            if (generations[i] == 0)
                continue;
            if (registration->generation == generations[i] &&
                registration->state != DMABUF_REGISTRATION_RETIRED) {
                pending = true;
                break;
            }
        }
        registry_unlock(registry);
        if (!pending)
            goto out;
        monotonic_now(&now);
        if (now.tv_sec > deadline.tv_sec ||
            (now.tv_sec == deadline.tv_sec &&
             now.tv_nsec >= deadline.tv_nsec))
            break;
        task_group_wait_for_change(registry->task_group, 10);
    }

    result = -1;
    saved_error = ETIMEDOUT;

out:
    /*
     * Removing a device prepares it here and then tears it down, which reaches
     * this twice, so only the pass that had a queue pair to release says it
     * released one.
     */
    if (result == 0) {
        bool was_bound = dmabuf_import_endpoint_is_bound(endpoint);

        if (dmabuf_import_endpoint_unbind(endpoint) != 0) {
            result = -1;
            saved_error = errno != 0 ? errno : EIO;
        } else if (was_bound) {
            LOG(LOG_INFO, "Dma-buf transfer qpair released for %s",
                device->path ? device->path : "(unknown)");
        }
    }
    restore_admission = result != 0;
    /* Running the handler restores admission and unlocks. On success there is
     * nothing to restore, so the unlock is done here instead. */
    pthread_cleanup_pop(restore_admission);
    if (!restore_admission)
        pthread_check(pthread_mutex_unlock(&endpoint->lifecycle_lock));
    if (result != 0)
        errno = saved_error;
    return result;
}

void dmabuf_registry_cancel_device_removal(
    struct dmabuf_registry *registry, struct device *device)
{
    if (registry == NULL || device == NULL ||
        device->dmabuf_import_endpoint == NULL)
        return;
    struct dmabuf_import_endpoint *endpoint =
        device->dmabuf_import_endpoint;
    int bind_result;

    pthread_check(pthread_mutex_lock(&endpoint->lifecycle_lock));
    bind_result = dmabuf_import_endpoint_bind(endpoint);
    atomic_store_explicit(&endpoint->admission,
                          bind_result == 0 ? ENDPOINT_ADMISSION_READY :
                                             ENDPOINT_ADMISSION_UNSUPPORTED,
                          memory_order_release);
    pthread_check(pthread_mutex_unlock(&endpoint->lifecycle_lock));
    if (bind_result != 0)
        LOG(LOG_WARNING,
            "Dma-buf transfer qpair unavailable for %s after reset: %m",
            device->path ? device->path : "(unknown)");
}
