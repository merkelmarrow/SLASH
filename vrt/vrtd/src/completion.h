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
 * @file completion.h
 * @brief Wakes the vrtd event loop when a worker thread finishes a job.
 *
 * vrtd runs blocking device work on threads outside its single-threaded
 * sd-event loop, but only the loop may answer a client.  A completion signal
 * is the channel a worker uses to tell the loop that a result is ready: an
 * eventfd the loop watches for readability.
 *
 * Two orderings keep a completion from being lost.  A worker publishes its
 * result before it raises, and the loop clears the signal before it inspects
 * any result.  The eventfd holds a count, so a worker that finishes midway
 * through an inspection leaves it readable and earns a further pass.
 *
 * The signal must outlive every thread that can raise it.
 *
 * @section lifetime Who holds a reference
 *
 * The signal is reference counted because a worker can outlive the daemon's
 * own reference to it.  Registry teardown gives running jobs a bounded time to
 * finish and then reports @c ETIMEDOUT rather than waiting for a client that
 * may never let go, so a detached job thread can still be holding the signal
 * when shutdown reaches this object.
 *
 * A holder that is joined before the daemon drops its reference therefore
 * needs no reference of its own, which is why the design writer and the flash
 * worker take none.  A detached worker must take one with @ref
 * completion_signal_get and drop it once it can no longer raise.
 */

#ifndef VRTD_COMPLETION_H
#define VRTD_COMPLETION_H

#include <stddef.h>

struct completion_signal;

/**
 * @brief Create a completion signal holding one reference.
 * @return Heap-allocated signal on success, NULL on failure with errno set.
 */
struct completion_signal *completion_signal_create(void);

/**
 * @brief Take a reference, so the holder may raise the signal.
 *
 * @param completion The signal to reference. May be NULL (no-op).
 */
void completion_signal_get(struct completion_signal *completion);

/**
 * @brief Drop a reference, closing the eventfd once the last one goes.
 *
 * The daemon must have removed the event source watching @ref
 * completion_signal_fd before dropping its own reference.  Workers that still
 * hold one keep the eventfd open, so their raises stay harmless rather than
 * writing through a freed pointer.
 *
 * @param completion The signal to release. May be NULL (no-op).
 */
void cleanup_completion_signal(struct completion_signal *completion);

/**
 * @brief The descriptor to register with sd_event_add_io() for EPOLLIN.
 * @param completion The signal to query.
 * @return The eventfd, or -1 if @p completion is NULL.
 */
int completion_signal_fd(const struct completion_signal *completion);

/**
 * @brief Wake the event loop. Safe to call from any thread.
 *
 * The result the loop will read must already be published.
 *
 * @param completion The signal to raise. May be NULL (no-op).
 */
void completion_signal_raise(struct completion_signal *completion);

/**
 * @brief Clear any pending wakeups. Called only from the event-loop thread.
 *
 * Must be called before any result is inspected, so that a worker finishing
 * during the inspection leaves a wakeup behind.
 *
 * @param completion The signal to clear. May be NULL (no-op).
 */
void completion_signal_drain(struct completion_signal *completion);

/**
 * @brief Cleanup helper for use with __attribute__((cleanup)).
 * @param completionp Address of a @c struct @c completion_signal pointer.
 */
static inline
void cleanup_completion_signalp(struct completion_signal **completionp)
{
    if (completionp == NULL) {
        return;
    }

    cleanup_completion_signal(*completionp);

    *completionp = NULL;
}

#endif // VRTD_COMPLETION_H
