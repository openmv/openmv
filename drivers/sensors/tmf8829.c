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
 * TMF8829 multizone dToF CSI driver (SPI).
 *
 * Written from the ams-OSRAM TMF8829 datasheet (DS001140 v2-00) and the
 * TMF8829 host driver communication application note (AN001096 v3-00).
 */
#include "board_config.h"
#if (OMV_TMF8829_ENABLE == 1)

#include <stdio.h>
#include <string.h>
#include "omv_csi.h"
#include "py/mphal.h"
#include "py/runtime.h"
#include "omv_common.h"
#include "omv_gpio.h"
#include "omv_spi.h"
#include "framebuffer.h"
#include "imlib.h"
#include "tmf8829.h"
#include "tmf8829_firmware.h"

#ifndef OMV_TMF8829_SPI_BAUDRATE
#define OMV_TMF8829_SPI_BAUDRATE        (10000000)
#endif

// Chip and application IDs.
#define TMF8829_CHIP_ID                 (0x9E)
#define TMF8829_APP_ID_RAM              (0x01)
#define TMF8829_APP_ID_BOOTLOADER       (0x80)

// Application and bootloader registers.
#define TMF8829_REG_APP_ID              (0x00)
#define TMF8829_REG_MAJOR               (0x01)
#define TMF8829_REG_MINOR               (0x02)
#define TMF8829_REG_CMD_STAT            (0x08)
#define TMF8829_REG_SERIAL_NUMBER       (0x1C) // 4 bytes, little endian.

// Configuration page registers.
#define TMF8829_REG_CFG_PERIOD_MS       (0x22) // 2 bytes, little endian.
#define TMF8829_REG_CFG_RESULT_FORMAT   (0x2A)

// Hardware registers.
#define TMF8829_REG_INT_STATUS          (0xE1)
#define TMF8829_REG_INT_ENAB            (0xE2)
#define TMF8829_REG_ID                  (0xE3)
#define TMF8829_REG_ENABLE              (0xF8)
#define TMF8829_REG_FIFOSTATUS          (0xFA)
#define TMF8829_REG_FIFO                (0xFF)

// ENABLE register bits.
#define TMF8829_ENABLE_CPU_READY        (1 << 7)
#define TMF8829_ENABLE_PON              (1 << 2)

// INT_STATUS / INT_ENAB bits.
#define TMF8829_INT_RESULT              (1 << 0)

// FIFOSTATUS bits.
#define TMF8829_FIFO_RX_OVERRUN         (1 << 5)
#define TMF8829_FIFO_DMA_BUSY           (1 << 1)
#define TMF8829_FIFO_DIRECTION          (1 << 0) // 1 = host to device.

// Bootloader commands and status (CMD_STAT in bootloader mode).
#define TMF8829_BL_CMD_START_RAM_APP    (22)
#define TMF8829_BL_CMD_I2C_OFF          (34)
#define TMF8829_BL_CMD_W_FIFO_BOTH      (69)
#define TMF8829_BL_STAT_SUCCESS         (0)
#define TMF8829_BL_MAX_WORD_SIZE        (0x1000)

// Application commands and status (CMD_STAT).
#define TMF8829_CMD_WRITE_PAGE_MEASURE  (20)
#define TMF8829_CMD_STOP                (255)
#define TMF8829_STAT_OK                 (0)
#define TMF8829_STAT_ACCEPTED           (1)

// Result format: one peak per zone, 2 bytes distance and 1 byte SNR.
#define TMF8829_RESULT_FORMAT           (0x01)
#define TMF8829_RESULT_FORMAT_SUB       (1 << 6) // Sub-result frame bit.
#define TMF8829_PIXEL_SIZE              (3)

// Frame layout (AN001096 section 4.6).
#define TMF8829_PRE_HEADER_SIZE         (5)
#define TMF8829_FRAME_HEADER_SIZE       (16)
#define TMF8829_FRAME_FOOTER_SIZE       (12)
#define TMF8829_FRAME_OVERHEAD          (TMF8829_PRE_HEADER_SIZE + TMF8829_FRAME_HEADER_SIZE + TMF8829_FRAME_FOOTER_SIZE)
#define TMF8829_FRAME_ID_RESULT         (0x10)
#define TMF8829_FRAME_ID_MASK           (0xF0)
#define TMF8829_FRAME_EOF               (0xE0F7)
#define TMF8829_FRAME_VALID             (1 << 0)

