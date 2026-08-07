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

#ifndef VRTD_DMABUF_HPP
#define VRTD_DMABUF_HPP

#include <cstdint>
#include <memory>

#include <vrtd/error.hpp>
#include <vrtd/vrtd.h>

namespace vrtd {

namespace detail {
struct SessionConnection;
}

/**
 * @brief Thrown when a dma-buf transfer fails after partial progress.
 *
 * Carries the byte count the daemon reported, which a plain #vrtd::Error
 * cannot express.
 */
class DmabufTransferError : public Error {
public:
    DmabufTransferError(vrtd_ret errorCode, uint64_t bytesCompleted) noexcept;

    /**
     * @brief Bytes the daemon knows completed before the failure.
     */
    uint64_t getBytesCompleted() const noexcept { return bytesCompleted; }

private:
    uint64_t bytesCompleted;
};

/**
 * @brief RAII handle for a dma-buf range registered with a device.
 *
 * Obtained from @c Session::registerDmabuf(). Destruction releases the
 * registration on a best-effort basis, ignoring errors.
 *
 * @par Lifetime
 * The handle observes the originating session's connection rather than the
 * session object, so it stays valid when that session is moved. If the session
 * is closed or destroyed first, release becomes a no-op because the daemon
 * already revokes every registration a connection owns when it disconnects.
 *
 * @par Blocking
 * Every operation, including the release performed by the destructor, is a
 * synchronous round trip to the daemon and takes the same lock every other
 * request on that session takes. A destructor running while another thread has
 * a request in flight therefore waits for that request, which is a longer wait
 * than a destructor usually implies. Destroy handles where a blocking call is
 * acceptable, or call @c unregister() at a point of your choosing.
 *
 * @warning Not thread-safe. Concurrent calls on the same handle are not
 *          allowed, even though the underlying session is thread-safe.
 *
 * @note Move-only. A moved-from handle is released and owns nothing.
 */
class DmabufRegistration {
public:
    ~DmabufRegistration();

    DmabufRegistration(const DmabufRegistration&)            = delete;
    DmabufRegistration& operator=(const DmabufRegistration&) = delete;

    DmabufRegistration(DmabufRegistration&& other) noexcept;
    DmabufRegistration& operator=(DmabufRegistration&& other) noexcept;

    /**
     * @brief Device index this range is registered with.
     */
    uint32_t getDeviceNum() const noexcept { return deviceNum; }

    /**
     * @brief Length of the registered range in bytes.
     */
    uint64_t getLength() const noexcept { return registration.length; }

    /**
     * @brief Total size the exporter reported for the dma-buf.
     */
    uint64_t getExportedSize() const noexcept
    {
        return registration.exported_size;
    }

    /**
     * @brief Whether the import reported peer capability.
     *
     * Peer capability does not prove the buffer is resident in device memory.
     * Confirm residency with exporter-specific evidence.
     */
    bool isPeerToPeer() const noexcept { return registration.peer2peer != 0; }

    /**
     * @brief Advisory transfer topology hint the import reported.
     *
     * One of enum slash_qdma_transfer_hint.
     */
    uint32_t getTransferHint() const noexcept
    {
        return registration.transfer_hint;
    }

    /**
     * @brief Whether the handle has been released and owns nothing.
     */
    bool isReleased() const noexcept { return released; }

    /**
     * @brief Transfer device data into the registered range.
     *
     * @param deviceAddress Device-side source address.
     * @param offset        Byte offset within the registered range.
     * @param length        Non-zero transfer length in bytes.
     * @param requestCookie Opaque value echoed back by the daemon.
     * @return Bytes completed, always equal to @p length on success.
     *
     * @throws vrtd::DmabufTransferError if the transfer failed, carrying the
     *         bytes the daemon knows completed.
     * @throws vrtd::Error on any other failure, including
     *         @c VRTD_RET_BAD_LIB_CALL when the handle is already released or
     *         its session is gone.
     */
    uint64_t transferC2H(uint64_t deviceAddress,
                         uint64_t offset,
                         uint64_t length,
                         uint64_t requestCookie = 0);

    /**
     * @brief Release the registration.
     *
     * Does nothing when already released. A @c VRTD_RET_BUSY failure leaves the
     * handle armed so the caller can retry; any other failure means the
     * registration can no longer be used and the handle is released.
     *
     * Reports @c VRTD_RET_BAD_LIB_CALL when the originating session is closed
     * or destroyed, because the daemon has already revoked the registration.
     *
     * @throws vrtd::Error on failure.
     */
    void unregister();

private:
    friend class Session;

    DmabufRegistration(std::weak_ptr<detail::SessionConnection> connection,
                       uint32_t deviceNum,
                       const vrtd_dmabuf_registration& registration) noexcept;

    /** Returns the wire result and updates @c released accordingly. */
    vrtd_ret release();

    std::weak_ptr<detail::SessionConnection> connection;
    uint32_t deviceNum = 0;
    vrtd_dmabuf_registration registration{};
    bool released = true;
};

} // namespace vrtd

#endif // VRTD_DMABUF_HPP
