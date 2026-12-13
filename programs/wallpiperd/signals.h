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

typedef void (*wp_shutdown_fn)(void);

/* Blocks SIGCHLD/SIGINT/SIGTERM on the calling thread. Must run on the main
 * thread before any other thread is created: process-directed signals go to
 * any thread that leaves them unblocked, and the default action for
 * SIGINT/SIGTERM terminates the whole daemon without running cleanup. */
void wp_block_daemon_signals(void);
void wp_reap_children_forever(void);
void wp_install_shutdown_handler(wp_shutdown_fn on_shutdown);
void wp_ignore_sigpipe(void);
/* Call in a forked child before exec: drops the signal mask and SIGPIPE
 * disposition inherited from the daemon so the child (and everything it
 * spawns, e.g. Wine) responds to SIGTERM normally. */
void wp_reset_child_signals(void);
