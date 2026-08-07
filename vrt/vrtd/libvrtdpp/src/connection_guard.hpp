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
 * @file connection_guard.hpp
 *
 * Not installed. The guard is how libvrtdpp reaches a session's descriptor,
 * and it is deliberately out of reach of anything linking against the library:
 * the lock it takes is not recursive, so code holding one that then destroys a
 * DmabufRegistration on the same session would deadlock against itself.
 */

#ifndef VRTD_LIBVRTDPP_CONNECTION_GUARD_HPP
#define VRTD_LIBVRTDPP_CONNECTION_GUARD_HPP

#include <vrtd/session.hpp>

#include <memory>
#include <mutex>

namespace vrtd {
namespace detail {

/**
 * @internal Holds the connection lock and exposes the live descriptor.
 *
 * Construction throws #VRTD_RET_BAD_LIB_CALL when the connection is gone or
 * already closed, so a caller can never act on a stale descriptor.
 */
class ConnectionGuard {
public:
    explicit ConnectionGuard(const std::shared_ptr<SessionConnection>& conn);

    int fd() const noexcept { return descriptor; }

private:
    std::unique_lock<std::mutex> lock;
    int descriptor = -1;
};

} // namespace detail
} // namespace vrtd

#endif // VRTD_LIBVRTDPP_CONNECTION_GUARD_HPP