// Max resolution and the largest (sub-)frame for the result format above.
#define TMF8829_MAX_ZONES               (48 * 32)
#define TMF8829_MAX_FRAME_SIZE          (TMF8829_FRAME_OVERHEAD + (TMF8829_MAX_ZONES / 2) * TMF8829_PIXEL_SIZE)

// SPI protocol and timing.
#define TMF8829_SPI_WRITE               (0x02)
#define TMF8829_SPI_READ                (0x03)
#define TMF8829_SPI_TIMEOUT             (100)   // ms
#define TMF8829_ENABLE_DELAY            (3)     // ms, EN high to first access.
#define TMF8829_CPU_READY_TIMEOUT       (10)    // ms
#define TMF8829_BL_CMD_TIMEOUT          (10)    // ms
#define TMF8829_APP_CMD_TIMEOUT         (100)   // ms
#define TMF8829_FIFO_CHUNK_SIZE         (256)   // bytes per firmware FIFO write.
#define TMF8829_SNAPSHOT_TIMEOUT        (1000)  // ms, added to the period.

#define TMF8829_DEFAULT_MODE            (TMF8829_MODE_48X32)
#define TMF8829_DEFAULT_PERIOD          (100)   // ms
#define TMF8829_DEFAULT_MIN_DEPTH       (0)     // mm
#define TMF8829_DEFAULT_MAX_DEPTH       (4000)  // mm

#ifdef TMF8829_DEBUG
#define debug_printf(...)               printf(__VA_ARGS__)
#else
#define debug_printf(...)
#endif

typedef struct tmf8829_state {
    omv_spi_t spi;
    bool running;
    tmf8829_mode_t mode;
    uint16_t period;
    uint8_t width;
    uint8_t height;
    uint8_t subframes;      // Result frames per measurement (1 or 2).
    uint8_t subframe_mask;  // Sub-frames received for the current measurement.
    int32_t min_depth;
    int32_t max_depth;
    uint16_t depth[TMF8829_MAX_ZONES];
    uint8_t snr[TMF8829_MAX_ZONES];
    uint8_t pixels[TMF8829_MAX_ZONES];
    uint8_t frame[TMF8829_MAX_FRAME_SIZE];
} tmf8829_state_t;

static tmf8829_state_t tmf8829;

static int spi_xfer(void *txbuf, void *rxbuf, uint32_t size) {
    omv_spi_transfer_t xfer = {
        .txbuf = txbuf,
        .rxbuf = rxbuf,
        .size = size,
        .timeout = TMF8829_SPI_TIMEOUT,
        .flags = OMV_SPI_XFER_BLOCKING,
    };
    return omv_spi_transfer_start(&tmf8829.spi, &xfer);
}

// SPI read: command, register address, one dummy byte, then data (DS 7.11.2).
static int read_regs(uint8_t addr, uint8_t *data, uint32_t size) {
    uint8_t cmd[3] = { TMF8829_SPI_READ, addr, 0x00 };

    omv_gpio_write(tmf8829.spi.cs, 0);
    int ret = spi_xfer(cmd, NULL, sizeof(cmd));
    if (ret == 0) {
        ret = spi_xfer(NULL, data, size);
    }
    omv_gpio_write(tmf8829.spi.cs, 1);
    return ret;
}

// SPI write: command, register address, then data (DS 7.11.1).
static int write_regs(uint8_t addr, const uint8_t *data, uint32_t size) {
    uint8_t cmd[2] = { TMF8829_SPI_WRITE, addr };

    omv_gpio_write(tmf8829.spi.cs, 0);
    int ret = spi_xfer(cmd, NULL, sizeof(cmd));
    if (ret == 0) {
        ret = spi_xfer((void *) data, NULL, size);
    }
    omv_gpio_write(tmf8829.spi.cs, 1);
    return ret;
}

