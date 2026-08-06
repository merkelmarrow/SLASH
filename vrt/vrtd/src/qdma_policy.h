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

#ifndef VRTD_QDMA_POLICY_H
#define VRTD_QDMA_POLICY_H

#define VRTD_QDMA_Q_MODE_MM 0u
#define VRTD_QDMA_DIR_H2C (1u << 0)
#define VRTD_QDMA_DIR_C2H (1u << 1)
/* Largest ring for sustained throughput. Make configurable if memory matters. */
#define VRTD_QDMA_DEFAULT_RING_SIZE_INDEX 15u
/* Imported buffers use one deterministic broker queue on the first MM channel. */
#define VRTD_QDMA_DMABUF_CHANNEL SLASH_QDMA_MM_CHANNEL_0

#endif /* VRTD_QDMA_POLICY_H */
