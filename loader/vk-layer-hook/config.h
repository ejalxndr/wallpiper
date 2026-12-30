/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Ethan Alexander
 *
 * Permission is hereby granted, free of charge, to any person obtaining a copy
 * of this software and associated documentation files (the "Software"), to deal
 * in the Software without restriction, including without limitation the rights
 * to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
 * copies of the Software, and to permit persons to whom the Software is
 * furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in
 * all copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
 * AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
 * OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
 * SOFTWARE.
 */

#pragma once

#define WP_CAPTURE_LOG_PATH "/tmp/wallpiper-siphon.log"
#define WP_CAPTURE_CHANNEL_LOCK_FORMAT "/tmp/wallpiper-capture-channel-%u.lock"

#define WP_CAPTURE_SLOT_COUNT 3
#define WP_MAX_CAPTURE_CHANNELS 4
#define WP_SLOT_FENCE_TIMEOUT_NS 4000000ull
/* Cross-GPU waits for the just-submitted copy (and any prior rendering on the
 * same queue) to land in system RAM before notifying the foreign compositor. */
#define WP_CROSS_GPU_FENCE_TIMEOUT_NS 100000000ull

#define WP_LOG_SAMPLE_WARMUP 5ull
#define WP_LOG_SAMPLE_INTERVAL 300ull