static int read_reg(uint8_t addr, uint8_t *value) {
    return read_regs(addr, value, 1);
}

static int write_reg(uint8_t addr, uint8_t value) {
    return write_regs(addr, &value, 1);
}

// Polls a register until (value & mask) == expected or the timeout expires.
static int poll_reg(uint8_t addr, uint8_t mask, uint8_t expected, uint32_t timeout) {
    uint8_t value = 0;
    for (mp_uint_t start = mp_hal_ticks_ms();; mp_hal_delay_ms(1)) {
        if (read_reg(addr, &value) != 0) {
            return -1;
        }
        if ((value & mask) == expected) {
            return 0;
        }
        if ((mp_hal_ticks_ms() - start) >= timeout) {
            debug_printf("tmf8829: reg 0x%02X timeout (0x%02X)\n", addr, value);
            return -1;
        }
    }
}

// Waits for CMD_STAT to report one of the two expected status codes.
static int wait_status(uint8_t stat0, uint8_t stat1, uint32_t timeout) {
    uint8_t value = 0;

    // Delay the first read, CMD_STAT may still hold the previous status.
    for (mp_uint_t start = mp_hal_ticks_ms();;) {
        mp_hal_delay_ms(1);
        if (read_reg(TMF8829_REG_CMD_STAT, &value) != 0) {
            return -1;
        }
        if (value == stat0 || value == stat1) {
            return 0;
        }
        // Commands are in the range 0x10..0xFF, any other status is an error.
        if (value < 0x10) {
            debug_printf("tmf8829: command failed (status %d)\n", value);
            return -1;
        }
        if ((mp_hal_ticks_ms() - start) >= timeout) {
            debug_printf("tmf8829: command timeout (status %d)\n", value);
            return -1;
        }
    }
}

// Writes a command to CMD_STAT and waits for one of the two expected status codes.
static int command(uint8_t cmd, uint8_t stat0, uint8_t stat1, uint32_t timeout) {
    if (write_reg(TMF8829_REG_CMD_STAT, cmd) != 0) {
        return -1;
    }
    return wait_status(stat0, stat1, timeout);
}

static void tmf8829_enable(bool enable) {
    #if defined(OMV_TMF8829_EN_PIN)
    omv_gpio_config(OMV_TMF8829_EN_PIN, OMV_GPIO_MODE_OUTPUT, OMV_GPIO_PULL_NONE, OMV_GPIO_SPEED_LOW, -1);
    omv_gpio_write(OMV_TMF8829_EN_PIN, enable);
    if (enable) {
        mp_hal_delay_ms(TMF8829_ENABLE_DELAY);
    }
    #endif
}

static int tmf8829_open(void) {
    omv_spi_config_t spi_config;
    omv_spi_default_config(&spi_config, OMV_TMF8829_SPI_ID);

    // SPI mode 0, CS is driven in software to keep it low for a whole transaction.
    spi_config.baudrate = OMV_TMF8829_SPI_BAUDRATE;
    spi_config.clk_pol = OMV_SPI_CPOL_LOW;
    spi_config.clk_pha = OMV_SPI_CPHA_1EDGE;
    spi_config.nss_enable = false;

    if (omv_spi_init(&tmf8829.spi, &spi_config) != 0) {
        return -1;
    }

    omv_gpio_write(tmf8829.spi.cs, 1);

    #if defined(OMV_TMF8829_INT_PIN)
    omv_gpio_config(OMV_TMF8829_INT_PIN, OMV_GPIO_MODE_INPUT, OMV_GPIO_PULL_UP, OMV_GPIO_SPEED_LOW, -1);
    #endif
    return 0;
}

static void tmf8829_close(void) {
    omv_spi_deinit(&tmf8829.spi);
    tmf8829_enable(false);
    tmf8829.running = false;

    // Release the pins, EN must be pulled down externally to keep the device off.
    #if defined(OMV_TMF8829_EN_PIN)
    omv_gpio_deinit(OMV_TMF8829_EN_PIN);
    #endif
    #if defined(OMV_TMF8829_INT_PIN)
    omv_gpio_deinit(OMV_TMF8829_INT_PIN);
    #endif
}

