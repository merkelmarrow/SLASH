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
 * @file dmabuf_endpoint.c
 * @brief Queue pair lifecycle and job counting for dma-buf transfers.
 */

#include "dmabuf_endpoint.h"
/* For registry->ops, which dmabuf_import_endpoint_create() copies. The
 * dependency runs this way only because that signature takes a registry. */
#include "dmabuf_registry.h"
#include "qdma_policy.h"
#include "utils.h"

#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <time.h>

#define DMABUF_QPAIR_DEL_ATTEMPTS 3u
#define DMABUF_QPAIR_DEL_RETRY_NS 1000000L

struct dmabuf_task_group {
    pthread_mutex_t lock;
    pthread_cond_t condition;
    atomic_uint references;
    uint32_t active;
};

struct dmabuf_task_group *task_group_create(void)
{
    struct dmabuf_task_group *group = calloc(1, sizeof(*group));
    pthread_condattr_t attr;

    if (group == NULL)
        return NULL;
    if (pthread_mutex_init(&group->lock, NULL) != 0)
        goto fail;
    if (pthread_condattr_init(&attr) != 0)
        goto fail_mutex;
    if (pthread_condattr_setclock(&attr, CLOCK_MONOTONIC) != 0)
        goto fail_attr;
    if (pthread_cond_init(&group->condition, &attr) != 0)
        goto fail_attr;
    pthread_condattr_destroy(&attr);
    atomic_init(&group->references, 1);
    return group;

fail_attr:
    pthread_condattr_destroy(&attr);
fail_mutex:
    pthread_mutex_destroy(&group->lock);
fail:
    free(group);
    return NULL;
}

void task_group_put(struct dmabuf_task_group *group)
{
    if (atomic_fetch_sub_explicit(&group->references, 1,
                                  memory_order_acq_rel) != 1)
        return;
    pthread_cond_destroy(&group->condition);
    pthread_mutex_destroy(&group->lock);
    free(group);
}

void task_group_start(struct dmabuf_task_group *group)
{
    atomic_fetch_add_explicit(&group->references, 1, memory_order_relaxed);
    pthread_check(pthread_mutex_lock(&group->lock));
    group->active++;
    pthread_check(pthread_mutex_unlock(&group->lock));
}

void task_group_done(struct dmabuf_task_group *group)
{
    pthread_check(pthread_mutex_lock(&group->lock));
    assert(group->active > 0);
    group->active--;
    pthread_check(pthread_cond_broadcast(&group->condition));
    pthread_check(pthread_mutex_unlock(&group->lock));
    task_group_put(group);
}

/* Every wait below is a cancellation point, and the flash worker runs
 * dmabuf_registry_prepare_device_removal() with cancellation enabled, so a
 * cancel arriving here would otherwise leave the group lock held and deadlock
 * whichever thread next tries to take it. */
static void cleanup_mutex_unlock(void *arg)
{
    pthread_check(pthread_mutex_unlock(arg));
}

int task_group_wait(struct dmabuf_task_group *group, uint32_t timeout_ms)
{
    struct timespec deadline;
    int ret = 0;

    deadline_after_ms(&deadline, timeout_ms);
    pthread_check(pthread_mutex_lock(&group->lock));
    pthread_cleanup_push(cleanup_mutex_unlock, &group->lock);
    while (group->active != 0 && ret == 0)
        ret = pthread_cond_timedwait(
            &group->condition, &group->lock, &deadline);
    pthread_cleanup_pop(1);
    if (ret == 0)
        return 0;
    errno = ret;
    return -1;
}

void task_group_wait_for_change(struct dmabuf_task_group *group,
                                uint32_t timeout_ms)
{
    struct timespec deadline;

    deadline_after_ms(&deadline, timeout_ms);
    pthread_check(pthread_mutex_lock(&group->lock));
    pthread_cleanup_push(cleanup_mutex_unlock, &group->lock);
    (void)pthread_cond_timedwait(&group->condition, &group->lock, &deadline);
    pthread_cleanup_pop(1);
}

