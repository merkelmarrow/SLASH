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

/**
 * @file session.cpp
 *
 * Implementation of the vrtd::Session C++ wrapper.
 *
 * Session manages a single AF_UNIX connection to the vrtd daemon,
 * providing thread-safe request dispatch (via an internal mutex) and
 * RAII resource management.
 *
 * The connection lives in a shared detail::SessionConnection so that handles
 * issued by a session can keep observing it after the session is moved, and
 * can tell a closed connection from a destroyed one without dereferencing the
 * session. detail::ConnectionGuard is the only way to reach the descriptor: it
 * takes the connection lock and rejects a connection that is already closed.
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#include "vrtd/wire.h"
#endif

#include <vrtd/session.hpp>
#include <vrtd/error.hpp>

#include "connection_guard.hpp"

#include <string.h>
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#include <cstdlib>
#include <utility>
#include <string>

namespace vrtd {

namespace {

CfgmemProgramStatus convertCfgmemStatus(const struct vrtd_cfgmem_program_status& raw) {
    CfgmemProgramStatus status;
    status.jobId = raw.job_id;
    status.state = static_cast<CfgmemProgramState>(raw.state);
    status.phase = static_cast<CfgmemProgramPhase>(raw.phase);
    status.bytesWritten = raw.bytes_written;
    status.bytesTotal = raw.bytes_total;
    status.elapsedMsec = raw.elapsed_msec;
    status.result = static_cast<enum vrtd_ret>(raw.result);
    return status;
}

} // namespace

namespace detail {

ConnectionGuard::ConnectionGuard(const std::shared_ptr<SessionConnection>& conn)
{
    if (!conn) {
        throw Error(VRTD_RET_BAD_LIB_CALL);
    }

    lock = std::unique_lock<std::mutex>(conn->mutex);
    if (conn->fd < 0) {
        throw Error(VRTD_RET_BAD_LIB_CALL);
    }

    descriptor = conn->fd;
}

} // namespace detail

Session::Session(const char *socketPath)
: conn(std::make_shared<detail::SessionConnection>()) {
    // When no explicit path is given, honor the VRTD_SOCKET environment
    // variable before falling back to the compiled-in default, so tools like
    // v80-smi can target a non-standard daemon socket the same way
    // vrt::Device does.
    if (socketPath == nullptr) {
        const char *envPath = getenv("VRTD_SOCKET");
        socketPath = (envPath != nullptr && envPath[0] != '\0')
            ? envPath
            : VRTD_STANDARD_PATH;
    }

    int socket = vrtd_connect(socketPath);

    if (socket == -1) {
        throw std::runtime_error(std::string("Failed to open socket ") + strerrordesc_np(errno));
    }

    conn->fd = socket;
}

Session::~Session() noexcept
{
    close();
}

/*
 * The moves below re-seat conn itself, which no lock can cover: a reader has to
 * dereference conn to reach the lock that would protect it. They are therefore
 * the one pair of operations a caller has to keep off other threads, and
 * close() exists for the case where a connection has to be ended from one.
 */
Session::Session(Session&& other) noexcept
    : conn(std::move(other.conn))
{
}

Session& Session::operator=(Session&& other) noexcept
{
    if (this == &other) {
        return *this;
    }

    close();
    conn = std::move(other.conn);

    return *this;
}

uint32_t Session::getNumDevices() const {
    detail::ConnectionGuard guard(conn);

    uint32_t numDevices;

    auto ret = vrtd_get_num_devices(guard.fd(), &numDevices);
    if (ret != VRTD_RET_OK) {
        throw Error(ret);
    }

    return numDevices;
}

