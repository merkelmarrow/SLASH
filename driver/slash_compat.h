/**
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All rights reserved.
 * This program is free software; you can redistribute it and/or modify it under the terms of the
 * GNU General Public License as published by the Free Software Foundation; version 2.
 *
 * This program is distributed in the hope that it will be useful, but WITHOUT ANY WARRANTY; without
 * even the implied warranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the GNU
 * General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License along with this program; if
 * not, write to the Free Software Foundation, Inc., 51 Franklin Street, Fifth Floor, Boston, MA
 * 02110-1301, USA.
 */

#ifndef SLASH_COMPAT_H
#define SLASH_COMPAT_H

#include <linux/device.h>
#include <linux/dma-resv.h>
#include <linux/mm.h>
#include <linux/module.h>
#include <linux/timer.h>

/*
 * Compat shims selected by the kcompat probes in driver/kcompat/.
 * If the modern form is detected (SLASH_HAVE_*), use it; otherwise
 * fall back to the legacy form. The probes are exhaustive, so no
 * #error path is needed.
 */

static inline void slash_vm_flags_set(struct vm_area_struct *vma, vm_flags_t flags)
{
#if defined(SLASH_HAVE_VM_FLAGS_SET)
    vm_flags_set(vma, flags);
#else
    vma->vm_flags |= flags;
#endif
}

static inline struct class *slash_class_create(const char *name)
{
#if defined(SLASH_HAVE_CLASS_CREATE_ONE_ARG)
    return class_create(name);
#else
    return class_create(THIS_MODULE, name);
#endif
}

/*
 * Waiting for a dma_resv to go idle, which is what a writer has to do.
 *
 * DMA_RESV_USAGE_READ is the widest usage, not a read-only one, and
 * dma_resv_wait_timeout() takes every fence at or below the usage it is
 * given. So this waits for readers and writers alike, including the write
 * fences this driver publishes itself. Nothing here distinguishes our own
 * fences from anyone else's, so two transfers into one dma-buf serialise.
 *
 * The usage enum arrived in v5.19, so the older form below is what runs on the
 * v5.15 to v5.18 kernels this driver supports, not a fallback for an exotic
 * configuration. The bool argument means the same thing the enum does here,
 * every fence rather than writers only.
 *
 * Probed separately from the fence-list API, so that a kernel backporting one
 * without the other still picks a working form for each.
 */
static inline long slash_dma_resv_wait_all(struct dma_resv *resv, bool intr,
                                           unsigned long timeout)
{
#if defined(SLASH_HAVE_DMA_RESV_USAGE)
    return dma_resv_wait_timeout(resv, DMA_RESV_USAGE_READ, intr, timeout);
#else
    return dma_resv_wait_timeout(resv, true, intr, timeout);
#endif
}

/* The same question as slash_dma_resv_wait_all(), asked without blocking. */
static inline bool slash_dma_resv_is_idle(struct dma_resv *resv)
{
#if defined(SLASH_HAVE_DMA_RESV_USAGE)
    return dma_resv_test_signaled(resv, DMA_RESV_USAGE_READ);
#else
    return dma_resv_test_signaled(resv, true);
#endif
}

/*
 * Publishing "this device is writing to the buffer" on a dma_resv.
 *
 * Both forms carry the same meaning to the exporter: wait for this fence
 * before moving or reusing the backing store. Kernels from v5.19 hold one
 * fence list tagged with a usage; before that a write goes in the dedicated
 * exclusive slot, which dma-buf.h names as the slot for write access and
 * which dynamic importers are required to obey.
 *
 * Filling the exclusive slot discards the previous contents of the
 * reservation, shared fences included. That is only safe because the caller
 * waits for every fence to signal, under the reservation lock, immediately
 * before publishing, so nothing unsignalled can be discarded. It is also what
 * serialises two transfers into one dma-buf: the second one's wait cannot
 * finish until the first one's fence signals.
 */
static inline int slash_dma_resv_add_write_fence(struct dma_resv *resv,
                                                 struct dma_fence *fence)
{
#if defined(SLASH_HAVE_DMA_RESV_ADD_FENCE)
    int rv = dma_resv_reserve_fences(resv, 1);

    if (rv)
        return rv;
    dma_resv_add_fence(resv, fence, DMA_RESV_USAGE_WRITE);
    return 0;
#else
    dma_resv_add_excl_fence(resv, fence);
    return 0;
#endif
}

/*
 * MODULE_IMPORT_NS argument form.
 *
 * Pre-6.13: bare token, e.g. MODULE_IMPORT_NS(DMA_BUF). The kernel
 *           macro internally __stringify()s the argument, so passing a
 *           string literal would produce a runtime namespace mismatch.
 * 6.13+:    string literal, e.g. MODULE_IMPORT_NS("DMA_BUF"). The
 *           kernel macro stopped stringifying, so passing a bare token
 *           fails to compile.
 *
 * We probe the token form (precise cutover at 6.13) and stringify here
 * when it's no longer accepted.
 */
#if defined(SLASH_HAVE_MODULE_IMPORT_NS_TOKEN)
#define SLASH_MODULE_IMPORT_NS(ns) MODULE_IMPORT_NS(ns)
#else
#define SLASH_MODULE_IMPORT_NS(ns) MODULE_IMPORT_NS(#ns)
#endif

/*
 * from_timer() was renamed to timer_container_of() upstream in v6.16
 * (commit 41cb08555c41) and backported by RHEL/CentOS 9.8 (kernel
 * 5.14.0-687; 9.7 / 5.14.0-611 and earlier still ship from_timer) into the
 * 5.14 baseline, so a LINUX_VERSION_CODE / RHEL_RELEASE_CODE check is
 * unreliable across the 9.x rebuilds. Both names are typeof()-based macros,
 * so detect them directly and prefer the kernel's own API:
 *   1. kernel still defines from_timer()          -> use it as-is (no redefine)
 *   2. kernel renamed it to timer_container_of()  -> delegate to that
 *   3. neither exists                             -> hand-roll the historical body
 * <linux/timer.h> is included above so the guard sees whichever name the
 * kernel defines, regardless of -include ordering.
 */
#ifndef from_timer
#  ifdef timer_container_of
#    define from_timer(var, callback_timer, timer_fieldname) \
	timer_container_of(var, callback_timer, timer_fieldname)
#  else
#    define from_timer(var, callback_timer, timer_fieldname) \
	container_of(callback_timer, typeof(*var), timer_fieldname)
#  endif
#endif

/*
 * The kernel headers included above (<linux/mm.h> -> <linux/printk.h>) install
 * the default `#define pr_fmt(fmt) fmt` under an #ifndef guard. Because this
 * header is force-included (-include, see driver/Makefile) ahead of every TU,
 * that default lands before each pinned libqdma source's own top-of-file
 *     #define pr_fmt(fmt) KBUILD_MODNAME ":%s: " fmt, __func__
 * turning it into a redefinition ("pr_fmt redefined" warning). Undefine it here
 * so each TU starts from the clean "nobody has defined pr_fmt yet" state the
 * idiom relies on; the file's own #define is then the first and only one.
 *
 * TUs that never set their own pr_fmt and log via the kernel default (the
 * qdma_access HAL, whose qdma_log_* macros expand to pr_*) re-arm that default
 * from qdma_platform_env.h; see driver/patches/0003-libqdma-pr-fmt-guard.patch.
 */
#undef pr_fmt

#endif /* SLASH_COMPAT_H */