static int endpoint_unbind_locked(
    struct dmabuf_import_endpoint *endpoint)
{
    unsigned int attempt;
    int result;

    if (endpoint->transfer_fd >= 0) {
        (void)endpoint->ops.close_fd(endpoint->transfer_fd);
        endpoint->transfer_fd = -1;
    }
    if (endpoint->qpair_started) {
        errno = 0;
        result = endpoint->ops.qpair.stop(
            endpoint->qdma, endpoint->qid);
        if (result == 0 || (result < 0 && errno == ENOENT))
            endpoint->qpair_started = false;
    }
    if (!endpoint->qpair_created)
        return 0;
    /*
     * A queue pair with a transfer still in flight refuses deletion, and the
     * descriptor was closed above, so the retries cover the window in which
     * the driver is still finishing that transfer. Giving up leaves the queue
     * pair behind, which the caller reports rather than papers over.
     */
    for (attempt = 0; attempt < DMABUF_QPAIR_DEL_ATTEMPTS; attempt++) {
        errno = 0;
        result = endpoint->ops.qpair.del(endpoint->qdma, endpoint->qid);
        if (result == 0 || (result < 0 && errno == ENOENT)) {
            endpoint->qpair_created = false;
            endpoint->qpair_started = false;
            return 0;
        }
        if (attempt + 1 < DMABUF_QPAIR_DEL_ATTEMPTS) {
            const struct timespec delay = {
                .tv_nsec = DMABUF_QPAIR_DEL_RETRY_NS,
            };

            (void)nanosleep(&delay, NULL);
        }
    }
    return -1;
}

static int endpoint_bind_locked(struct dmabuf_import_endpoint *endpoint)
{
    struct slash_qdma_qpair_add qpair = {
        .size = sizeof(qpair),
        .mode = VRTD_QDMA_Q_MODE_MM,
        .dir_mask = VRTD_QDMA_DIR_C2H,
        .mm_channel = VRTD_QDMA_DMABUF_CHANNEL,
        .h2c_ring_sz = VRTD_QDMA_DEFAULT_RING_SIZE_INDEX,
        .c2h_ring_sz = VRTD_QDMA_DEFAULT_RING_SIZE_INDEX,
        .cmpt_ring_sz = VRTD_QDMA_DEFAULT_RING_SIZE_INDEX,
    };

    if (endpoint->transfer_fd >= 0)
        return 0;
    if (endpoint->qpair_created && endpoint_unbind_locked(endpoint) != 0)
        return -1;
    if (endpoint->ops.qpair.add(endpoint->qdma, &qpair) != 0)
        return -1;
    endpoint->qid = qpair.qid;
    endpoint->qpair_created = true;
    if (endpoint->ops.qpair.start(endpoint->qdma, endpoint->qid) != 0)
        goto fail;
    endpoint->qpair_started = true;
    endpoint->transfer_fd = endpoint->ops.qpair.get_fd(
        endpoint->qdma, endpoint->qid, O_CLOEXEC);
    if (endpoint->transfer_fd >= 0) {
        return 0;
    }

fail:
    {
        int error = errno;

        endpoint->transfer_fd = -1;
        (void)endpoint_unbind_locked(endpoint);
        errno = error;
    }
    return -1;
}

/*
 * Binding and unbinding disable cancellation because they leave the queue pair
 * half built if interrupted, and the flash worker reaches both with
 * cancellation enabled while removing a device.
 */
int dmabuf_import_endpoint_bind(struct dmabuf_import_endpoint *endpoint)
{
    int cancel_state;
    int result;

    pthread_check(pthread_setcancelstate(PTHREAD_CANCEL_DISABLE,
                                         &cancel_state));
    pthread_check(pthread_mutex_lock(&endpoint->lock));
    result = endpoint_bind_locked(endpoint);
    pthread_check(pthread_mutex_unlock(&endpoint->lock));
    pthread_check(pthread_setcancelstate(cancel_state, NULL));
    return result;
}

