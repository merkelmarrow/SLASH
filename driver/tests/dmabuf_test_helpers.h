/* SPDX-License-Identifier: GPL-2.0-only OR MIT */
#ifndef SLASH_DMABUF_TEST_HELPERS_H
#define SLASH_DMABUF_TEST_HELPERS_H

#include <drm/amdgpu_drm.h>
#include <drm/drm.h>

#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <unistd.h>

static inline int slash_test_amdgpu_dmabuf_alloc_from(const char *path,
                                                       uint64_t length,
                                                       uint64_t domains)
{
    union drm_amdgpu_gem_create create;
    struct drm_prime_handle prime;
    struct drm_gem_close close_req;
    struct drm_version version;
    char name[16];
    int drm_fd;
    int ret;

    drm_fd = open(path, O_RDWR);
    if (drm_fd < 0)
        return -errno;
    memset(&version, 0, sizeof(version));
    memset(name, 0, sizeof(name));
    version.name_len = sizeof(name) - 1;
    version.name = name;
    if (ioctl(drm_fd, DRM_IOCTL_VERSION, &version) < 0) {
        ret = -errno;
        close(drm_fd);
        return ret;
    }
    if (strcmp(name, "amdgpu") != 0) {
        close(drm_fd);
        return -EXDEV;
    }
    memset(&create, 0, sizeof(create));
    create.in.bo_size = length;
    create.in.alignment = 4096;
    create.in.domains = domains;
    if (ioctl(drm_fd, DRM_IOCTL_AMDGPU_GEM_CREATE, &create) < 0) {
        ret = -errno;
        close(drm_fd);
        return ret;
    }

    memset(&prime, 0, sizeof(prime));
    prime.handle = create.out.handle;
    prime.flags = DRM_CLOEXEC | DRM_RDWR;
    ret = ioctl(drm_fd, DRM_IOCTL_PRIME_HANDLE_TO_FD, &prime);
    ret = ret < 0 ? -errno : (int)prime.fd;

    memset(&close_req, 0, sizeof(close_req));
    close_req.handle = create.out.handle;
    ioctl(drm_fd, DRM_IOCTL_GEM_CLOSE, &close_req);
    close(drm_fd);
    return ret;
}

static inline int slash_test_amdgpu_dmabuf_alloc_domain(uint64_t length,
                                                         uint64_t domains)
{
    const char *override = getenv("SLASH_TEST_AMDGPU_RENDER");
    char path[64];
    int i;
    int fd;

    if (override)
        return slash_test_amdgpu_dmabuf_alloc_from(override, length,
                                                    domains);
    for (i = 128; i < 192; i++) {
        snprintf(path, sizeof(path), "/dev/dri/renderD%d", i);
        fd = slash_test_amdgpu_dmabuf_alloc_from(path, length, domains);
        if (fd >= 0)
            return fd;
        if (fd != -ENOENT && fd != -EXDEV)
            return fd;
    }
    return -ENOENT;
}

static inline int slash_test_amdgpu_dmabuf_alloc(uint64_t length)
{
    return slash_test_amdgpu_dmabuf_alloc_domain(
        length, AMDGPU_GEM_DOMAIN_VRAM);
}

static inline int slash_test_dma_buf_attachment_count(ino_t inode)
{
    FILE *fp;
    char line[512];
    int found = 0;

    fp = fopen("/sys/kernel/debug/dma_buf/bufinfo", "r");
    if (!fp)
        return -errno;
    while (fgets(line, sizeof(line), fp)) {
        if (!found) {
            unsigned long size, refs, ino;
            unsigned int flags, mode;
            char exporter[64];

            if (sscanf(line, "%lu %x %x %lu %63s %lu",
                       &size, &flags, &mode, &refs, exporter,
                       &ino) == 6 && ino == (unsigned long)inode)
                found = 1;
        } else {
            unsigned int count;

            if (sscanf(line, "Total %u devices attached", &count) == 1) {
                fclose(fp);
                return count;
            }
        }
    }
    fclose(fp);
    return -ENOENT;
}

#endif