bool tmf8829_detect(void) {
    uint8_t id = 0;

    if (tmf8829_open() != 0) {
        return false;
    }

    // Both interfaces stay enabled until the first bootloader command
    // selects one (DS 7.9), so the ID can be read before that.
    tmf8829_enable(true);
    int ret = read_reg(TMF8829_REG_ID, &id);
    debug_printf("tmf8829: id 0x%02X\n", id);

    tmf8829_close();
    return (ret == 0) && (id == TMF8829_CHIP_ID);
}

static int tmf8829_download(void) {
    uint32_t words = tmf8829_firmware_size / 4;
    uint8_t params[8] = {
        TMF8829_BL_CMD_W_FIFO_BOTH,
        6, // Command payload size.
        (tmf8829_firmware_addr >> 0) & 0xFF,
        (tmf8829_firmware_addr >> 8) & 0xFF,
        (tmf8829_firmware_addr >> 16) & 0xFF,
        (tmf8829_firmware_addr >> 24) & 0xFF,
        (words >> 0) & 0xFF,
        (words >> 8) & 0xFF,
    };

    if ((tmf8829_firmware_size % 4) || words > TMF8829_BL_MAX_WORD_SIZE) {
        return -1;
    }

    // Set up the FIFO upload, the command and its parameters are written
    // in one transaction starting at CMD_STAT (AN001096 3.3, Table 11).
    if (write_regs(TMF8829_REG_CMD_STAT, params, sizeof(params)) != 0 ||
        wait_status(TMF8829_BL_STAT_SUCCESS, TMF8829_BL_STAT_SUCCESS, TMF8829_BL_CMD_TIMEOUT) != 0) {
        return -1;
    }

    // FIFO writes are ignored unless it's set up as RXFIFO and busy (DS 8.1.27).
    if (poll_reg(TMF8829_REG_FIFOSTATUS, TMF8829_FIFO_DMA_BUSY | TMF8829_FIFO_DIRECTION,
                 TMF8829_FIFO_DMA_BUSY | TMF8829_FIFO_DIRECTION, TMF8829_BL_CMD_TIMEOUT) != 0) {
        return -1;
    }

    // Write the image to the FIFO register, which does not auto-increment.
    for (uint32_t offset = 0; offset < tmf8829_firmware_size; offset += TMF8829_FIFO_CHUNK_SIZE) {
        uint32_t size = OMV_MIN(TMF8829_FIFO_CHUNK_SIZE, tmf8829_firmware_size - offset);
        if (write_regs(TMF8829_REG_FIFO, &tmf8829_firmware[offset], size) != 0) {
            return -1;
        }
    }

    uint8_t fifo_status = 0;
    if (read_reg(TMF8829_REG_FIFOSTATUS, &fifo_status) != 0 ||
        (fifo_status & TMF8829_FIFO_RX_OVERRUN)) {
        debug_printf("tmf8829: FIFO overrun (0x%02X)\n", fifo_status);
        return -1;
    }
    return 0;
}

