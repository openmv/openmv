/*
 * SPDX-License-Identifier: MIT
 *
 * Copyright (C) 2013-2024 OpenMV, LLC.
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
 * Lepton driver.
 */
#include "board_config.h"
#if (OMV_LEPTON_ENABLE == 1)

#include <stdio.h>
#include "omv_csi.h"
#include "vospi.h"
#include "py/mphal.h"
#include "omv_common.h"
#include "omv_gpio.h"
#include "omv_i2c.h"
#include "framebuffer.h"

#include "LEPTON_SDK.h"
#include "LEPTON_AGC.h"
#include "LEPTON_SYS.h"
#include "LEPTON_VID.h"
#include "LEPTON_OEM.h"
#include "LEPTON_RAD.h"
#include "LEPTON_I2C_Reg.h"
#include "lepton.h"

#define LEPTON_BOOT_TIMEOUT        (3000)
#define LEPTON_COLD_BOOT_DELAY     (2000)
#define LEPTON_WARM_BOOT_DELAY     (1000)
#define LEPTON_SNAPSHOT_RETRY      (3)
#define LEPTON_SNAPSHOT_TIMEOUT    (5000)
#define LEPTON_I2C_STATUS_BOOT     (LEP_I2C_STATUS_BOOT_MODE_MASK | LEP_I2C_STATUS_BOOT_STAT_MASK)

// Min/Max temperatures in Celsius.
#define LEPTON_MIN_TEMP_NORM       (-10.0f)
#define LEPTON_MIN_TEMP_HIGH       (-10.0f)
#define LEPTON_MIN_TEMP_DEFAULT    (-10.0f)

#define LEPTON_MAX_TEMP_NORM       (140.0f)
#define LEPTON_MAX_TEMP_HIGH       (600.0f)
#define LEPTON_MAX_TEMP_DEFAULT    (40.0f)

typedef struct lepton_state {
    int h_res;
    int v_res;
    bool vflip;
    bool hmirror;
    float min_temp;
    float max_temp;
    bool radiometry;
    bool high_temp_mode;
    bool measurement_mode;
    // Set while a frame is read as temperatures.
    float *temps;
    LEP_CAMERA_PORT_DESC_T port;
} lepton_state_t;

static lepton_state_t lepton;

static int lepton_config(omv_csi_t *csi, bool measurement_mode, bool high_temp_mode);

static int read_reg(omv_csi_t *csi, uint16_t reg_addr) {
    uint16_t reg_data;
    if (omv_i2c_read_reg(csi->i2c, csi->slv_addr, reg_addr, 2, &reg_data, 2)) {
        return -1;
    }
    return reg_data;
}

static int write_reg(omv_csi_t *csi, uint16_t reg_addr, uint16_t reg_data) {
    return omv_i2c_write_reg(csi->i2c, csi->slv_addr, reg_addr, 2, reg_data, 2);
}

static int set_pixformat(omv_csi_t *csi, pixformat_t pixformat) {
    return ((pixformat != PIXFORMAT_GRAYSCALE) && (pixformat != PIXFORMAT_RGB565)) ? -1 : 0;
}

static int set_framesize(omv_csi_t *csi, omv_csi_framesize_t framesize) {
    return 0;
}

static int set_contrast(omv_csi_t *csi, float level) {
    return 0;
}

static int set_brightness(omv_csi_t *csi, float level) {
    return 0;
}

static int set_saturation(omv_csi_t *csi, float level) {
    return 0;
}

static int set_gainceiling(omv_csi_t *csi, omv_csi_gainceiling_t gainceiling) {
    return 0;
}

static int set_quality(omv_csi_t *csi, int quality) {
    return 0;
}

static int set_colorbar(omv_csi_t *csi, int enable) {
    return 0;
}

static int set_special_effect(omv_csi_t *csi, omv_csi_sde_t sde) {
    return 0;
}

static int set_auto_gain(omv_csi_t *csi, int enable, float gain_db, float gain_db_ceiling) {
    return 0;
}

static int get_gain_db(omv_csi_t *csi, float *gain_db) {
    return 0;
}

static int set_auto_exposure(omv_csi_t *csi, int enable, int exposure_us) {
    return 0;
}

static int get_exposure_us(omv_csi_t *csi, int *exposure_us) {
    return 0;
}

static int set_auto_whitebal(omv_csi_t *csi, int enable, float r_gain_db, float g_gain_db, float b_gain_db) {
    return 0;
}

