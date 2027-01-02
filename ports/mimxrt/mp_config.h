/*
 * SPDX-License-Identifier: MIT
 *
 * Copyright (C) 2023 OpenMV, LLC.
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

#define MICROPY_BOARD_BEFORE_PYTHON_EXEC(input_kind, exec_flags) \
    do {                                                         \
        extern void stdio_channel_pyexec_hook(bool);             \
        stdio_channel_pyexec_hook(true);                         \
    } while (0);

#define MICROPY_BOARD_AFTER_PYTHON_EXEC(input_kind, exec_flags, nlr, ret) \
    do {                                                                  \
        extern void stdio_channel_pyexec_hook(bool);                      \
        stdio_channel_pyexec_hook(false);                                 \
    } while (0);

#define MICROPY_ENABLE_VM_ABORT             (1)
#define MICROPY_PY_NETWORK_PPP_LWIP         (0)
#define MICROPY_PY_MACHINE_UART_IRQ         (0)
#define MICROPY_OPT_COMPUTED_GOTO           (1)
#define MICROPY_GC_SPLIT_HEAP               (1)
#define CYW43_CHIPSET_FIRMWARE_INCLUDE_FILE "lib/cyw43-driver/firmware/w4343WA1_7_45_98_102_combined.h"
#define MICROPY_BANNER_NAME_AND_VERSION "OpenMV " OPENMV_GIT_TAG "; MicroPython " MICROPY_GIT_TAG

#define MICROPY_WRAP_TUD_CDC_RX_CB(name) __mp_ ## name
#define MICROPY_WRAP_TUD_CDC_LINE_STATE_CB(name) __mp_ ## name
#define MICROPY_WRAP_TUD_EVENT_HOOK_CB(name) __mp_ ## name

// Place lwIP memory in a dedicated section to allow relocating it.
// Note: alignment is enforced without adding trailing padding bytes.
#if MICROPY_PY_LWIP_RELOCATE_MEM
#define LWIP_DECLARE_MEMORY_ALIGNED(variable_name, size) \
    __attribute__((section(".lwip"), aligned(MEM_ALIGNMENT))) u8_t variable_name[size]
#endif

#include <mpconfigport.h>
