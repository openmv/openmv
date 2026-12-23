/*
 * Copyright (C) 2026 OpenMV, LLC.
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
 * Alif software ISP.
 *
 * On parts without an ISP, the sensor's raw frames are processed by imlib's software ISP, which subtracts the
 * black level, applies the white balance gains, debayers, applies the color correction and the gamma, and
 * measures the white balance and the luminance of each frame for the next frames.
 */
#include "board_config.h"

#if MICROPY_PY_CSI && !OMV_CSI_ISP_ENABLE
#include <math.h>
#include <string.h>
#include "py/mphal.h"

#include "omv_csi.h"
#include "imlib.h"
#include "fmath.h"
#include "alif_isp.h"

// Gamma applied as a gain of each pixel's luminance, like the N6 ISP.
#ifndef ALIF_ISP_GAMMA
#define ALIF_ISP_GAMMA              (2.2f)
#endif

// Raw pixels at or above this are clipped, and pixels less than this above the black level are too dark, so
// the white balance stats leave out the quads with any of them.
#ifndef ALIF_ISP_STATS_CLIP
#define ALIF_ISP_STATS_CLIP         (245)
#endif

#ifndef ALIF_ISP_STATS_DARK
#define ALIF_ISP_STATS_DARK         (1)
#endif

// The black level follows the sensor gain, which only needs to be read as often as the AWB settles.
#ifndef ALIF_ISP_BLC_PERIOD_MS
#define ALIF_ISP_BLC_PERIOD_MS      (250)
#endif

// How far past a rounding boundary the black level must move before it changes.
#ifndef ALIF_ISP_BLC_HYSTERESIS
#define ALIF_ISP_BLC_HYSTERESIS     (0.75f)
#endif

static imlib_isp_t isp_config;

// The luminance of the last frame, which the color correction is blended for.
static float isp_luminance;

void alif_isp_set_wb_gains(float r_gain, float g_gain, float b_gain) {
    isp_config.gains[0] = r_gain;
    isp_config.gains[1] = g_gain;
    isp_config.gains[2] = b_gain;
}

#ifdef OMV_CSI_HW_BLC_ENABLE
// The black level currently subtracted, in 8-bit counts, or a negative value if disabled.
static float isp_black_level = -1.0f;

// The sensor clamps its output at zero, which rectifies the noise around black into a floor that grows with
// gain. It's subtracted before the AWB gains, which would otherwise tint it.
void alif_isp_update_black_level(omv_csi_t *csi) {
    if (csi->blc_slope <= 0.0f || csi->pixformat == PIXFORMAT_BAYER) {
        return;
    }

    uint32_t ms = mp_hal_ticks_ms();
    bool enabled = isp_black_level >= 0.0f;
    if (enabled && ms - csi->blc_ms < ALIF_ISP_BLC_PERIOD_MS) {
        return;
    }

    float gain_db;
    csi->blc_ms = ms;
    if (omv_csi_get_gain_db(csi, &gain_db) != 0) {
        return;
    }

    float level = csi->blc_slope * powf(10.0f, gain_db / 20.0f);

    // Hysteresis keeps a gain that sits on a rounding boundary from toggling the level.
    if (enabled && fabsf(level - isp_black_level) < ALIF_ISP_BLC_HYSTERESIS) {
        return;
    }
    isp_black_level = level;

    for (int c = 0; c < 3; c++) {
        isp_config.black_level[c] = IM_CLAMP(fast_roundf(level), 0, 255);
    }
}
#endif // OMV_CSI_HW_BLC_ENABLE

// Sets the color correction to the identity, without offsets.
static void alif_isp_reset_ccm(void) {
    for (int r = 0; r < 3; r++) {
        for (int c = 0; c < 3; c++) {
            isp_config.ccm[r][c] = (r == c);
        }

        isp_config.offsets[r] = 0.0f;
    }
}

void alif_isp_reset(omv_csi_t *csi) {
    memset(&isp_config, 0, sizeof(isp_config));
    imlib_isp_update_gamma(&isp_config, 0.0f, 1.0f, ALIF_ISP_GAMMA);
    alif_isp_reset_ccm();
    alif_isp_set_wb_gains(1.0f, 1.0f, 1.0f);
    isp_luminance = 128.0f;
    #ifdef OMV_CSI_HW_BLC_ENABLE
    isp_black_level = -1.0f;
    #endif
}

#ifdef OMV_CSI_HW_CCM_ENABLE
// The color correction is blended for the white balance and the luminance of the previous frames.
void alif_isp_update_ccm(omv_csi_t *csi) {
    alif_isp_reset_ccm();

    // Grayscale is made from the luminance, which the CCM would make noisier.
    if (csi->pixformat == PIXFORMAT_RGB565) {
        omv_csi_ccm_t ccm;
        float illuminant[3];
        omv_csi_stats_get(csi, &illuminant[0], &illuminant[1], &illuminant[2]);
        if (omv_csi_ccm_compute(csi->ccm, illuminant, isp_luminance, &ccm)) {
            memcpy(isp_config.ccm, ccm.coeffs, sizeof(isp_config.ccm));
            memcpy(isp_config.offsets, ccm.offsets, sizeof(isp_config.offsets));
        }
    }
}
#endif // OMV_CSI_HW_CCM_ENABLE

// Processes the raw frame src into dst, measuring the white balance and the luminance for the next frames.
void alif_isp_debayer(omv_csi_t *csi, image_t *dst, image_t *src) {
    imlib_isp_stats_t stats;
    imlib_isp_t *isp = &isp_config;
    isp->stats_clip = ALIF_ISP_STATS_CLIP;

    // Quads with a pixel too close to the highest black level are too dark.
    float black_level = IM_MAX(IM_MAX(isp->black_level[0], isp->black_level[1]), isp->black_level[2]);
    isp->stats_dark = IM_MIN(fast_roundf(black_level) + ALIF_ISP_STATS_DARK, ALIF_ISP_STATS_CLIP);
    imlib_debayer_image_isp(dst, src, isp, &stats);

    if (!stats.total) {
        return;
    }

    // The quads hold one red, two green and one blue pixel.
    float r = stats.all[0] / (float) stats.total;
    float g = stats.all[1] / (stats.total * 2.0f);
    float b = stats.all[2] / (float) stats.total;
    isp_luminance = r * 0.299f + g * 0.587f + b * 0.114f;

    if (csi->stats_enabled && stats.usable) {
        float mean[3] = {
            stats.sum[0] / (float) stats.usable - isp->black_level[0],
            stats.sum[1] / (stats.usable * 2.0f) - isp->black_level[1],
            stats.sum[2] / (float) stats.usable - isp->black_level[2],
        };
        omv_csi_stats_update_mean(csi, mean, stats.usable, stats.total, mp_hal_ticks_ms());
    }

    if (csi->ioctl) {
        omv_csi_ioctl_arg_t arg = { .ivalue = fast_floorf(isp_luminance) };
        omv_csi_ioctl(csi, OMV_CSI_IOCTL_UPDATE_AGC_AEC, &arg);
    }
}
#endif // MICROPY_PY_CSI && !OMV_CSI_ISP_ENABLE