static int get_rgb_gain_db(omv_csi_t *csi, float *r_gain_db, float *g_gain_db, float *b_gain_db) {
    return 0;
}

static int set_hmirror(omv_csi_t *csi, int enable) {
    lepton.hmirror = enable;
    return 0;
}

static int set_vflip(omv_csi_t *csi, int enable) {
    lepton.vflip = enable;
    return 0;
}

static int set_lens_correction(omv_csi_t *csi, int enable, int radi, int coef) {
    return 0;
}

static int ioctl(omv_csi_t *csi, int request, void *arg) {
    int ret = 0;
    lepton_ioctl_arg_t *a = arg;

    if ((!lepton.h_res) || (!lepton.v_res)) {
        return -1;
    }

    switch (request) {
        case OMV_CSI_IOCTL_LEPTON_GET_WIDTH: {
            a->ivalue = lepton.h_res;
            break;
        }
        case OMV_CSI_IOCTL_LEPTON_GET_HEIGHT: {
            a->ivalue = lepton.v_res;
            break;
        }
        case OMV_CSI_IOCTL_LEPTON_GET_RADIOMETRY: {
            a->ivalue = lepton.radiometry;
            break;
        }
        case OMV_CSI_IOCTL_LEPTON_GET_REFRESH: {
            a->ivalue = (lepton.h_res == 80) ? 27 : 9;
            break;
        }
        case OMV_CSI_IOCTL_LEPTON_GET_RESOLUTION: {
            a->ivalue = lepton.radiometry ? 16 : 14;
            break;
        }
        case OMV_CSI_IOCTL_LEPTON_RUN_COMMAND: {
            ret = (LEP_RunCommand(&lepton.port, a->ivalue) == LEP_OK) ? 0 : -1;
            break;
        }
        case OMV_CSI_IOCTL_LEPTON_SET_ATTRIBUTE: {
            ret = (LEP_SetAttribute(&lepton.port, a->attr.command,
                                    (LEP_ATTRIBUTE_T_PTR) a->attr.data, a->attr.len) == LEP_OK) ? 0 : -1;
            break;
        }
        case OMV_CSI_IOCTL_LEPTON_GET_ATTRIBUTE: {
            ret = (LEP_GetAttribute(&lepton.port, a->attr.command,
                                    (LEP_ATTRIBUTE_T_PTR) a->attr.data, a->attr.len) == LEP_OK) ? 0 : -1;
            break;
        }
        case OMV_CSI_IOCTL_LEPTON_GET_FPA_TEMP: {
            LEP_SYS_FPA_TEMPERATURE_KELVIN_T tfpa;
            ret = (LEP_GetSysFpaTemperatureKelvin(&lepton.port, &tfpa) == LEP_OK) ? 0 : -1;
            a->fvalue = (tfpa / 100.0f) - 273.15f;
            break;
        }
        case OMV_CSI_IOCTL_LEPTON_GET_AUX_TEMP: {
            LEP_SYS_AUX_TEMPERATURE_KELVIN_T taux;
            ret = (LEP_GetSysAuxTemperatureKelvin(&lepton.port, &taux) == LEP_OK) ? 0 : -1;
            a->fvalue = (taux / 100.0f) - 273.15f;
            break;
        }
        case OMV_CSI_IOCTL_LEPTON_SET_MODE: {
            int measurement_mode_in = a->mode.measurement;
            // Not passed (-1) means off.
            int high_temp_mode_in = (a->mode.high_temp > 0);
            if (lepton.measurement_mode != measurement_mode_in ||
                lepton.high_temp_mode != high_temp_mode_in) {
                lepton.measurement_mode = measurement_mode_in;
                lepton.high_temp_mode = high_temp_mode_in;
                ret = lepton_config(csi, lepton.measurement_mode, lepton.high_temp_mode);
            }
            break;
        }
        case OMV_CSI_IOCTL_LEPTON_GET_MODE: {
            a->mode.measurement = lepton.measurement_mode;
            a->mode.high_temp = lepton.high_temp_mode;
            break;
        }
        case OMV_CSI_IOCTL_LEPTON_SET_RANGE: {
            float min_temp_range = (lepton.high_temp_mode) ? LEPTON_MIN_TEMP_HIGH : LEPTON_MIN_TEMP_NORM;
            float max_temp_range = (lepton.high_temp_mode) ? LEPTON_MAX_TEMP_HIGH : LEPTON_MAX_TEMP_NORM;
            // Don't use clamp here, the order of comparison is important.
            lepton.min_temp = IM_MAX(IM_MIN(a->range.min, a->range.max), min_temp_range);
            lepton.max_temp = IM_MIN(IM_MAX(a->range.max, a->range.min), max_temp_range);
            break;
        }
        case OMV_CSI_IOCTL_LEPTON_GET_RANGE: {
            a->range.min = lepton.min_temp;
            a->range.max = lepton.max_temp;
            break;
        }
        case OMV_CSI_IOCTL_LEPTON_READ_TEMPS: {
            image_t image;

            // Without measurement mode the frames are AGC levels, not temperatures.
            if (!lepton.measurement_mode) {
                ret = OMV_CSI_ERROR_INVALID_ARGUMENT;
                break;
            }

            lepton.temps = a->temps;
            ret = omv_csi_snapshot(csi, &image, OMV_CSI_FLAG_NO_POST | OMV_CSI_FLAG_NO_UPDATE);
            lepton.temps = NULL;

            // The frame isn't rendered, so keep the IDE from showing it when
            // the next snapshot releases it.
            csi->fb->pixfmt = PIXFORMAT_INVALID;
            break;
        }
        default: {
            ret = -1;
            break;
        }
    }

    return ret;
}