static int tmf8829_boot(void) {
    uint8_t app_id = 0;
    uint8_t version[2] = { 0 };
    uint8_t serial[4] = { 0 };

    // Power-cycle the device using the EN pin, which also clears the RAM.
    tmf8829_enable(false);
    mp_hal_delay_ms(1);
    tmf8829_enable(true);

    // Power up to the bootloader (pon = 1, powerup_select = 0) and wait for the CPU.
    if (write_reg(TMF8829_REG_ENABLE, TMF8829_ENABLE_PON) != 0 ||
        poll_reg(TMF8829_REG_ENABLE, TMF8829_ENABLE_CPU_READY,
                 TMF8829_ENABLE_CPU_READY, TMF8829_CPU_READY_TIMEOUT) != 0) {
        return -1;
    }

    if (read_reg(TMF8829_REG_APP_ID, &app_id) != 0 || app_id != TMF8829_APP_ID_BOOTLOADER) {
        debug_printf("tmf8829: unexpected app id 0x%02X\n", app_id);
        return -1;
    }

    // Select SPI by turning off the I2C/I3C interface.
    if (command(TMF8829_BL_CMD_I2C_OFF, TMF8829_BL_STAT_SUCCESS,
                TMF8829_BL_STAT_SUCCESS, TMF8829_BL_CMD_TIMEOUT) != 0) {
        return -1;
    }

    if (tmf8829_download() != 0) {
        return -1;
    }

    // Start the RAM application and wait for its application ID.
    if (write_reg(TMF8829_REG_CMD_STAT, TMF8829_BL_CMD_START_RAM_APP) != 0 ||
        poll_reg(TMF8829_REG_APP_ID, 0xFF, TMF8829_APP_ID_RAM, TMF8829_BL_CMD_TIMEOUT) != 0) {
        return -1;
    }

    if (read_regs(TMF8829_REG_MAJOR, version, sizeof(version)) != 0 ||
        read_regs(TMF8829_REG_SERIAL_NUMBER, serial, sizeof(serial)) != 0) {
        return -1;
    }

    debug_printf("tmf8829: firmware %d.%d serial 0x%02X%02X%02X%02X\n", version[0], version[1],
                 serial[3], serial[2], serial[1], serial[0]);
    return 0;
}

static int tmf8829_mode_size(tmf8829_mode_t mode, uint8_t *width, uint8_t *height) {
    switch (mode) {
        case TMF8829_MODE_8X8:
        case TMF8829_MODE_8X8_LONG_RANGE:
        case TMF8829_MODE_8X8_HIGH_ACCURACY:
            *width = 8;
            *height = 8;
            return 0;
        case TMF8829_MODE_16X16:
        case TMF8829_MODE_16X16_HIGH_ACCURACY:
            *width = 16;
            *height = 16;
            return 0;
        case TMF8829_MODE_32X32:
        case TMF8829_MODE_32X32_HIGH_ACCURACY:
            *width = 32;
            *height = 32;
            return 0;
        case TMF8829_MODE_48X32:
        case TMF8829_MODE_48X32_HIGH_ACCURACY:
            *width = 48;
            *height = 32;
            return 0;
        default:
            return -1;
    }
}

static int tmf8829_start(void) {
    uint8_t width, height;
    uint8_t period[2] = { tmf8829.period & 0xFF, tmf8829.period >> 8 };

    if (tmf8829.running) {
        command(TMF8829_CMD_STOP, TMF8829_STAT_OK, TMF8829_STAT_OK, TMF8829_APP_CMD_TIMEOUT);
        tmf8829.running = false;
    }

    if (tmf8829_mode_size(tmf8829.mode, &width, &height) != 0) {
        return -1;
    }

    // Load the pre-configured mode into the config page (DS 7.3).
    if (command(tmf8829.mode, TMF8829_STAT_OK, TMF8829_STAT_OK, TMF8829_APP_CMD_TIMEOUT) != 0) {
        return -1;
    }

    // Update the measurement period and result format, then write the page and start measuring.
    if (write_regs(TMF8829_REG_CFG_PERIOD_MS, period, sizeof(period)) != 0 ||
        write_reg(TMF8829_REG_CFG_RESULT_FORMAT, TMF8829_RESULT_FORMAT) != 0 ||
        write_reg(TMF8829_REG_INT_STATUS, 0xFF) != 0 ||
        write_reg(TMF8829_REG_INT_ENAB, TMF8829_INT_RESULT) != 0) {
        return -1;
    }

    if (command(TMF8829_CMD_WRITE_PAGE_MEASURE, TMF8829_STAT_OK,
                TMF8829_STAT_ACCEPTED, TMF8829_APP_CMD_TIMEOUT) != 0) {
        return -1;
    }

    tmf8829.width = width;
    tmf8829.height = height;
    tmf8829.subframes = (width * height > 256) ? 2 : 1;
    tmf8829.subframe_mask = 0;
    tmf8829.running = true;
    memset(tmf8829.depth, 0, sizeof(tmf8829.depth));
    memset(tmf8829.snr, 0, sizeof(tmf8829.snr));
    return 0;
}

