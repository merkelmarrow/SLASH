..
   comment:: SPDX-License-Identifier: MIT
   comment:: Copyright (C) 2026 Advanced Micro Devices, Inc

##############################
Transfer Into a dma-buf
##############################

This guide moves data from device memory straight into a dma-buf that your
application owns, without opening a QDMA control node and without running the
application as root. vrtd brokers the whole path.

The registered buffer can come from any exporter. A GPU runtime is one source,
and a DMA heap is another. vrtd registers a descriptor and a byte range, not a
particular kind of memory, so nothing in SLASH depends on a GPU runtime.

Only synchronous device-to-host transfers are supported. Host-to-device,
asynchronous, batched and persistently mapped operations are not.

Prerequisites
=============

#. ``vrtd`` is running:

   .. code-block:: bash

      systemctl status vrtd

#. Your role has both the ``dmabuf`` and ``raw-mem-access`` permissions on the
   target device. Transfers name a caller-chosen device address, which is why
   the second permission is required. Add them in ``/etc/vrt/vrtd.conf``:

   .. code-block:: ini

      [role:gpu-direct:0000:c3:00]
      dmabuf = yes
      raw-mem-access = yes

   Reload the daemon after editing the file. See
   :doc:`../tutorials/admin/vrtd-configuration` for the full permission list.

   The section name uses the BDF without its function suffix, because a policy
   covers every function of the device. Device lookups take the same board
   address.

   Without both, registration fails with ``VRTD_RET_AUTH_ERROR``.

#. If you allocate from a DMA heap, your user needs read and write access to it.
   Heaps are root-only on most distributions, so an administrator grants this
   once, for example with a udev rule:

   .. code-block:: none

      SUBSYSTEM=="dma_heap", KERNEL=="system", GROUP="video", MODE="0660"

   A buffer exported by a GPU runtime needs no such grant, because the runtime
   allocates it on your behalf.

Register, transfer and release
==============================

In C++, a registration is an owning handle and releasing it is automatic:

.. code-block:: cpp

   #include <vrtd/dmabuf.hpp>
   #include <vrtd/session.hpp>

   vrtd::Session session;
   vrtd::Device device = session.getDeviceByBdf("0000:c3:00");

   vrtd::DmabufRegistration registration =
       session.registerDmabuf(device, dmabufFd, /*offset=*/0, /*length=*/4096);

   uint64_t completed =
       registration.transferC2H(/*deviceAddress=*/0x0, /*offset=*/0,
                                /*length=*/4096, /*requestCookie=*/1);

The handle releases the registration when it goes out of scope. Call
``unregister()`` instead when you want to see failures.

The same sequence in C:

.. code-block:: c

   #include <vrtd/vrtd.h>

   struct vrtd_dmabuf_registration registration;
   uint64_t completed = 0;

   int fd = vrtd_connect(VRTD_STANDARD_PATH);
   vrtd_dmabuf_register(fd, dev, dmabuf_fd, 0, 4096, &registration);
   vrtd_dmabuf_transfer_c2h(fd, &registration, 0x0, 0, 4096, 1, &completed);
   vrtd_dmabuf_unregister(fd, &registration);

You keep ownership of the dma-buf descriptor throughout, on success and on every
failure. Neither library closes it. Closing it after a successful registration
does not revoke the registration, because the daemon holds its own reference.

``vrtd::Session`` holds a lock for the whole of each exchange, so a second
transfer issued from another thread waits for the first to finish rather than
failing with ``VRTD_RET_BUSY``.

The C helpers hold no such lock. Give each thread its own ``vrtd_connect()``
descriptor. Two threads sharing one descriptor interleave their requests, and
each will be offered the other's reply, which the client rejects with
``VRTD_RET_RESPONSE_MISMATCH`` and shuts the connection down.

Build against the client library
================================

Both libraries ship with a CMake package. Link ``vrtd::libvrtdpp`` for the C++
API, or ``vrtd::libvrtd`` for the C API alone:

.. code-block:: cmake

   find_package(vrtd REQUIRED)

   add_executable(my_app main.cpp)
   target_link_libraries(my_app PRIVATE vrtd::libvrtdpp)

Nothing here needs a GPU runtime or an FPGA toolchain to compile.

Interpreting the result
=======================

A successful transfer always completes the exact requested length. On failure,
``vrtd::DmabufTransferError::getBytesCompleted()`` reports how far the daemon
knows the transfer progressed, which a plain error code cannot express:

.. code-block:: cpp

   try {
       registration.transferC2H(address, 0, length, cookie);
   } catch (const vrtd::DmabufTransferError& error) {
       std::cerr << error.what() << " after " << error.getBytesCompleted()
                 << " bytes\n";
   }

``isPeerToPeer()`` reports whether the import is peer capable. It does not prove
the buffer is resident in device memory, so confirm residency with
exporter-specific evidence before claiming a peer-to-peer result.

Troubleshooting
===============

.. list-table::
   :header-rows: 1
   :widths: 30 50

   * - Symptom
     - Cause
   * - ``VRTD_RET_AUTH_ERROR``
     - The role lacks ``dmabuf`` or ``raw-mem-access`` on this device.
   * - ``VRTD_RET_UNSUPPORTED``
     - Host-to-device was requested, or the device has no import endpoint.
   * - ``VRTD_RET_QUOTA_EXCEEDED``
     - The session registration or byte quota is reached. Release registrations
       you no longer need.
   * - ``VRTD_RET_STALE_REGISTRATION_TOKEN``
     - The registration was revoked by unregister, disconnect, device reset or
       removal. Register again.
   * - ``VRTD_RET_BUSY``
     - The device is quiescing for a reset, flash or hotplug operation, or a
       previously accepted transfer on this registration has not finished.
       Retry.
   * - ``VRTD_RET_BAD_LIB_CALL``
     - The handle was already released, or its session was closed or destroyed.
   * - Permission denied opening the heap
     - The DMA heap is root-only. Apply the udev rule above.

See also
========

- :doc:`../reference/vrtd/client-flow` for the wire protocol.
- :doc:`../reference/libvrtdpp-api/dmabuf` for the C++ handle.
- :doc:`../reference/libvrtd-api/vrtd` for the C helpers.