// Converts a frame to temperatures in Celsius, with the mirror, flip and transpose
// of the image. Radiometric frames are in 0.01 Kelvin, others are relative to the
// focal plane array temperature.
static void lepton_fill_temps(float *temps, const uint16_t *raw, int kelvin, bool transpose) {
    int w = lepton.h_res;
    int h = lepton.v_res;

    for (int y = 0; y < h; y++) {
        int y_dst = lepton.vflip ? (h - 1 - y) : y;

        for (int x = 0; x < w; x++) {
            int x_dst = lepton.hmirror ? (w - 1 - x) : x;
            int value = raw[y * w + x];

            if (!lepton.radiometry) {
                value = (value - 8192) + kelvin;
            }

            temps[transpose ? (x_dst * h + y_dst) : (y_dst * w + x_dst)] = (value * 0.01f) - 273.15f;
        }
    }
}

static int lepton_config(omv_csi_t *csi, bool measurement_mode, bool high_temp_mode) {
    LEP_RAD_ENABLE_E rad;
    LEP_AGC_ROI_T roi;

    for (mp_uint_t start = mp_hal_ticks_ms(); ; mp_hal_delay_ms(10)) {
        if (LEP_OpenPort(csi->i2c, LEP_CCI_TWI, 0, &lepton.port) == LEP_OK) {
            break;
        }

        if ((mp_hal_ticks_ms() - start) >= LEPTON_BOOT_TIMEOUT) {
            return -1;
        }
    }

    // Soft-reboot Lepton
    LEP_RunOemReboot(&lepton.port);
    mp_hal_delay_ms(LEPTON_WARM_BOOT_DELAY);

    for (mp_uint_t start = mp_hal_ticks_ms(); ; mp_hal_delay_ms(10)) {
        LEP_UINT16 status;
        LEP_DirectReadRegister(&lepton.port, LEP_I2C_STATUS_REG, &status);

        if (status == LEPTON_I2C_STATUS_BOOT) {
            break;
        }

        if ((mp_hal_ticks_ms() - start) >= LEPTON_BOOT_TIMEOUT) {
            return -1;
        }
    }

    // Use the low gain mode to enable high temperature readings (~450C) on Lepton 3.5
    LEP_SYS_GAIN_MODE_E gain_mode = high_temp_mode ? LEP_SYS_GAIN_MODE_LOW : LEP_SYS_GAIN_MODE_HIGH;

    bool hasSetSysGainMode = csi->chip_id == LEPTON_3_5 ||
                             csi->chip_id == LEPTON_UW ||
                             csi->chip_id == LEPTON_3_1R ||
                             csi->chip_id == LEPTON_3_0 ||
                             csi->chip_id == LEPTON_2_5;

    if ((hasSetSysGainMode && LEP_SetSysGainMode(&lepton.port, gain_mode) != LEP_OK) ||
        LEP_GetAgcROI(&lepton.port, &roi) != LEP_OK ||
        LEP_SetRadEnableState(&lepton.port, measurement_mode) != LEP_OK ||
        LEP_SetAgcEnableState(&lepton.port, !measurement_mode) != LEP_OK ||
        LEP_SetAgcCalcEnableState(&lepton.port, !measurement_mode) != LEP_OK ||
        LEP_GetRadEnableState(&lepton.port, &rad) != LEP_OK) {
        return -1;
    }

    lepton.h_res = roi.endCol + 1;
    lepton.v_res = roi.endRow + 1;
    lepton.radiometry = (rad == LEP_RAD_ENABLE);
    return 0;
}

