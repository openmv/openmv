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
 * VB1943/VB5943 driver.
 */
#ifndef __VBX943_H__
#define __VBX943_H__

// Pixels output by the VB1943 with OMV_CSI_IOCTL_VBX943_SET_MODE.
typedef enum {
    OMV_CSI_VBX943_MODE_RGB,    // RGB Bayer frames, the default.
    OMV_CSI_VBX943_MODE_NIR,    // NIR monochrome frames, upscaled to full resolution.
} omv_csi_vbx943_mode_t;

// Shutter set with OMV_CSI_IOCTL_VBX943_SET_SHUTTER. Soft triggers, the strobe and NIR frames need the global shutter.
typedef enum {
    OMV_CSI_VBX943_SHUTTER_ROLLING,     // Rolling shutter.
    OMV_CSI_VBX943_SHUTTER_ROLLING_HDR, // Rolling shutter merging two exposures, VB5943 only.
    OMV_CSI_VBX943_SHUTTER_GLOBAL,      // Global shutter, the default.
} omv_csi_vbx943_shutter_t;
#endif // __VBX943_H__
