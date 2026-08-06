/**
 * The MIT License (MIT)
 * Copyright (c) 2025 Advanced Micro Devices, Inc. All rights reserved.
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

#ifndef VRTD_STATE_H
#define VRTD_STATE_H

#include <stdbool.h>
#include <stdint.h>

#include "completion.h"
#include "device.h"
#include "config.h"
#include "serve.h"

struct flash_worker;
struct dmabuf_registry;

/**
 * @brief Service accounting for the handler that retires asynchronous work.
 *
 * Totals accumulate over a reporting window and are summarised onto the unit's
 * status line.  Only the handler can separate the time it spends preparing
 * responses from the time it spends looking for work that has not finished,
 * which is what tells a loop out of capacity from one waiting on a card.
 */
struct vrtd_async_work_stats {
    /** @brief Monotonic nanosecond timestamp the current window opened at. */
    uint64_t window_start_nsec;
    /** @brief Handler invocations in the current window. */
    uint64_t wakeups;
    /** @brief Clients the handler walked past, whether or not they had work.
     *  Only meaningful alongside @ref polls: the difference is the wasted
     *  part of the scan. */
    uint64_t visits;
    /** @brief Clients found with an operation in flight. See @ref visits. */
    uint64_t polls;
    /** @brief Responses the handler prepared. */
    uint64_t completions;
    /** @brief Total time spent inside the handler. */
    uint64_t busy_nsec;
    /** @brief Longest single handler invocation. */
    uint64_t max_nsec;
};

struct vrtd {
    struct config *config;

    struct client_ptr_array clients;
    uint64_t next_conn_id;

    struct device_ptr_array devices;
    struct dmabuf_registry *dmabuf_registry;

    /**
     * @brief Wakeup raised by every worker thread that finishes a job
     * (owning, may be NULL).
     *
     * Must outlive everything that raises it, so it is released last during
     * shutdown.
     */
    struct completion_signal *completions;

    /** @brief Event source watching @ref completions (owning, may be NULL). */
    sd_event_source *completion_source;

    /**
     * @brief Background worker that runs cfgmem (flash) programming off the
     * event-loop thread (owning, may be NULL).
     */
    struct flash_worker *flash_worker;

    /**
     * @brief True while a long-running device operation is running on @ref flash_worker.
     *
     * Cfgmem programming and standalone reset both mutate @ref devices, so
     * while this is set the event loop defers dispatching every other client
     * request (they stay queued until the operation finishes).  This keeps the
     * loop alive to feed the systemd watchdog without racing the worker on the
     * device list.
     */
    bool async_device_op_in_progress;

    /**
     * @brief Client connection IDs whose buffer cleanup is deferred while an
     * async device operation owns @ref devices from the worker thread.
     */
    struct uint64_array deferred_buffer_cleanup_conn_ids;

    /** @brief Service accounting for the deferred work handler. */
    struct vrtd_async_work_stats async_work_stats;
};

#endif // VRTD_STATE_H