Device Session::getDevice(size_t i) const {
    detail::ConnectionGuard guard(conn);

    vrtd_device_info info = {};

    auto ret = vrtd_get_device_info(guard.fd(), i, &info);
    if (ret != VRTD_RET_OK) {
        throw Error(ret);
    }

    return Device(
        i,
        {info.name, strnlen(info.name, sizeof(info.name))},
        {info.pci.bdf, strnlen(info.pci.bdf, sizeof(info.pci.bdf))},
        info.pci.vendor_id,
        info.pci.device_id,
        info.pci.subsystem_vendor_id,
        info.pci.subsystem_device_id,
        static_cast<ShellType>(info.shell_type),
        info.jtag != 0,
        [&](const Device& device, uint8_t num) { return getBar(device, num); },
        [&](const Device& device, const slash_qdma_qpair_add& cfg) { return createQdmaQpair(device, cfg); },
        [&](const Device& device, BufferAllocType type, uint64_t size, uint64_t arg, BufferAllocDir dir, MmChannel mm) {
            return openBuffer(device, type, size, arg, dir, mm);
        },
        [&](const Device& device, uint64_t phys_addr, uint64_t size, BufferAllocDir dir, MmChannel mm) {
            return openBufferRaw(device, phys_addr, size, dir, mm);
        },
        [&](const Device& device, HotplugOp op, uint8_t function) { return hotplugOp(device, op, function); },
        [&](const Device& device, ShellType shellType) { return resetSequence(device, shellType); },
        [&](const Device& device, ShellType shellType, bool jtag) { return setShellState(device, shellType, jtag); },
        [&](const Device& device, int input_fd, ShellType requiredShell) { return designWrite(device, input_fd, requiredShell); },
        [&](const Device& device, std::string_view path, ShellType requiredShell) {
            return designWriteFile(device, path, requiredShell);
        },
        [&](const Device& device, int input_fd, uint8_t bootDevice, uint32_t partition) {
            return cfgmemProgram(device, input_fd, bootDevice, partition);
        },
        [&](const Device& device, std::string_view path, uint8_t bootDevice, uint32_t partition) {
            return cfgmemProgramFile(device, path, bootDevice, partition);
        },
        [&](const Device& device, ClockRegion region) { return getClockRate(device, region); },
        [&](const Device& device, ClockRegion region, uint32_t rate_hz) { return setClockRate(device, region, rate_hz); },
        [&](const Device& device) { return getSensorInfo(device); }
    );
}

Device Session::getDeviceByBdf(std::string_view bdf) const {
    detail::ConnectionGuard guard(conn);

    // Normalize to board-level BDF (DDDD:BB:DD) to match how the daemon
    // stores devices.  Strip function digit if present, and prepend domain
    // 0000: if only one colon (short BDF like "03:00").
    std::string bdf_str(bdf);

    // Strip function digit (.F)
    auto dot = bdf_str.rfind('.');
    if (dot != std::string::npos) {
        bdf_str = bdf_str.substr(0, dot);
    }

    // Prepend default domain if missing
    if (bdf_str.find(':') == bdf_str.rfind(':')) {
        bdf_str = "0000:" + bdf_str;
    }

    uint32_t dev_num = 0;
    auto ret = vrtd_get_device_by_bdf(guard.fd(), bdf_str.c_str(), &dev_num);
    if (ret != VRTD_RET_OK) {
        throw Error(ret);
    }

    vrtd_device_info info = {};
    ret = vrtd_get_device_info(guard.fd(), dev_num, &info);
    if (ret != VRTD_RET_OK) {
        throw Error(ret);
    }

    return Device(
        dev_num,
        {info.name, strnlen(info.name, sizeof(info.name))},
        {info.pci.bdf, strnlen(info.pci.bdf, sizeof(info.pci.bdf))},
        info.pci.vendor_id,
        info.pci.device_id,
        info.pci.subsystem_vendor_id,
        info.pci.subsystem_device_id,
        static_cast<ShellType>(info.shell_type),
        info.jtag != 0,
        [&](const Device& device, uint8_t num) { return getBar(device, num); },
        [&](const Device& device, const slash_qdma_qpair_add& cfg) { return createQdmaQpair(device, cfg); },
        [&](const Device& device, BufferAllocType type, uint64_t size, uint64_t arg, BufferAllocDir dir, MmChannel mm) {
            return openBuffer(device, type, size, arg, dir, mm);
        },
        [&](const Device& device, uint64_t phys_addr, uint64_t size, BufferAllocDir dir, MmChannel mm) {
            return openBufferRaw(device, phys_addr, size, dir, mm);
        },
        [&](const Device& device, HotplugOp op, uint8_t function) { return hotplugOp(device, op, function); },
        [&](const Device& device, ShellType shellType) { return resetSequence(device, shellType); },
        [&](const Device& device, ShellType shellType, bool jtag) { return setShellState(device, shellType, jtag); },
        [&](const Device& device, int input_fd, ShellType requiredShell) { return designWrite(device, input_fd, requiredShell); },
        [&](const Device& device, std::string_view path, ShellType requiredShell) {
            return designWriteFile(device, path, requiredShell);
        },
        [&](const Device& device, int input_fd, uint8_t bootDevice, uint32_t partition) {
            return cfgmemProgram(device, input_fd, bootDevice, partition);
        },
        [&](const Device& device, std::string_view path, uint8_t bootDevice, uint32_t partition) {
            return cfgmemProgramFile(device, path, bootDevice, partition);
        },
        [&](const Device& device, ClockRegion region) { return getClockRate(device, region); },
        [&](const Device& device, ClockRegion region, uint32_t rate_hz) { return setClockRate(device, region, rate_hz); },
        [&](const Device& device) { return getSensorInfo(device); }
    );
}