// Reads one result frame into the depth (mm) and snr maps, returns 1 when a full
// measurement is available, 0 if more sub-frames are needed, or < 0 on error.
static int tmf8829_read_frame(void) {
    uint32_t zones = (tmf8829.width * tmf8829.height) / tmf8829.subframes;
    uint32_t frame_size = TMF8829_FRAME_OVERHEAD + zones * TMF8829_PIXEL_SIZE;

    // Read the pre-header registers (FIFOSTATUS, SYSTICK) followed by the
    // FIFO in one transaction, the address stops incrementing at the FIFO.
    if (read_regs(TMF8829_REG_FIFOSTATUS, tmf8829.frame, frame_size) != 0) {
        return -1;
    }

    uint8_t *header = tmf8829.frame + TMF8829_PRE_HEADER_SIZE;
    uint8_t *data = header + TMF8829_FRAME_HEADER_SIZE;
    uint8_t *footer = data + zones * TMF8829_PIXEL_SIZE;
    uint16_t payload = header[2] | (header[3] << 8);
    uint16_t eof = footer[10] | (footer[11] << 8);

    // The payload excludes the first 4 header bytes.
    if ((header[0] & TMF8829_FRAME_ID_MASK) != TMF8829_FRAME_ID_RESULT ||
        payload != (frame_size - TMF8829_PRE_HEADER_SIZE - 4) || eof != TMF8829_FRAME_EOF) {
        debug_printf("tmf8829: bad frame id 0x%02X payload %d eof 0x%04X\n", header[0], payload, eof);
        tmf8829.subframe_mask = 0;
        return -1;
    }

    if (!(footer[8] & TMF8829_FRAME_VALID)) {
        debug_printf("tmf8829: invalid frame (status 0x%02X)\n", footer[8]);
        tmf8829.subframe_mask = 0;
        return -1;
    }

    // Sub-frame 0 holds the even rows and sub-frame 1 the odd rows (AN001096 4.6.4.1).
    uint32_t sub = (tmf8829.subframes > 1) && (header[1] & TMF8829_RESULT_FORMAT_SUB);
    for (uint32_t i = 0; i < zones; i++) {
        uint32_t row = (i / tmf8829.width) * tmf8829.subframes + sub;
        uint32_t idx = row * tmf8829.width + (i % tmf8829.width);
        uint8_t *pixel = data + i * TMF8829_PIXEL_SIZE;
        // Distance is reported in 0.25 mm steps.
        tmf8829.depth[idx] = (pixel[0] | (pixel[1] << 8)) >> 2;
        tmf8829.snr[idx] = pixel[2];
    }

    tmf8829.subframe_mask |= (1 << sub);

    if (tmf8829.subframe_mask == ((1 << tmf8829.subframes) - 1)) {
        tmf8829.subframe_mask = 0;
        return 1;
    }
    return 0;
}

static bool tmf8829_data_ready(void) {
    uint8_t status = 0;

    #if defined(OMV_TMF8829_INT_PIN)
    // INT is active low while the result interrupt is pending.
    if (omv_gpio_read(OMV_TMF8829_INT_PIN)) {
        return false;
    }
    #endif

    if (read_reg(TMF8829_REG_INT_STATUS, &status) != 0) {
        return false;
    }

    return status & TMF8829_INT_RESULT;
}

// Reads result frames until a full measurement is available.
static int tmf8829_read_measurement(uint32_t flags) {
    bool partial = false;

    for (mp_uint_t start = mp_hal_ticks_ms(); ; mp_event_handle_nowait()) {
        if (tmf8829_data_ready()) {
            // Clear the interrupt before reading the FIFO (DS 7.2.2.2).
            write_reg(TMF8829_REG_INT_STATUS, TMF8829_INT_RESULT);
            int ret = tmf8829_read_frame();
            if (ret == 1) {
                return 0;
            }
            partial = (ret == 0);
        } else if ((flags & OMV_CSI_FLAG_NON_BLOCK) && !partial) {
            return OMV_CSI_ERROR_WOULD_BLOCK;
        }

        if ((mp_hal_ticks_ms() - start) > (tmf8829.period + TMF8829_SNAPSHOT_TIMEOUT)) {
            return OMV_CSI_ERROR_CAPTURE_TIMEOUT;
        }
    }
}

