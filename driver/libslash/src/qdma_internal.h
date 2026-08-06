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

/**
 * @file qdma_internal.h
 * @brief Library-private definition of the opaque QDMA handle.
 */

#ifndef LIBSLASH_QDMA_INTERNAL_H
#define LIBSLASH_QDMA_INTERNAL_H

#include <slash/qdma.h>

struct slash_qdma {
    int fd;     /**< File descriptor for the QDMA character device (-1 in mock mode). */
    void *priv; /**< Opaque mock context, or NULL for real hardware. */
};

#endif /* LIBSLASH_QDMA_INTERNAL_H */
