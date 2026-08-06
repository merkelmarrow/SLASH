/**
 * The MIT License (MIT)
 * Copyright (c) 2025-2026 Advanced Micro Devices, Inc. All rights reserved.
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

#include <gtest/gtest.h>

#include <cstring>
#include <fcntl.h>
#include <unistd.h>

extern "C" {
#include "config.h"
#include "dmabuf_registry.h"
}

static struct device_policy *make_device_policy(const char *bdf, bool bar, bool qdma, bool buffer,
                                                bool design_write, bool cfgmem_program, bool clock,
                                                bool pcie_hotplug, bool raw_mem_access) {
    auto *dp = static_cast<struct device_policy *>(calloc(1, sizeof(struct device_policy)));
    dp->bdf = strdup(bdf);
    dp->bar = bar;
    dp->qdma = qdma;
    dp->buffer = buffer;
    dp->design_write = design_write;
    dp->cfgmem_program = cfgmem_program;
    dp->clock = clock;
    dp->pcie_hotplug = pcie_hotplug;
    dp->raw_mem_access = raw_mem_access;
    return dp;
}

// --- role_merge_new ---

TEST(RoleMergeTest, NewCreatesEmptyRole) {
    struct role *r = nullptr;
    ASSERT_EQ(role_merge_new(&r, "test_role"), 0);
    ASSERT_NE(r, nullptr);
    EXPECT_STREQ(r->name, "test_role");
    EXPECT_FALSE(r->query);
    EXPECT_EQ(r->device_policies.len, 0u);
    cleanup_role(r);
}

// --- role_merge_add_role ---

TEST(RoleMergeTest, MergeQueryFlag) {
    struct role *dst = nullptr;
    struct role *src = nullptr;
    ASSERT_EQ(role_merge_new(&dst, "dst"), 0);
    ASSERT_EQ(role_merge_new(&src, "src"), 0);

    EXPECT_FALSE(dst->query);
    src->query = true;

    ASSERT_EQ(role_merge_add_role(dst, src), 0);
    EXPECT_TRUE(dst->query);

    cleanup_role(src);
    cleanup_role(dst);
}

TEST(RoleMergeTest, MergeQueryOrSemantics) {
    struct role *dst = nullptr;
    struct role *src = nullptr;
    ASSERT_EQ(role_merge_new(&dst, "dst"), 0);
    ASSERT_EQ(role_merge_new(&src, "src"), 0);

    dst->query = true;
    src->query = false;

    ASSERT_EQ(role_merge_add_role(dst, src), 0);
    EXPECT_TRUE(dst->query);

    cleanup_role(src);
    cleanup_role(dst);
}

TEST(RoleMergeTest, MergeDevicePolicies) {
    struct role *dst = nullptr;
    struct role *src = nullptr;
    ASSERT_EQ(role_merge_new(&dst, "dst"), 0);
    ASSERT_EQ(role_merge_new(&src, "src"), 0);

    struct device_policy *dp = make_device_policy("0000:03:00", true, false, true, false, false, false, false, false);
    dp->dmabuf = true;
    struct device_policy *src_ptr = dp;
    ASSERT_EQ(device_policy_ptr_array_push_move(&src->device_policies, &src_ptr), 0);

    ASSERT_EQ(role_merge_add_role(dst, src), 0);

    ASSERT_EQ(dst->device_policies.len, 1u);
    EXPECT_STREQ(dst->device_policies.d[0]->bdf, "0000:03:00");
    EXPECT_TRUE(dst->device_policies.d[0]->bar);
    EXPECT_FALSE(dst->device_policies.d[0]->qdma);
    EXPECT_TRUE(dst->device_policies.d[0]->buffer);
    EXPECT_TRUE(dst->device_policies.d[0]->dmabuf);

    cleanup_role(src);
    cleanup_role(dst);
}

TEST(RoleMergeTest, MergeDevicePoliciesOrPerField) {
    struct role *dst = nullptr;
    struct role *src = nullptr;
    ASSERT_EQ(role_merge_new(&dst, "dst"), 0);
    ASSERT_EQ(role_merge_new(&src, "src"), 0);

    struct device_policy *dp1 = make_device_policy("0000:03:00", true, false, false, false, false, false, false, false);
    struct device_policy *ptr1 = dp1;
    ASSERT_EQ(device_policy_ptr_array_push_move(&dst->device_policies, &ptr1), 0);

    struct device_policy *dp2 = make_device_policy("0000:03:00", false, true, false, false, true, true, false, false);
    struct device_policy *ptr2 = dp2;
    ASSERT_EQ(device_policy_ptr_array_push_move(&src->device_policies, &ptr2), 0);

    ASSERT_EQ(role_merge_add_role(dst, src), 0);

    ASSERT_EQ(dst->device_policies.len, 1u);
    EXPECT_TRUE(dst->device_policies.d[0]->bar);
    EXPECT_TRUE(dst->device_policies.d[0]->qdma);
    EXPECT_TRUE(dst->device_policies.d[0]->cfgmem_program);
    EXPECT_TRUE(dst->device_policies.d[0]->clock);

    cleanup_role(src);
    cleanup_role(dst);
}

TEST(RoleMergeTest, MergeDevicePoliciesDifferentBdf) {
    struct role *dst = nullptr;
    struct role *src = nullptr;
    ASSERT_EQ(role_merge_new(&dst, "dst"), 0);
    ASSERT_EQ(role_merge_new(&src, "src"), 0);

    struct device_policy *dp1 = make_device_policy("0000:03:00", true, false, false, false, false, false, false, false);
    struct device_policy *ptr1 = dp1;
    ASSERT_EQ(device_policy_ptr_array_push_move(&dst->device_policies, &ptr1), 0);

    struct device_policy *dp2 = make_device_policy("0000:04:00", false, true, false, false, false, false, false, false);
    struct device_policy *ptr2 = dp2;
    ASSERT_EQ(device_policy_ptr_array_push_move(&src->device_policies, &ptr2), 0);

    ASSERT_EQ(role_merge_add_role(dst, src), 0);

    ASSERT_EQ(dst->device_policies.len, 2u);

    cleanup_role(src);
    cleanup_role(dst);
}

TEST(RoleMergeTest, MergeWildcardPolicy) {
    struct role *dst = nullptr;
    struct role *src = nullptr;
    ASSERT_EQ(role_merge_new(&dst, "dst"), 0);
    ASSERT_EQ(role_merge_new(&src, "src"), 0);

    struct device_policy *dp = make_device_policy("any", true, true, true, true, true, true, true, true);
    struct device_policy *ptr = dp;
    ASSERT_EQ(device_policy_ptr_array_push_move(&src->device_policies, &ptr), 0);

    ASSERT_EQ(role_merge_add_role(dst, src), 0);

    ASSERT_EQ(dst->device_policies.len, 1u);
    EXPECT_STREQ(dst->device_policies.d[0]->bdf, "any");
    EXPECT_TRUE(dst->device_policies.d[0]->bar);
    EXPECT_TRUE(dst->device_policies.d[0]->cfgmem_program);
    EXPECT_TRUE(dst->device_policies.d[0]->raw_mem_access);

    cleanup_role(src);
    cleanup_role(dst);
}

// --- role_merge_add_array ---

TEST(RoleMergeTest, MergeArray) {
    struct role *dst = nullptr;
    ASSERT_EQ(role_merge_new(&dst, "dst"), 0);

    struct role *r1 = nullptr;
    struct role *r2 = nullptr;
    ASSERT_EQ(role_merge_new(&r1, "r1"), 0);
    ASSERT_EQ(role_merge_new(&r2, "r2"), 0);

    r1->query = true;

    struct device_policy *dp = make_device_policy("any", false, true, false, false, false, false, false, false);
    struct device_policy *ptr = dp;
    ASSERT_EQ(device_policy_ptr_array_push_move(&r2->device_policies, &ptr), 0);

    struct role_ref_array roles = role_ref_array_init();
    ASSERT_EQ(role_ref_array_push(&roles, r1), 0);
    ASSERT_EQ(role_ref_array_push(&roles, r2), 0);

    ASSERT_EQ(role_merge_add_array(dst, &roles), 0);

    EXPECT_TRUE(dst->query);
    ASSERT_EQ(dst->device_policies.len, 1u);
    EXPECT_TRUE(dst->device_policies.d[0]->qdma);

    role_ref_array_free(&roles);
    cleanup_role(r2);
    cleanup_role(r1);
    cleanup_role(dst);
}

// --- Cleanup functions ---

TEST(ConfigCleanupTest, CleanupDevicePolicyZeroed) {
    auto *dp = static_cast<struct device_policy *>(calloc(1, sizeof(struct device_policy)));
    cleanup_device_policy(dp);
}

TEST(ConfigCleanupTest, CleanupRoleZeroed) {
    auto *r = static_cast<struct role *>(calloc(1, sizeof(struct role)));
    cleanup_role(r);
}

/* A per-user limit is also a limit on how many processes one user can run, so
 * it is off until an operator asks for it. */