Bar Session::getBar(const Device& device, uint8_t num) const {
    detail::ConnectionGuard guard(conn);

    slash_ioctl_bar_info barInfo;

    auto ret = vrtd_get_bar_info(guard.fd(), device.getNum(), num, &barInfo);
    if (ret != VRTD_RET_OK) {
        throw Error(ret);
    }

    return Bar(device.getNum(), num, barInfo.usable, barInfo.in_use, barInfo.start_address, barInfo.length, [&](const Bar&bar) { return openBarFile(bar); } );
}

BarFile Session::openBarFile(const Bar& bar) const {
    detail::ConnectionGuard guard(conn);

    slash_bar_file barFile;

    auto ret = vrtd_open_bar_file(guard.fd(), bar.getDeviceNum(), bar.getNum(), &barFile);
    if (ret != VRTD_RET_OK) {
        throw Error(ret);
    }

    return BarFile(barFile);
}

slash_qdma_info Session::getQdmaInfo(const Device& device) const {
    detail::ConnectionGuard guard(conn);

    slash_qdma_info info;
    auto ret = vrtd_qdma_get_info(guard.fd(), device.getNum(), &info);
    if (ret != VRTD_RET_OK) {
        throw Error(ret);
    }

    return info;
}

DmabufRegistration Session::registerDmabuf(
    const Device& device,
    int dmabufFd,
    uint64_t offset,
    uint64_t length
) const {
    detail::ConnectionGuard guard(conn);

    vrtd_dmabuf_registration registration = {};
    auto ret = vrtd_dmabuf_register(guard.fd(), device.getNum(), dmabufFd,
                                    offset, length, &registration);
    if (ret != VRTD_RET_OK) {
        throw Error(ret);
    }

    return DmabufRegistration(conn, device.getNum(), registration);
}

QdmaQpair Session::createQdmaQpair(
    const Device& device,
    const slash_qdma_qpair_add& cfg
) const {
    detail::ConnectionGuard guard(conn);

    slash_qdma_qpair_add tmp = cfg;
    auto ret = vrtd_qdma_qpair_add(guard.fd(), device.getNum(), &tmp);
    if (ret != VRTD_RET_OK) {
        throw Error(ret);
    }

    return QdmaQpair(
        device.getNum(),
        tmp.qid,
        [this, device](const QdmaQpair& qp) { startQdmaQpair(device, qp.getQid()); },
        [this, device](const QdmaQpair& qp) { stopQdmaQpair(device, qp.getQid()); },
        [this, device](const QdmaQpair& qp) { deleteQdmaQpair(device, qp.getQid()); },
        [this, device](const QdmaQpair& qp, uint32_t flags) { return openQdmaQpairFd(device, qp.getQid(), flags); }
    );
}

Buffer Session::openBuffer(
    const Device& device,
    BufferAllocType allocType,
    uint64_t size,
    uint64_t allocArg,
    BufferAllocDir allocDir,
    MmChannel mmChannel
) const {
    detail::ConnectionGuard guard(conn);

    struct vrtd_buffer *raw = nullptr;
    auto ret = vrtd_buffer_open(
        guard.fd(),
        device.getNum(),
        static_cast<uint32_t>(allocType),
        static_cast<uint32_t>(allocDir),
        allocArg,
        size,
        static_cast<vrtd_mm_channel>(static_cast<uint32_t>(mmChannel)),
        &raw
    );
    if (ret != VRTD_RET_OK) {
        throw Error(ret);
    }

    if (raw == nullptr) {
        throw Error(VRTD_RET_INTERNAL_ERROR);
    }

    return Buffer(raw);
}

Buffer Session::openBufferRaw(
    const Device& device,
    uint64_t phys_addr,
    uint64_t size,
    BufferAllocDir allocDir,
    MmChannel mmChannel
) const {
    detail::ConnectionGuard guard(conn);

    struct vrtd_buffer *raw = nullptr;
    auto ret = vrtd_buffer_open_raw(
        guard.fd(),
        device.getNum(),
        phys_addr,
        size,
        static_cast<uint32_t>(allocDir),
        static_cast<vrtd_mm_channel>(static_cast<uint32_t>(mmChannel)),
        &raw
    );
    if (ret != VRTD_RET_OK) {
        throw Error(ret);
    }

    if (raw == nullptr) {
        throw Error(VRTD_RET_INTERNAL_ERROR);
    }

    return Buffer(raw);
}

