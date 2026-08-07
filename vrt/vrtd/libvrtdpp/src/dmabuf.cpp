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
 * @file dmabuf.cpp
 *
 * Implementation of the vrtd::DmabufRegistration C++ wrapper.
 *
 * The handle keeps a weak reference to the session connection instead of to
 * the Session object, so it survives a session move and can tell a closed
 * connection from a destroyed one without dereferencing a dangling pointer.
 */

#include <vrtd/dmabuf.hpp>
#include <vrtd/session.hpp>

#include "connection_guard.hpp"

#include <utility>

namespace vrtd {

DmabufTransferError::DmabufTransferError(vrtd_ret errorCode,
                                         uint64_t bytesCompleted) noexcept
    : Error(errorCode)
    , bytesCompleted(bytesCompleted)
{
}

DmabufRegistration::DmabufRegistration(
    std::weak_ptr<detail::SessionConnection> connection,
    uint32_t deviceNum,
    const vrtd_dmabuf_registration& registration) noexcept
    : connection(std::move(connection))
    , deviceNum(deviceNum)
    , registration(registration)
    , released(false)
{
}

DmabufRegistration::~DmabufRegistration()
{
    if (released) {
        return;
    }

    // A registration the daemon still holds is revoked when the connection
    // closes, so a failure here cannot leak it indefinitely.
    try {
        (void)release();
    } catch (...) {
    }
}

DmabufRegistration::DmabufRegistration(DmabufRegistration&& other) noexcept
    : connection(std::move(other.connection))
    , deviceNum(other.deviceNum)
    , registration(other.registration)
    , released(other.released)
{
    other.released = true;
}

DmabufRegistration& DmabufRegistration::operator=(
    DmabufRegistration&& other) noexcept
{
    if (this == &other) {
        return *this;
    }

    if (!released) {
        try {
            (void)release();
        } catch (...) {
        }
    }

    connection = std::move(other.connection);
    deviceNum = other.deviceNum;
    registration = other.registration;
    released = other.released;
    other.released = true;

    return *this;
}

vrtd_ret DmabufRegistration::release()
{
    std::shared_ptr<detail::SessionConnection> owner = connection.lock();
    if (!owner) {
        // Report the same way a closed session does, so a caller sees one
        // outcome for "the session this handle belongs to is gone".
        released = true;
        return VRTD_RET_BAD_LIB_CALL;
    }

    vrtd_ret ret;
    try {
        detail::ConnectionGuard guard(owner);
        ret = vrtd_dmabuf_unregister(guard.fd(), &registration);
    } catch (const Error&) {
        released = true;
        throw;
    }

    // Only a busy registration is still usable, so only that keeps the handle
    // armed for a retry.
    if (ret != VRTD_RET_BUSY) {
        released = true;
    }

    return ret;
}

uint64_t DmabufRegistration::transferC2H(uint64_t deviceAddress,
                                         uint64_t offset,
                                         uint64_t length,
                                         uint64_t requestCookie)
{
    if (released) {
        throw Error(VRTD_RET_BAD_LIB_CALL);
    }

    std::shared_ptr<detail::SessionConnection> owner = connection.lock();
    if (!owner) {
        throw Error(VRTD_RET_BAD_LIB_CALL);
    }

    detail::ConnectionGuard guard(owner);

    uint64_t bytesCompleted = 0;
    vrtd_ret ret = vrtd_dmabuf_transfer_c2h(guard.fd(), &registration,
                                            deviceAddress, offset, length,
                                            requestCookie, &bytesCompleted);
    if (ret == VRTD_RET_TRANSFER_FAILED) {
        throw DmabufTransferError(ret, bytesCompleted);
    }
    if (ret != VRTD_RET_OK) {
        throw Error(ret);
    }

    return bytesCompleted;
}

void DmabufRegistration::unregister()
{
    if (released) {
        return;
    }

    vrtd_ret ret = release();
    if (ret != VRTD_RET_OK) {
        throw Error(ret);
    }
}

} // namespace vrtd
