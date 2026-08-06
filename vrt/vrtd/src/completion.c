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
 * @file completion.c
 * @brief Eventfd-backed wakeup used by worker threads to reach the event loop.
 *
 * completion.h states the ordering rule raise and drain rely on.
 */

#define _GNU_SOURCE

#include "completion.h"

#include <errno.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdlib.h>
#include <sys/eventfd.h>
#include <unistd.h>

/**
 * @brief A wakeup channel from the worker threads to the event loop.
 */
struct completion_signal {
    /** @brief Held by the daemon and by every detached worker that may raise. */
    atomic_uint references;
    /** @brief Eventfd raised by workers and cleared by the loop (owning). */
    int fd;
};

struct completion_signal *completion_signal_create(void)
{
    struct completion_signal *completion = calloc(1, sizeof(*completion));

    if (completion == NULL) {
        return NULL;
    }

    completion->fd = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
    if (completion->fd == -1) {
        int error = errno;

        free(completion);
        errno = error;
        return NULL;
    }

    atomic_init(&completion->references, 1);

    return completion;
}

void completion_signal_get(struct completion_signal *completion)
{
    if (completion == NULL) {
        return;
    }

    atomic_fetch_add_explicit(&completion->references, 1,
                              memory_order_relaxed);
}

void cleanup_completion_signal(struct completion_signal *completion)
{
    if (completion == NULL) {
        return;
    }

    if (atomic_fetch_sub_explicit(&completion->references, 1,
                                  memory_order_acq_rel) != 1) {
        return;
    }

    if (completion->fd >= 0) {
        (void) close(completion->fd);
    }

    free(completion);
}

int completion_signal_fd(const struct completion_signal *completion)
{
    return completion != NULL ? completion->fd : -1;
}

void completion_signal_raise(struct completion_signal *completion)
{
    const uint64_t one = 1;

    if (completion == NULL) {
        return;
    }

    /*
     * A write only fails once the counter is one short of UINT64_MAX, which
     * already means an unconsumed wakeup is pending.
     */
    (void) write(completion->fd, &one, sizeof(one));
}

void completion_signal_drain(struct completion_signal *completion)
{
    uint64_t raised = 0;

    if (completion == NULL) {
        return;
    }

    /* One read takes every wakeup raised so far, and EAGAIN means none were. */
    (void) read(completion->fd, &raised, sizeof(raised));
}
