/*
 * SPDX-License-Identifier: MIT
 *
 * Copyright (C) 2026 OpenMV, LLC.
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
 * TMF8829 CSI driver.
 */
#ifndef __TMF8829_H__
#define __TMF8829_H__
#include <stdint.h>

// Pre-configured operating modes, the values are the CMD_LOAD_CFG_* commands.
typedef enum {
    TMF8829_MODE_8X8                 = 64,
    TMF8829_MODE_8X8_LONG_RANGE      = 65,
    TMF8829_MODE_8X8_HIGH_ACCURACY   = 66,
    TMF8829_MODE_16X16               = 67,
    TMF8829_MODE_16X16_HIGH_ACCURACY = 68,
    TMF8829_MODE_32X32               = 69,
    TMF8829_MODE_32X32_HIGH_ACCURACY = 70,
    TMF8829_MODE_48X32               = 71,
    TMF8829_MODE_48X32_HIGH_ACCURACY = 72,
} tmf8829_mode_t;

// Argument for the OMV_CSI_IOCTL_TMF8829_* requests.
typedef union {
    struct {
        int32_t mode;
        int32_t period;
    } mode;                             // "ii"
    struct {
        int32_t min;
        int32_t max;
    } range;                            // "ii"
    struct {
        int32_t w;
        int32_t h;
    } resolution;                       // "ii"
    struct {
        uint16_t *data;
        uint32_t w;
        uint32_t h;
    } depth;                            // custom
} tmf8829_ioctl_arg_t;

#endif // __TMF8829_H__