int dmabuf_import_endpoint_unbind(struct dmabuf_import_endpoint *endpoint)
{
    int cancel_state;
    int result;

    pthread_check(pthread_setcancelstate(PTHREAD_CANCEL_DISABLE,
                                         &cancel_state));
    pthread_check(pthread_mutex_lock(&endpoint->lock));
    result = endpoint_unbind_locked(endpoint);
    pthread_check(pthread_mutex_unlock(&endpoint->lock));
    pthread_check(pthread_setcancelstate(cancel_state, NULL));
    return result;
}

bool dmabuf_import_endpoint_is_bound(struct dmabuf_import_endpoint *endpoint)
{
    bool bound;

    pthread_check(pthread_mutex_lock(&endpoint->lock));
    bound = endpoint->transfer_fd >= 0 || endpoint->qpair_created;
    pthread_check(pthread_mutex_unlock(&endpoint->lock));
    return bound;
}

struct dmabuf_import_endpoint *dmabuf_import_endpoint_create(
    struct dmabuf_registry *registry, const char *device_path)
{
    struct dmabuf_import_endpoint *endpoint;
    int error;

    if (registry == NULL || device_path == NULL) {
        errno = EINVAL;
        return NULL;
    }
    endpoint = calloc(1, sizeof(*endpoint));
    if (endpoint == NULL)
        return NULL;
    endpoint->ops = registry->ops;
    endpoint->transfer_fd = -1;
    atomic_init(&endpoint->admission, ENDPOINT_ADMISSION_UNSUPPORTED);
    if (pthread_mutex_init(&endpoint->lock, NULL) != 0) {
        free(endpoint);
        errno = ENOMEM;
        return NULL;
    }
    if (pthread_mutex_init(&endpoint->lifecycle_lock, NULL) != 0) {
        pthread_mutex_destroy(&endpoint->lock);
        free(endpoint);
        errno = ENOMEM;
        return NULL;
    }
    endpoint->qdma = endpoint->ops.qdma_open(device_path);
    if (endpoint->qdma == NULL) {
        pthread_mutex_destroy(&endpoint->lifecycle_lock);
        pthread_mutex_destroy(&endpoint->lock);
        free(endpoint);
        return NULL;
    }
    struct slash_qdma_info info;
    if (endpoint->ops.qdma_info_read(endpoint->qdma, &info) != 0)
        goto fail;
    if (dmabuf_import_endpoint_bind(endpoint) != 0)
        goto fail;
    atomic_store_explicit(&endpoint->admission, ENDPOINT_ADMISSION_READY,
                          memory_order_release);
    atomic_init(&endpoint->references, 1);
    return endpoint;

fail:
    error = errno;
    (void)dmabuf_import_endpoint_unbind(endpoint);
    (void)endpoint->ops.qdma_close(endpoint->qdma);
    pthread_mutex_destroy(&endpoint->lifecycle_lock);
    pthread_mutex_destroy(&endpoint->lock);
    free(endpoint);
    errno = error;
    return NULL;
}

void dmabuf_import_endpoint_get(struct dmabuf_import_endpoint *endpoint)
{
    atomic_fetch_add_explicit(&endpoint->references, 1, memory_order_relaxed);
}

void dmabuf_import_endpoint_put(struct dmabuf_import_endpoint *endpoint)
{
    if (endpoint == NULL ||
        atomic_fetch_sub_explicit(&endpoint->references, 1,
                                  memory_order_acq_rel) != 1)
        return;
    (void)dmabuf_import_endpoint_unbind(endpoint);
    (void)endpoint->ops.qdma_close(endpoint->qdma);
    pthread_mutex_destroy(&endpoint->lifecycle_lock);
    pthread_mutex_destroy(&endpoint->lock);
    free(endpoint);
}
