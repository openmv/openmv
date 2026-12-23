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

#define MICROPY_OBJ_REPR            (MICROPY_OBJ_REPR_C)
typedef int          mp_int_t;      // must be pointer size
typedef unsigned int mp_uint_t;     // must be pointer size

#define MICROPY_PY_TIME                     (1)
#define MICROPY_GC_SPLIT_HEAP               (1)
#define MICROPY_BANNER_NAME_AND_VERSION "OpenMV " OPENMV_GIT_TAG "; MicroPython " MICROPY_GIT_TAG

#include <mpconfigport.h>

#undef MICROPY_MEM_STATS
#undef MICROPY_MALLOC_USES_ALLOCATED_SIZE