void Session::hotplugOp(const Device& device, HotplugOp op,
                        uint8_t function) const {
    detail::ConnectionGuard guard(conn);

    auto ret = vrtd_device_hotplug_op(guard.fd(), device.getNum(),
                                      static_cast<uint8_t>(op), function);
    if (ret != VRTD_RET_OK) {
        throw Error(ret);
    }
}

void Session::hotplugRescan() const {
    detail::ConnectionGuard guard(conn);

    auto ret = vrtd_device_hotplug_rescan(guard.fd());
    if (ret != VRTD_RET_OK) {
        throw Error(ret);
    }
}

uint64_t Session::cfgmemProgramStart(
    const Device& device,
    int input_fd,
    uint8_t bootDevice,
    uint32_t partition
) const {
    detail::ConnectionGuard guard(conn);

    uint64_t jobId = 0;
    auto ret = vrtd_cfgmem_program_start(guard.fd(), device.getNum(), input_fd,
                                         bootDevice, partition, &jobId);
    if (ret != VRTD_RET_OK) {
        throw Error(ret);
    }

    return jobId;
}

CfgmemProgramStatus Session::cfgmemProgramStatus(uint64_t jobId) const {
    detail::ConnectionGuard guard(conn);

    struct vrtd_cfgmem_program_status raw = {};
    auto ret = vrtd_cfgmem_program_status(guard.fd(), jobId, &raw);
    if (ret != VRTD_RET_OK) {
        throw Error(ret);
    }

    return convertCfgmemStatus(raw);
}

void Session::cfgmemProgramFileProgress(
    const Device& device,
    std::string_view path,
    uint8_t bootDevice,
    uint32_t partition,
    CfgmemProgressCallback progressCallback,
    uint64_t pollIntervalMsec
) const {
    std::string path_str(path);
    uint64_t jobId = 0;
    {
        detail::ConnectionGuard guard(conn);
        auto ret = vrtd_cfgmem_program_file_start(
            guard.fd(),
            device.getNum(),
            path_str.c_str(),
            bootDevice,
            partition,
            &jobId
        );
        if (ret != VRTD_RET_OK) {
            throw Error(ret);
        }
    }

    const uint64_t sleepMsec = pollIntervalMsec == 0 ? 10000ULL : pollIntervalMsec;
    for (;;) {
        CfgmemProgramStatus status;
        {
            detail::ConnectionGuard guard(conn);

            struct vrtd_cfgmem_program_status raw = {};
            auto ret = vrtd_cfgmem_program_status(guard.fd(), jobId, &raw);
            if (ret != VRTD_RET_OK) {
                throw Error(ret);
            }
            status = convertCfgmemStatus(raw);
        }

        if (progressCallback) {
            progressCallback(status);
        }

        if (status.state == CfgmemProgramState::Done ||
            status.state == CfgmemProgramState::Failed) {
            if (status.result != VRTD_RET_OK) {
                throw Error(status.result);
            }
            return;
        }

        usleep((useconds_t)(sleepMsec * 1000ULL));
    }
}

void Session::resetSequence(const Device& device, ShellType shellType) const {
    detail::ConnectionGuard guard(conn);

    auto ret = vrtd_device_reset_sequence(guard.fd(), device.getNum(),
                                          static_cast<uint8_t>(shellType));
    if (ret != VRTD_RET_OK) {
        throw Error(ret);
    }
}

void Session::setShellState(const Device& device, ShellType shellType, bool jtag) const {
    detail::ConnectionGuard guard(conn);

    auto ret = vrtd_set_shell_state(guard.fd(), device.getNum(),
                                    static_cast<uint8_t>(shellType),
                                    jtag ? 1 : 0);
    if (ret != VRTD_RET_OK) {
        throw Error(ret);
    }
}

void Session::designWrite(const Device& device, int input_fd,
                          ShellType requiredShell) const {
    detail::ConnectionGuard guard(conn);

    auto ret = vrtd_design_write(guard.fd(), device.getNum(), input_fd,
                                 static_cast<uint8_t>(requiredShell));
    if (ret != VRTD_RET_OK) {
        throw Error(ret);
    }
}

void Session::designWriteFile(const Device& device, std::string_view path,
                              ShellType requiredShell) const {
    detail::ConnectionGuard guard(conn);

    std::string path_str(path);
    auto ret = vrtd_design_write_file(guard.fd(), device.getNum(), path_str.c_str(),
                                      static_cast<uint8_t>(requiredShell));
    if (ret != VRTD_RET_OK) {
        throw Error(ret);
    }
}