static int sleep(omv_csi_t *csi, int enable) {
    return 0;
}

static int match(omv_csi_t *csi, size_t id) {
    return (id == LEPTON_ID) || ((id >> 8) == LEPTON_ID);
}

static int reset(omv_csi_t *csi) {
    vospi_deinit();

    memset(&lepton, 0, sizeof(lepton_state_t));
    lepton.min_temp = LEPTON_MIN_TEMP_DEFAULT;
    lepton.max_temp = LEPTON_MAX_TEMP_DEFAULT;

    // Extra delay after hard-reset.
    uint32_t ticks_diff = mp_hal_ticks_ms() - csi->reset_time_ms;
    if (ticks_diff < LEPTON_COLD_BOOT_DELAY) {
        mp_hal_delay_ms(LEPTON_COLD_BOOT_DELAY - ticks_diff);
    }

    if (lepton_config(csi, false, false) != 0) {
        return OMV_CSI_ERROR_CTL_FAILED;
    }

    if (csi->fb && vospi_init(lepton.v_res, csi->fb) != 0) {
        return OMV_CSI_ERROR_CTL_FAILED;
    }

    return 0;
}

static int _abort(omv_csi_t *csi, bool fifo_flush, bool in_irq) {
    return vospi_abort();
}

static int config(omv_csi_t *csi, omv_csi_config_t config) {
    if (config == OMV_CSI_CONFIG_INIT) {
        if (reset(csi) != 0) {
            return OMV_CSI_ERROR_CSI_INIT_FAILED;
        }

        LEP_OEM_PART_NUMBER_T part;
        if (LEP_GetOemFlirPartNumber(&lepton.port, &part) != LEP_OK) {
            return OMV_CSI_ERROR_CSI_INIT_FAILED;
        }

        // 500 == Lepton
        // xxxx == Version
        // 01/00 == Shutter/NoShutter
        if (!strncmp(part.value, "500-0771", 8)) {
            csi->chip_id = LEPTON_3_5;
        } else if (!strncmp(part.value, "500-1387", 8)) {
            csi->chip_id = LEPTON_UW;
        } else if (!strncmp(part.value, "500-0758", 8)) {
            csi->chip_id = LEPTON_3_1R;
        } else if (!strncmp(part.value, "500-0726", 8)) {
            csi->chip_id = LEPTON_3_0;
        } else if (!strncmp(part.value, "500-0763", 8)) {
            csi->chip_id = LEPTON_2_5;
        } else if (!strncmp(part.value, "500-0659", 8)) {
            csi->chip_id = LEPTON_2_0;
        } else if (!strncmp(part.value, "500-0690", 8)) {
            csi->chip_id = LEPTON_1_6;
        } else if (!strncmp(part.value, "500-0643", 8)) {
            csi->chip_id = LEPTON_1_5;
        }
    }

    return 0;
}

