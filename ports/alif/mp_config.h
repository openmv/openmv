/*
 * Copyright (C) 2023-2024 OpenMV, LLC.
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions
 * are met:
 *
 * 1. Redistributions of source code must retain the above copyright
 *    notice, this list of conditions and the following disclaimer.
 * 2. Redistributions in binary form must reproduce the above copyright
 *    notice, this list of conditions and the following disclaimer in
 *    the documentation and/or other materials provided with the
 *    distribution.
 * 3. Any redistribution, use, or modification in source or binary form
 *    is done solely for personal benefit and not for any commercial
 *    purpose or for monetary gain. For commercial licensing options,
 *    please contact openmv@openmv.io
 *
 * THIS SOFTWARE IS PROVIDED BY THE LICENSOR AND COPYRIGHT OWNER "AS IS"
 * AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO,
 * THE IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR
 * PURPOSE ARE DISCLAIMED. IN NO EVENT SHALL THE LICENSOR OR COPYRIGHT
 * OWNER BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL,
 * EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT LIMITED TO,
 * PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES; LOSS OF USE, DATA, OR
 * PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY
 * OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT
 * (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE
 * OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
 *
 * MicroPython port configuration.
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
#define MICROPY_OPT_COMPUTED_GOTO           (1)
#define MICROPY_GC_SPLIT_HEAP               (1)
#define MICROPY_PY_MARSHAL                  (1)
#define MICROPY_BANNER_NAME_AND_VERSION "OpenMV " OPENMV_GIT_TAG "; MicroPython " MICROPY_GIT_TAG

void __fatal_error(const char *);
#define MICROPY_BOARD_FATAL_ERROR           __fatal_error

#define MICROPY_WRAP_TUD_CDC_RX_CB(name)    __mp_ ## name
#define MICROPY_WRAP_TUD_CDC_LINE_STATE_CB(name) __mp_ ## name
#define MICROPY_WRAP_TUD_EVENT_HOOK_CB(name) __mp_ ## name

// Place lwIP memory in a dedicated section to allow relocating it.
// Note: alignment is enforced without adding trailing padding bytes.
#if MICROPY_PY_LWIP_RELOCATE_MEM
#define LWIP_DECLARE_MEMORY_ALIGNED(variable_name, size) \
    __attribute__((section(".lwip"), aligned(MEM_ALIGNMENT))) u8_t variable_name[size]
#endif

#include <mpconfigport.h>