// Maps depth to 8-bit pixels: near is bright, far or no target is black.
static void tmf8829_fill_image(omv_csi_t *csi, image_t *img) {
    int32_t range = tmf8829.max_depth - tmf8829.min_depth;
    int w = tmf8829.width;
    int h = tmf8829.height;

    for (int y = 0; y < h; y++) {
        for (int x = 0; x < w; x++) {
            uint32_t i = y * w + x;
            int32_t depth = tmf8829.depth[i];
            uint8_t pixel = 0;

            if (tmf8829.snr[i] && depth) {
                depth = IM_CLAMP(depth, tmf8829.min_depth, tmf8829.max_depth);
                pixel = ((tmf8829.max_depth - depth) * 255) / range;
            }

            int tx = csi->hmirror ? (w - 1 - x) : x;
            int ty = csi->vflip ? (h - 1 - y) : y;

            if (csi->transpose) {
                ((uint8_t *) img->data)[tx * h + ty] = pixel;
            } else {
                ((uint8_t *) img->data)[ty * w + tx] = pixel;
            }
        }
    }
}

static int reset(omv_csi_t *csi) {
    tmf8829_close();

    tmf8829.mode = TMF8829_DEFAULT_MODE;
    tmf8829.period = TMF8829_DEFAULT_PERIOD;
    tmf8829.min_depth = TMF8829_DEFAULT_MIN_DEPTH;
    tmf8829.max_depth = TMF8829_DEFAULT_MAX_DEPTH;

    if (tmf8829_open() != 0 || tmf8829_boot() != 0 || tmf8829_start() != 0) {
        return OMV_CSI_ERROR_CTL_FAILED;
    }

    return 0;
}

static int sleep(omv_csi_t *csi, int enable) {
    return 0;
}

static int shutdown(omv_csi_t *csi, int enable) {
    if (enable) {
        tmf8829_close();
    }
    return 0;
}

static int match(omv_csi_t *csi, size_t id) {
    return id == TMF8829_ID;
}

static int set_pixformat(omv_csi_t *csi, pixformat_t pixformat) {
    return ((pixformat != PIXFORMAT_GRAYSCALE) && (pixformat != PIXFORMAT_RGB565)) ? -1 : 0;
}

static int set_framesize(omv_csi_t *csi, omv_csi_framesize_t framesize) {
    return 0;
}

static int set_hmirror(omv_csi_t *csi, int enable) {
    return 0;
}

static int set_vflip(omv_csi_t *csi, int enable) {
    return 0;
}

static int ioctl(omv_csi_t *csi, int request, void *arg) {
    int ret = 0;
    tmf8829_ioctl_arg_t *a = arg;

    switch (request) {
        case OMV_CSI_IOCTL_TMF8829_SET_MODE: {
            uint8_t w, h;
            // Arguments not passed (-1) keep the current value.
            tmf8829_mode_t mode = (a->mode.mode < 0) ? tmf8829.mode : a->mode.mode;
            int32_t period = (a->mode.period < 0) ? tmf8829.period : a->mode.period;
            if (tmf8829_mode_size(mode, &w, &h) != 0 || period > 0xFFFF) {
                return -1;
            }
            tmf8829.mode = mode;
            tmf8829.period = period;
            ret = tmf8829_start();
            break;
        }
        case OMV_CSI_IOCTL_TMF8829_GET_MODE: {
            a->mode.mode = tmf8829.mode;
            a->mode.period = tmf8829.period;
            break;
        }
        case OMV_CSI_IOCTL_TMF8829_SET_RANGE: {
            if (a->range.min < 0 || a->range.max <= a->range.min) {
                return -1;
            }
            tmf8829.min_depth = a->range.min;
            tmf8829.max_depth = a->range.max;
            break;
        }
        case OMV_CSI_IOCTL_TMF8829_GET_RANGE: {
            a->range.min = tmf8829.min_depth;
            a->range.max = tmf8829.max_depth;
            break;
        }
        case OMV_CSI_IOCTL_TMF8829_GET_RESOLUTION: {
            uint8_t w = 0, h = 0;
            if (tmf8829_mode_size(tmf8829.mode, &w, &h) != 0) {
                return -1;
            }
            a->resolution.w = w;
            a->resolution.h = h;
            break;
        }
        case OMV_CSI_IOCTL_TMF8829_READ_DEPTH: {
            if (!tmf8829.running) {
                return -1;
            }
            // Depth (mm) of the last snapshot, zones without a target are 0.
            a->depth.data = tmf8829.depth;
            a->depth.w = tmf8829.width;
            a->depth.h = tmf8829.height;
            break;
        }
        default: {
            ret = -1;
            break;
        }
    }

    return ret;
}

