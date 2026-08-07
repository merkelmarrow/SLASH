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
 * @file dmabuf_endpoint.h
 * @brief The per-device dma-buf import endpoint and the job task group.
 *
 * The registry owns registration slots and the jobs that fill them, and both of
 * those are per registration. The two objects here are not. An import endpoint
 * is the single QDMA queue pair a device uses for dma-buf transfers, shared by
 * every registration against that device and outliving all of them. A task
 * group is the one count of jobs still running, which is what shutdown and
 * device removal wait on.
 *
 * Both are reference counted, because a job runs on a detached thread and can
 * outlive the slot that started it and the registry itself.
 */

#ifndef VRTD_DMABUF_ENDPOINT_H
#define VRTD_DMABUF_ENDPOINT_H

#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <sys/types.h>

#include <slash/qdma.h>

struct dmabuf_registry;

/*
 * Every pthread call checked this way locks or unlocks an already initialised
 * object with valid arguments, so a failure means the caller would carry on
 * without the lock it believes it holds. There is nothing to report to, so
 * stop. Initialisation is reported instead, since it can genuinely fail on
 * resource exhaustion, and destruction is not checked at all.
 */
static inline void pthread_check(int result)
{
    if (result != 0)
        abort();
}

struct dmabuf_qpair_ops {
    int (*add)(struct slash_qdma *, struct slash_qdma_qpair_add *);
    int (*start)(struct slash_qdma *, uint32_t);
    int (*get_fd)(struct slash_qdma *, uint32_t, int);
    int (*stop)(struct slash_qdma *, uint32_t);
    int (*del)(struct slash_qdma *, uint32_t);
    ssize_t (*transfer)(int qpair_fd, int buffer_fd, uint64_t buffer_offset,
                        uint64_t device_address, uint64_t length,
                        uint32_t direction);
};

/**
 * @brief Every kernel and thread call the dma-buf path makes.
 *
 * The daemon installs one production table and never varies it, so this is
 * indirection for the tests alone. None of these calls can be exercised on a
 * build machine, and a test that cannot fail an import or a queue pair
 * creation cannot cover the paths that release a half-built registration,
 * which is where descriptors and slots leak.
 */
struct dmabuf_registry_ops {
    struct slash_qdma *(*qdma_open)(const char *);
    int (*qdma_info_read)(struct slash_qdma *, struct slash_qdma_info *);
    int (*qdma_close)(struct slash_qdma *);
    struct dmabuf_qpair_ops qpair;
    int (*buffer_import)(struct slash_qdma *, int, uint64_t, uint64_t,
                         uint32_t *, enum slash_qdma_transfer_hint *);
    int (*fd_size)(int, uint64_t *);
    int (*close_fd)(int);
    int (*thread_create)(pthread_t *, const pthread_attr_t *,
                         void *(*)(void *), void *);
};

/**
 * @brief Whether an endpoint will accept new registrations.
 *
 * QUIESCED is temporary and set while a device is being removed or reset, so a
 * request that meets it is refused as busy rather than as unsupported.
 */
enum endpoint_admission {
    ENDPOINT_ADMISSION_UNSUPPORTED = 0,
    ENDPOINT_ADMISSION_READY,
    ENDPOINT_ADMISSION_QUIESCED,
};

/*
 * The endpoint holds C11 atomics, which C++ cannot name, and the daemon's
 * tests are C++. They only ever hold the pointer, so the layout stays hidden
 * from them and the type is opaque there.
 */
#ifdef __cplusplus
struct dmabuf_import_endpoint;
#else
#include <stdatomic.h>

/**
 * @brief The queue pair a device's dma-buf transfers run on.
 *
 * @c lock covers the queue pair state, and @c lifecycle_lock serialises the
 * quiesce and rebind sequences that span a whole device removal. They are
 * separate because a transfer needs the former while a removal holds the
 * latter across a wait.
 */
struct dmabuf_import_endpoint {
    atomic_uint references;
    pthread_mutex_t lock;
    pthread_mutex_t lifecycle_lock;
    struct dmabuf_registry_ops ops;
    struct slash_qdma *qdma;
    uint32_t qid;
    int transfer_fd;
    bool qpair_created;
    bool qpair_started;
    atomic_int admission;
};
#endif

/** @brief The count of running jobs. Opaque: only the calls below touch it. */
struct dmabuf_task_group;

/**
 * @brief Create a task group holding one reference.
 * @return Heap-allocated group on success, NULL on failure.
 */
struct dmabuf_task_group *task_group_create(void);

/**
 * @brief Drop a reference, freeing the group with the last one.
 * @param group The group to release.
 */
void task_group_put(struct dmabuf_task_group *group);

/**
 * @brief Count a job in, taking a reference on the group for it.
 * @param group The group to join.
 */
void task_group_start(struct dmabuf_task_group *group);

/**
 * @brief Count a finished job out and drop the reference it held.
 * @param group The group to leave.
 */
void task_group_done(struct dmabuf_task_group *group);

/**
 * @brief Wait for the group to empty.
 *
 * @param group      The group to wait on.
 * @param timeout_ms How long to wait.
 * @return 0 once no job is running, -1 with errno set to ETIMEDOUT otherwise.
 */
int task_group_wait(struct dmabuf_task_group *group, uint32_t timeout_ms);

/**
 * @brief Wait for the count of running jobs to move.
 *
 * Distinct from @ref task_group_wait because a caller polling other state
 * alongside the count needs to be woken by any change, not only by the last
 * job finishing.
 *
 * @param group      The group to wait on.
 * @param timeout_ms How long to wait before returning regardless.
 */
void task_group_wait_for_change(struct dmabuf_task_group *group,
                                uint32_t timeout_ms);

/**
 * @brief Open a device's dma-buf queue pair, holding one reference.
 *
 * @param registry    Registry whose operations the endpoint copies.
 * @param device_path QDMA character device to open.
 * @return Endpoint on success, NULL on failure with errno set.
 */
struct dmabuf_import_endpoint *dmabuf_import_endpoint_create(
    struct dmabuf_registry *registry, const char *device_path);

/**
 * @brief Take a reference on an endpoint.
 * @param endpoint The endpoint to reference.
 */
void dmabuf_import_endpoint_get(struct dmabuf_import_endpoint *endpoint);

/**
 * @brief Drop a reference, tearing down the queue pair with the last one.
 *
 * The teardown blocks, so callers must not hold the registry lock across this.
 *
 * @param endpoint The endpoint to release. May be NULL (no-op).
 */
void dmabuf_import_endpoint_put(struct dmabuf_import_endpoint *endpoint);

/**
 * @brief Create and start the queue pair, and open its transfer descriptor.
 * @param endpoint The endpoint to bind.
 * @return 0 on success, -1 with errno set on failure.
 */
int dmabuf_import_endpoint_bind(struct dmabuf_import_endpoint *endpoint);

/**
 * @brief Close the transfer descriptor and delete the queue pair.
 * @param endpoint The endpoint to unbind.
 * @return 0 on success, -1 if the queue pair could not be deleted.
 */
int dmabuf_import_endpoint_unbind(struct dmabuf_import_endpoint *endpoint);

/**
 * @brief Whether a queue pair currently exists for this endpoint.
 *
 * Lets a caller tell releasing a queue pair from finding none to release,
 * because unbinding an endpoint twice succeeds both times.
 *
 * @param endpoint The endpoint to query.
 * @return True if a queue pair or its descriptor is still held.
 */
bool dmabuf_import_endpoint_is_bound(struct dmabuf_import_endpoint *endpoint);

#endif // VRTD_DMABUF_ENDPOINT_H
