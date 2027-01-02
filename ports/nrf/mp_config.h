/*
 * SPDX-License-Identifier: MIT
 *
 * Copyright (C) 2020-2024 OpenMV, LLC.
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
 * OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN
 * THE SOFTWARE.
 *
 * MicroPython port config.
 */
// Collect UMA blocks leaked by a caught exception. If C code may still own
// them (in a scheduled callback), the collect runs on the VM's next branch.
#define MICROPY_VM_HOOK_EXC               \
    do {                                  \
        extern void uma_collect_vm(void); \
        uma_collect_vm();                 \
    } while (0);

#define MICROPY_VM_HOOK_LOOP                      \
    do {                                          \
        extern volatile bool uma_collect_pending; \
        if (uma_collect_pending) {                \
            extern void uma_collect_vm(void);     \
            uma_collect_vm();                     \
        }                                         \
    } while (0);

#define MICROPY_ENABLE_VM_ABORT             (1)
#define MICROPY_OPT_COMPUTED_GOTO           (1)
#define MICROPY_SCHEDULER_DEPTH             (8)
#define MICROPY_SCHEDULER_STATIC_NODES      (1)
#define MICROPY_BANNER_NAME_AND_VERSION "OpenMV " OPENMV_GIT_TAG "; MicroPython " MICROPY_GIT_TAG

#define MICROPY_WRAP_TUD_CDC_RX_CB(name) __mp_ ## name
#define MICROPY_WRAP_TUD_EVENT_HOOK_CB(name) __mp_ ## name

#include <mpconfigport.h>