static int snapshot(omv_csi_t *csi, image_t *image, uint32_t flags) {
    vbuffer_t *buffer = NULL;
    size_t reset_retry = 0;
    framebuffer_t *fb = csi->fb;

    if (!lepton.h_res || !lepton.v_res) {
        return OMV_CSI_ERROR_INVALID_FRAMESIZE;
    }

    if (csi->resolution[csi->framesize][0] < lepton.h_res ||
        csi->resolution[csi->framesize][1] < lepton.v_res) {
        return OMV_CSI_ERROR_INVALID_FRAMESIZE;
    }

    for (mp_uint_t tick_start = mp_hal_ticks_ms(); ; mp_event_handle_nowait()) {
        // Restart first (if needed) before returning the frame or timing out.
        if (!vospi_active()) {
            vospi_restart();
        }

        if ((buffer = framebuffer_acquire(csi->fb, FB_FLAG_USED | FB_FLAG_PEEK))) {
            break;
        }

        if (flags & OMV_CSI_FLAG_NON_BLOCK) {
            return OMV_CSI_ERROR_WOULD_BLOCK;
        }

        // Reset the module on timeout, up to LEPTON_SNAPSHOT_RETRY times.
        if ((mp_hal_ticks_ms() - tick_start) > LEPTON_SNAPSHOT_TIMEOUT) {
            if (reset_retry++ == LEPTON_SNAPSHOT_RETRY) {
                vospi_abort();
                return OMV_CSI_ERROR_CAPTURE_TIMEOUT;
            }

            if (lepton_config(csi, lepton.measurement_mode, lepton.high_temp_mode) != 0) {
                return OMV_CSI_ERROR_CTL_FAILED;
            }

            tick_start = mp_hal_ticks_ms();
        }
    }

    fb->w = csi->transpose ? fb->v : fb->u;
    fb->h = csi->transpose ? fb->u : fb->v;
    fb->pixfmt = csi->pixformat;

    image_t fb_image;
    framebuffer_to_image(fb, &fb_image);

    LEP_SYS_FPA_TEMPERATURE_KELVIN_T kelvin;
    if (lepton.measurement_mode && (!lepton.radiometry)) {
        if (LEP_GetSysFpaTemperatureKelvin(&lepton.port, &kelvin) != LEP_OK) {
            return OMV_CSI_ERROR_IO_ERROR;
        }
    }

    if (lepton.temps) {
        lepton_fill_temps(lepton.temps, (uint16_t *) fb_image.data, kelvin, csi->transpose);
        return 0;
    }

    image_t temp = {
        .w = csi->transpose ? lepton.v_res : lepton.h_res,
        .h = csi->transpose ? lepton.h_res : lepton.v_res,
        .pixfmt = PIXFORMAT_GRAYSCALE,
        .data = uma_malloc(lepton.h_res * lepton.v_res, UMA_CACHE),
    };

    // When not in measurment mode set the min and max temperatures such
    // that 0-255 values from the sensor, which are grayscale pixels 0-255,
    // are not clipped when interpreted as Kelvin values.
    float min = -273.15f;   // In Celsius -> 0.0f in Kelvin
    float max = -270.6f;    // In Celsius -> 2.55f in Kelvin

    // When in measurment mode the lepton provides 14-bit or 16-bit values
    // that must be clamped between the min and max temperatures in celsius
    // and scaled to 0-255 values.
    if (lepton.measurement_mode) {
        min = lepton.min_temp;
        max = lepton.max_temp;
    }

    imlib_fill_image_from_lepton(&temp, lepton.h_res, lepton.v_res, (uint16_t *) fb_image.data,
                                 min, max, false, (!lepton.measurement_mode) || lepton.radiometry,
                                 kelvin, lepton.hmirror, lepton.vflip, csi->transpose);

    imlib_draw_image(&fb_image, &temp, 0, 0, 1.0f, 1.0f, NULL, -1, 255,
                     (csi->pixformat == PIXFORMAT_RGB565) ? csi->color_palette : NULL, NULL,
                     IMAGE_HINT_BILINEAR | IMAGE_HINT_CENTER | IMAGE_HINT_SCALE_ASPECT_EXPAND,
                     NULL, NULL, NULL, NULL);

    uma_free(temp.data);
    framebuffer_to_image(fb, image);
    return 0;
}

int lepton_init(omv_csi_t *csi) {
    csi->reset = reset;
    csi->sleep = sleep;
    csi->config = config;
    csi->abort = _abort;
    csi->shutdown = NULL;
    csi->match = match;
    csi->snapshot = snapshot;
    csi->read_reg = read_reg;
    csi->write_reg = write_reg;
    csi->set_pixformat = set_pixformat;
    csi->set_framesize = set_framesize;
    csi->set_contrast = set_contrast;
    csi->set_brightness = set_brightness;
    csi->set_saturation = set_saturation;
    csi->set_gainceiling = set_gainceiling;
    csi->set_quality = set_quality;
    csi->set_colorbar = set_colorbar;
    csi->set_special_effect = set_special_effect;
    csi->set_auto_gain = set_auto_gain;
    csi->get_gain_db = get_gain_db;
    csi->set_auto_exposure = set_auto_exposure;
    csi->get_exposure_us = get_exposure_us;
    csi->set_auto_whitebal = set_auto_whitebal;
    csi->get_rgb_gain_db = get_rgb_gain_db;
    csi->set_hmirror = set_hmirror;
    csi->set_vflip = set_vflip;
    csi->set_lens_correction = set_lens_correction;
    csi->ioctl = ioctl;

    csi->auxiliary = 1;
    csi->vsync_pol = 1;
    csi->hsync_pol = 0;
    csi->pixck_pol = 0;
    csi->mono_bpp = 1;

    return 0;
}
#endif // (OMV_LEPTON_ENABLE == 1)