TEST(ConfigLoadTest, UnsetDmabufUserLimitsRestrictNobody) {
    char path[] = "/tmp/vrtd-config-XXXXXX";
    int fd = mkstemp(path);
    ASSERT_GE(fd, 0);
    const char configText[] =
        "[role:importer:any]\n"
        "dmabuf = yes\n";
    ASSERT_EQ(write(fd, configText, sizeof(configText) - 1),
              static_cast<ssize_t>(sizeof(configText) - 1));
    close(fd);
    ASSERT_EQ(setenv("VRTD_CONFIG", path, 1), 0);

    config* loaded = nullptr;
    ASSERT_EQ(config_load(&loaded), 0);
    ASSERT_NE(loaded, nullptr);
    EXPECT_EQ(loaded->dmabuf_max_user_registrations,
              VRTD_DMABUF_MAX_REGISTRATIONS);
    EXPECT_EQ(loaded->dmabuf_max_user_bytes, UINT64_MAX);
    cleanup_config(loaded);

    unsetenv("VRTD_CONFIG");
    unlink(path);
}

TEST(ConfigLoadTest, ParsesDmabufLimits) {
    char path[] = "/tmp/vrtd-config-XXXXXX";
    int fd = mkstemp(path);
    ASSERT_GE(fd, 0);
    const char configText[] =
        "dmabuf-max-registrations-per-session = 3\n"
        "dmabuf-max-bytes-per-session = 8192\n"
        "dmabuf-max-registrations-per-user = 9\n"
        "dmabuf-max-bytes-per-user = 32768\n"
        "[role:importer:any]\n"
        "dmabuf = yes\n";
    ASSERT_EQ(write(fd, configText, sizeof(configText) - 1),
              static_cast<ssize_t>(sizeof(configText) - 1));
    close(fd);
    ASSERT_EQ(setenv("VRTD_CONFIG", path, 1), 0);

    config* loaded = nullptr;
    ASSERT_EQ(config_load(&loaded), 0);
    ASSERT_NE(loaded, nullptr);
    EXPECT_EQ(loaded->dmabuf_max_session_registrations, 3u);
    EXPECT_EQ(loaded->dmabuf_max_session_bytes, 8192u);
    EXPECT_EQ(loaded->dmabuf_max_user_registrations, 9u);
    EXPECT_EQ(loaded->dmabuf_max_user_bytes, 32768u);
    ASSERT_EQ(loaded->roles.len, 1u);
    ASSERT_EQ(loaded->roles.d[0]->device_policies.len, 1u);
    EXPECT_TRUE(loaded->roles.d[0]->device_policies.d[0]->dmabuf);
    cleanup_config(loaded);

    unsetenv("VRTD_CONFIG");
    unlink(path);
}