void Session::cfgmemProgram(
    const Device& device,
    int input_fd,
    uint8_t bootDevice,
    uint32_t partition
) const {
    detail::ConnectionGuard guard(conn);

    auto ret = vrtd_cfgmem_program(guard.fd(), device.getNum(), input_fd,
                                   bootDevice, partition);
    if (ret != VRTD_RET_OK) {
        throw Error(ret);
    }
}

void Session::cfgmemProgramFile(
    const Device& device,
    std::string_view path,
    uint8_t bootDevice,
    uint32_t partition
) const {
    detail::ConnectionGuard guard(conn);

    std::string path_str(path);
    auto ret = vrtd_cfgmem_program_file(guard.fd(), device.getNum(), path_str.c_str(),
                                        bootDevice, partition);
    if (ret != VRTD_RET_OK) {
        throw Error(ret);
    }
}

uint32_t Session::getClockRate(const Device& device, ClockRegion region) const {
    detail::ConnectionGuard guard(conn);

    uint32_t rate = 0;
    auto ret = vrtd_clock_get_rate(guard.fd(), device.getNum(), static_cast<uint32_t>(region), &rate);
    if (ret != VRTD_RET_OK) {
        throw Error(ret);
    }

    return rate;
}

uint32_t Session::setClockRate(const Device& device, ClockRegion region, uint32_t rate_hz) const {
    detail::ConnectionGuard guard(conn);

    uint32_t achieved = 0;
    auto ret = vrtd_clock_set_rate(guard.fd(), device.getNum(), static_cast<uint32_t>(region), rate_hz, &achieved);
    if (ret != VRTD_RET_OK) {
        throw Error(ret);
    }

    return achieved;
}

void Session::startQdmaQpair(const Device& device, uint32_t qid) const {
    detail::ConnectionGuard guard(conn);

    auto ret = vrtd_qdma_qpair_start(guard.fd(), device.getNum(), qid);
    if (ret != VRTD_RET_OK) {
        throw Error(ret);
    }
}

void Session::stopQdmaQpair(const Device& device, uint32_t qid) const {
    detail::ConnectionGuard guard(conn);

    auto ret = vrtd_qdma_qpair_stop(guard.fd(), device.getNum(), qid);
    if (ret != VRTD_RET_OK) {
        throw Error(ret);
    }
}

void Session::deleteQdmaQpair(const Device& device, uint32_t qid) const {
    detail::ConnectionGuard guard(conn);

    auto ret = vrtd_qdma_qpair_del(guard.fd(), device.getNum(), qid);
    if (ret != VRTD_RET_OK) {
        throw Error(ret);
    }
}

int Session::openQdmaQpairFd(const Device& device, uint32_t qid, uint32_t flags) const {
    detail::ConnectionGuard guard(conn);

    int qfd = -1;
    auto ret = vrtd_qdma_qpair_get_fd(guard.fd(), device.getNum(), qid, flags, &qfd);
    if (ret != VRTD_RET_OK) {
        throw Error(ret);
    }

    return qfd;
}

std::vector<SensorEntry> Session::getSensorInfo(const Device& device) const {
    detail::ConnectionGuard guard(conn);

    struct vrtd_sensor_entry entries[VRTD_SENSOR_MAX_ENTRIES];
    uint32_t count = 0;

    auto ret = vrtd_get_sensor_info(guard.fd(), device.getNum(), entries,
                                    VRTD_SENSOR_MAX_ENTRIES, &count);
    if (ret != VRTD_RET_OK) {
        throw Error(ret);
    }

    std::vector<SensorEntry> result;
    result.reserve(count);
    for (uint32_t i = 0; i < count; i++) {
        result.push_back(SensorEntry{
            std::string(entries[i].name, strnlen(entries[i].name, sizeof(entries[i].name))),
            entries[i].type,
            entries[i].status,
            entries[i].unit_mod,
            entries[i].value
        });
    }

    return result;
}

void Session::close() noexcept {
    if (!conn) {
        return;
    }

    // conn itself is never reset here, so a concurrent request observes the
    // closed descriptor under the lock instead of racing the pointer.
    std::lock_guard<std::mutex> lk(conn->mutex);
    if (conn->fd >= 0) {
        ::close(conn->fd);
        conn->fd = -1;
    }
}

bool Session::isClosed() const noexcept {
    if (!conn) {
        return true;
    }

    std::lock_guard<std::mutex> lk(conn->mutex);
    return conn->fd < 0;
}

Session::operator bool() const noexcept {
    return !isClosed();
}

}