static int snapshot(omv_csi_t *csi, image_t *image, uint32_t flags) {
    framebuffer_t *fb = csi->fb;

    // This driver can't handle NULL images.
    if (!image) {
        return 0;
    }

    if (!tmf8829.running) {
        return OMV_CSI_ERROR_CAPTURE_FAILED;
    }

    if (csi->resolution[csi->framesize][0] < tmf8829.width ||
        csi->resolution[csi->framesize][1] < tmf8829.height) {
        return OMV_CSI_ERROR_INVALID_FRAMESIZE;
    }

    int ret = tmf8829_read_measurement(flags);
    if (ret != 0) {
        return ret;
    }

    // Acquire a new free buffer.
    vbuffer_t *buffer = framebuffer_acquire(fb, FB_FLAG_FREE | FB_FLAG_PEEK);

    if (!buffer) {
        return OMV_CSI_ERROR_FRAMEBUFFER_ERROR;
    }

    fb->pixfmt = csi->pixformat;
    fb->w = csi->transpose ? fb->v : fb->u;
    fb->h = csi->transpose ? fb->u : fb->v;

    // The new buffer hasn't been released yet, so the data pointer
    // has to be set manually after calling framebuffer_to_image.
    image_t fb_image;
    framebuffer_to_image(fb, &fb_image);
    fb_image.data = buffer->data;

    image_t depth_image = {
        .w = csi->transpose ? tmf8829.height : tmf8829.width,
        .h = csi->transpose ? tmf8829.width : tmf8829.height,
        .pixfmt = PIXFORMAT_GRAYSCALE,
        .data = tmf8829.pixels,
    };

    tmf8829_fill_image(csi, &depth_image);

    // Clear the borders left by keeping the depth map aspect ratio.
    memset(fb_image.data, 0, image_size(&fb_image));

    imlib_draw_image(&fb_image, &depth_image, 0, 0, 1.0f, 1.0f, NULL, -1, 255,
                     (csi->pixformat == PIXFORMAT_RGB565) ? csi->color_palette : NULL, NULL,
                     IMAGE_HINT_CENTER | IMAGE_HINT_SCALE_ASPECT_KEEP, NULL, NULL, NULL, NULL);

    // Move the buffer from free queue -> used queue.
    framebuffer_release(fb, FB_FLAG_FREE);
    framebuffer_to_image(fb, image);
    return 0;
}

int tmf8829_init(omv_csi_t *csi) {
    csi->reset = reset;
    csi->sleep = sleep;
    csi->shutdown = shutdown;
    csi->match = match;
    csi->config = NULL;
    csi->abort = NULL;
    csi->snapshot = snapshot;
    csi->set_pixformat = set_pixformat;
    csi->set_framesize = set_framesize;
    csi->set_hmirror = set_hmirror;
    csi->set_vflip = set_vflip;
    csi->ioctl = ioctl;

    csi->auxiliary = 1;
    csi->vsync_pol = 1;
    csi->hsync_pol = 0;
    csi->pixck_pol = 0;
    csi->mono_bpp = 1;

    return 0;
}
#endif // (OMV_TMF8829_ENABLE == 1)