class InvalidDmabufLimitTest : public testing::TestWithParam<const char *> {};

TEST_P(InvalidDmabufLimitTest, RejectsInvalidValue) {
    char path[] = "/tmp/vrtd-config-XXXXXX";
    int fd = mkstemp(path);
    ASSERT_GE(fd, 0);
    const char *configText = GetParam();
    ASSERT_EQ(write(fd, configText, strlen(configText)),
              static_cast<ssize_t>(strlen(configText)));
    close(fd);
    ASSERT_EQ(setenv("VRTD_CONFIG", path, 1), 0);

    config* loaded = nullptr;
    EXPECT_EQ(config_load(&loaded), -1);
    EXPECT_EQ(loaded, nullptr);

    unsetenv("VRTD_CONFIG");
    unlink(path);
}

INSTANTIATE_TEST_SUITE_P(
    InvalidValues, InvalidDmabufLimitTest,
    testing::Values(
        "dmabuf-max-registrations-per-session = 0\n",
        "dmabuf-max-registrations-per-session = 257\n",
        "dmabuf-max-registrations-per-session = -1\n",
        "dmabuf-max-registrations-per-session = +1\n",
        "dmabuf-max-registrations-per-session = 1x\n",
        "dmabuf-max-bytes-per-session = 0\n",
        "dmabuf-max-bytes-per-session = 18446744073709551616\n",
        "dmabuf-max-registrations-per-user = 0\n",
        "dmabuf-max-registrations-per-user = 257\n",
        "dmabuf-max-registrations-per-user = 1x\n",
        "dmabuf-max-bytes-per-user = 0\n",
        "dmabuf-max-bytes-per-user = 18446744073709551616\n"));
