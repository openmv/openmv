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
 * IMU Python module.
 */
#include "board_config.h"

#if MICROPY_PY_IMU
#include "py/obj.h"
#include "py/mphal.h"
#include "py/runtime.h"

#include "py_helper.h"
#include "py_imu.h"
#include "omv_gpio.h"
#include "omv_spi.h"
#include "omv_i2c.h"
#include "ulab/code/ndarray.h"

#if defined(OMV_IMU_CHIP_LSM6DS3)
#include "lsm6ds3tr_c_reg.h"

typedef union {
    int16_t i16bit[3];
    uint8_t u8bit[6];
} axis3bit16_t;

typedef union {
    int16_t i16bit;
    uint8_t u8bit[2];
} axis1bit16_t;


#define LSM_FUNC(f)                lsm6ds3tr_c_##f
#define LSM_CONST(c)               LSM6DS3TR_C_##c

#define lsm_from_fs8_to_mg         lsm6ds3tr_c_from_fs8g_to_mg
#define lsm_from_fs8_to_mg         lsm6ds3tr_c_from_fs8g_to_mg
#define lsm_from_fs2000_to_mdps    lsm6ds3tr_c_from_fs2000dps_to_mdps
#define lsm_from_lsb_to_celsius    lsm6ds3tr_c_from_lsb_to_celsius

#elif defined(OMV_IMU_CHIP_LSM6DSM)
#include "lsm6dsm_reg.h"

typedef union {
    int16_t i16bit[3];
    int16_t u8bit[3];
} axis3bit16_t;

typedef union {
    int16_t i16bit;
    int16_t u8bit[1];
} axis1bit16_t;

#define LSM_FUNC(f)                lsm6dsm_##f
#define LSM_CONST(c)               LSM6DSM_##c

#define lsm_from_fs8_to_mg         lsm6dsm_from_fs8g_to_mg
#define lsm_from_fs8_to_mg         lsm6dsm_from_fs8g_to_mg
#define lsm_from_fs2000_to_mdps    lsm6dsm_from_fs2000dps_to_mdps
#define lsm_from_lsb_to_celsius    lsm6dsm_from_lsb_to_celsius

#elif defined(OMV_IMU_CHIP_LSM6DSOX)
#include "lsm6dsox_reg.h"

typedef union {
    int16_t i16bit[3];
    int16_t u8bit[3];
} axis3bit16_t;

typedef union {
    int16_t i16bit;
    int16_t u8bit[1];
} axis1bit16_t;

#define LSM_FUNC(f)                lsm6dsox_##f
#define LSM_CONST(c)               LSM6DSOX_##c

#define lsm_from_fs8_to_mg         lsm6dsox_from_fs8_to_mg
#define lsm_from_fs8_to_mg         lsm6dsox_from_fs8_to_mg
#define lsm_from_fs2000_to_mdps    lsm6dsox_from_fs2000_to_mdps
#define lsm_from_lsb_to_celsius    lsm6dsox_from_lsb_to_celsius
#else
#error "imu chip variant is not defined."
#endif  // IMU chip

static bool imu_initialized = false;

#if defined(OMV_IMU_SPI_ID)

#if !defined(IMU_SPI_BUS_TIMEOUT)
#define IMU_SPI_BUS_TIMEOUT    (5000)
#endif

static omv_spi_t imu_bus;

static void platform_init(void *imu_bus) {
    omv_spi_config_t spi_config;
    omv_spi_default_config(&spi_config, OMV_IMU_SPI_ID);

    spi_config.baudrate = OMV_IMU_SPI_BAUDRATE;
    spi_config.clk_pol = OMV_SPI_CPOL_HIGH;
    spi_config.clk_pha = OMV_SPI_CPHA_2EDGE;
    spi_config.nss_enable = false; // Soft NSS

    omv_spi_init(imu_bus, &spi_config);
}

static void platform_deinit(void *imu_bus) {
    omv_spi_deinit(imu_bus);
    imu_initialized = false;
}

static int32_t platform_write(void *imu_bus, uint8_t Reg, const uint8_t *Bufp, uint16_t len) {
    omv_spi_t *spi_bus = imu_bus;

    omv_spi_transfer_t spi_xfer = {
        .timeout = IMU_SPI_BUS_TIMEOUT,
        .flags = OMV_SPI_XFER_BLOCKING,
        .callback = NULL,
        .userdata = NULL,
    };

    omv_gpio_write(spi_bus->cs, 0);
    spi_xfer.size = 1;
    spi_xfer.txbuf = &Reg;
    spi_xfer.rxbuf = NULL;
    omv_spi_transfer_start(spi_bus, &spi_xfer);

    spi_xfer.size = len;
    spi_xfer.txbuf = (uint8_t *) Bufp;
    spi_xfer.rxbuf = NULL;
    omv_spi_transfer_start(spi_bus, &spi_xfer);

    omv_gpio_write(spi_bus->cs, 1);
    return 0;
}

static int32_t platform_read(void *imu_bus, uint8_t Reg, uint8_t *Bufp, uint16_t len) {
    omv_spi_t *spi_bus = imu_bus;

    Reg |= 0x80;
    omv_spi_transfer_t spi_xfer = {
        .timeout = IMU_SPI_BUS_TIMEOUT,
        .flags = OMV_SPI_XFER_BLOCKING,
        .callback = NULL,
        .userdata = NULL,
    };

    omv_gpio_write(spi_bus->cs, 0);
    spi_xfer.size = 1;
    spi_xfer.txbuf = &Reg;
    spi_xfer.rxbuf = NULL;
    omv_spi_transfer_start(spi_bus, &spi_xfer);

    spi_xfer.size = len;
    spi_xfer.txbuf = NULL;
    spi_xfer.rxbuf = Bufp;
    omv_spi_transfer_start(spi_bus, &spi_xfer);

    omv_gpio_write(spi_bus->cs, 1);
    return 0;
}
#elif defined(OMV_IMU_I2C_ID)
static omv_i2c_t imu_bus = {};

static void platform_init(void *imu_bus) {
    omv_i2c_init(imu_bus, OMV_IMU_I2C_ID, OMV_IMU_I2C_SPEED);
}

static void platform_deinit(void *imu_bus) {
    omv_i2c_deinit(imu_bus);
    imu_initialized = false;
}

static int32_t platform_write(void *imu_bus, uint8_t reg, const uint8_t *bufp, uint16_t len) {
    omv_i2c_t *i2c_bus = imu_bus;

    if (omv_i2c_write(i2c_bus, LSM6DSM_I2C_ADD_L, (uint8_t *) &reg, 1, OMV_I2C_XFER_SUSPEND) != 0) {
        return -1;
    }
    if (omv_i2c_write(i2c_bus, LSM6DSM_I2C_ADD_L, (uint8_t *) bufp, len, OMV_I2C_XFER_NO_FLAGS) != 0) {
        return -1;
    }
    return 0;
}

static int32_t platform_read(void *imu_bus, uint8_t reg, uint8_t *bufp, uint16_t len) {
    omv_i2c_t *i2c_bus = imu_bus;

    if (omv_i2c_write(i2c_bus, LSM6DSM_I2C_ADD_L, (uint8_t *) &reg, 1, OMV_I2C_XFER_NO_STOP) != 0) {
        return -1;
    }
    if (omv_i2c_read(i2c_bus, LSM6DSM_I2C_ADD_L, bufp, len, OMV_I2C_XFER_NO_FLAGS) != 0) {
        return -1;
    }
    return 0;
}
#else
#error "imu bus is not defined."
#endif

static stmdev_ctx_t dev_ctx = {
    .handle = &imu_bus,
    .read_reg = platform_read,
    .write_reg = platform_write,
};

static void error_on_not_ready() {
    if (!imu_initialized) {
        mp_raise_msg(&mp_type_OSError, MP_ERROR_TEXT("IMU Not Ready!"));
    }
}

static mp_obj_t py_imu_tuple(float x, float y, float z) {
    return mp_obj_new_tuple(3, (mp_obj_t [3]) {mp_obj_new_float(x),
                                               mp_obj_new_float(y),
                                               mp_obj_new_float(z)});
}

// For when the camera board is lying on a table face up.

// X points to the right of the camera
// Y points down below the camera
// Z points in the reverse direction of the camera

// Thus (https://www.nxp.com/docs/en/application-note/AN3461.pdf):
//
// Roll = atan2(Y, Z)
// Pitch = atan2(-X, sqrt(Y^2, + Z^2)) -> assume Y=0 -> atan2(-X, Z)

// For when the camera board is standing right-side up.

// X points to the right of the camera (still X)
// Y points down below the camera (now Z)
// Z points in the reverse direction of the camera (now -Y)

// So:
//
// Roll = atan2(-X, sqrt(Z^2, + Y^2)) -> assume Z=0 -> atan2(-X, Y)
// Pitch = atan2(Z, -Y)

#if (OMV_IMU_X_Y_ROTATION_DEGREES != 0) &&   \
    (OMV_IMU_X_Y_ROTATION_DEGREES != 90) &&  \
    (OMV_IMU_X_Y_ROTATION_DEGREES != 180) && \
    (OMV_IMU_X_Y_ROTATION_DEGREES != 270)
#error "OMV_IMU_X_Y_ROTATION_DEGREES must be 0, 90, 180, or 270!"
#endif

#if (OMV_IMU_MOUNTING_Z_DIRECTION != -1) && \
    (OMV_IMU_MOUNTING_Z_DIRECTION != 1)
#error "OMV_IMU_MOUNTING_Z_DIRECTION must be -1 or 1!"
#endif

static float py_imu_get_roll() {
    axis3bit16_t data_raw_acceleration = {};
    LSM_FUNC(acceleration_raw_get) (&dev_ctx, data_raw_acceleration.u8bit);
    #if OMV_IMU_X_Y_ROTATION_DEGREES == 0
    float xr = lsm_from_fs8_to_mg(data_raw_acceleration.i16bit[0]); // x
    float yr = lsm_from_fs8_to_mg(data_raw_acceleration.i16bit[1]); // y
    #elif OMV_IMU_X_Y_ROTATION_DEGREES == 90
    float xr = -lsm_from_fs8_to_mg(data_raw_acceleration.i16bit[1]); // y
    float yr = lsm_from_fs8_to_mg(data_raw_acceleration.i16bit[0]); // x
    #elif OMV_IMU_X_Y_ROTATION_DEGREES == 180
    float xr = -lsm_from_fs8_to_mg(data_raw_acceleration.i16bit[0]); // x
    float yr = -lsm_from_fs8_to_mg(data_raw_acceleration.i16bit[1]); // y
    #elif OMV_IMU_X_Y_ROTATION_DEGREES == 270
    float xr = lsm_from_fs8_to_mg(data_raw_acceleration.i16bit[1]); // y
    float yr = -lsm_from_fs8_to_mg(data_raw_acceleration.i16bit[0]); // x
    #endif
    #if OMV_IMU_MOUNTING_Z_DIRECTION == 1 // default is -1 (IMU pointing reverse of camera)
    xr = -xr;
    yr = -yr;
    #endif
    return fmodf((IM_RAD2DEG(fast_atan2f(-xr, yr)) + 180), 360); // rotate 180
}

static float py_imu_get_pitch() {
    axis3bit16_t data_raw_acceleration = {};
    LSM_FUNC(acceleration_raw_get) (&dev_ctx, data_raw_acceleration.u8bit);
    #if OMV_IMU_X_Y_ROTATION_DEGREES == 0
    float yr = lsm_from_fs8_to_mg(data_raw_acceleration.i16bit[1]); // y
    float zr = lsm_from_fs8_to_mg(data_raw_acceleration.i16bit[2]); // z
    #elif OMV_IMU_X_Y_ROTATION_DEGREES == 90
    float yr = lsm_from_fs8_to_mg(data_raw_acceleration.i16bit[0]); // x
    float zr = lsm_from_fs8_to_mg(data_raw_acceleration.i16bit[2]); // z
    #elif OMV_IMU_X_Y_ROTATION_DEGREES == 180
    float yr = -lsm_from_fs8_to_mg(data_raw_acceleration.i16bit[1]); // y
    float zr = lsm_from_fs8_to_mg(data_raw_acceleration.i16bit[2]); // z
    #elif OMV_IMU_X_Y_ROTATION_DEGREES == 270
    float yr = -lsm_from_fs8_to_mg(data_raw_acceleration.i16bit[0]); // x
    float zr = lsm_from_fs8_to_mg(data_raw_acceleration.i16bit[2]); // z
    #endif
    #if OMV_IMU_MOUNTING_Z_DIRECTION == 1 // default is -1 (IMU pointing reverse of camera)
    yr = -yr;
    zr = -zr;
    #endif
    return IM_RAD2DEG(fast_atan2f(zr, -yr));
}
void py_imu_init();

static mp_obj_t py_imu_acceleration_mg() {
    error_on_not_ready();

    axis3bit16_t data_raw_acceleration = {};
    LSM_FUNC(acceleration_raw_get) (&dev_ctx, data_raw_acceleration.u8bit);
    return py_imu_tuple(lsm_from_fs8_to_mg(data_raw_acceleration.i16bit[0]),
                        lsm_from_fs8_to_mg(data_raw_acceleration.i16bit[1]),
                        lsm_from_fs8_to_mg(data_raw_acceleration.i16bit[2]));
}
static MP_DEFINE_CONST_FUN_OBJ_0(py_imu_acceleration_mg_obj, py_imu_acceleration_mg);

static mp_obj_t py_imu_angular_rate_mdps() {
    error_on_not_ready();

    axis3bit16_t data_raw_angular_rate = {};
    LSM_FUNC(angular_rate_raw_get) (&dev_ctx, data_raw_angular_rate.u8bit);
    return py_imu_tuple(lsm_from_fs2000_to_mdps(data_raw_angular_rate.i16bit[0]),
                        lsm_from_fs2000_to_mdps(data_raw_angular_rate.i16bit[1]),
                        lsm_from_fs2000_to_mdps(data_raw_angular_rate.i16bit[2]));
}
static MP_DEFINE_CONST_FUN_OBJ_0(py_imu_angular_rate_mdps_obj, py_imu_angular_rate_mdps);

static mp_obj_t py_imu_temperature_c() {
    error_on_not_ready();

    axis1bit16_t data_raw_temperature = {};
    LSM_FUNC(temperature_raw_get) (&dev_ctx, data_raw_temperature.u8bit);
    return mp_obj_new_float(LSM_FUNC(from_lsb_to_celsius) (data_raw_temperature.i16bit));
}
static MP_DEFINE_CONST_FUN_OBJ_0(py_imu_temperature_c_obj, py_imu_temperature_c);

static mp_obj_t py_imu_roll() {
    error_on_not_ready();

    return mp_obj_new_float(py_imu_get_roll());
}
static MP_DEFINE_CONST_FUN_OBJ_0(py_imu_roll_obj, py_imu_roll);

static mp_obj_t py_imu_pitch() {
    error_on_not_ready();

    return mp_obj_new_float(py_imu_get_pitch());
}
static MP_DEFINE_CONST_FUN_OBJ_0(py_imu_pitch_obj, py_imu_pitch);

static mp_obj_t py_imu_sleep(mp_obj_t enable) {
    error_on_not_ready();

    bool en = mp_obj_get_int(enable);
    LSM_FUNC(xl_data_rate_set) (&dev_ctx, en ? LSM_CONST(XL_ODR_OFF) : LSM_CONST(XL_ODR_52Hz));
    LSM_FUNC(gy_data_rate_set) (&dev_ctx, en ? LSM_CONST(GY_ODR_OFF) : LSM_CONST(GY_ODR_52Hz));
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_1(py_imu_sleep_obj, py_imu_sleep);

static mp_obj_t py_imu_write_reg(mp_obj_t addr, mp_obj_t val) {
    error_on_not_ready();

    uint8_t v = mp_obj_get_int(val);
    LSM_FUNC(write_reg) (&dev_ctx, mp_obj_get_int(addr), &v, sizeof(v));
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_2(py_imu_write_reg_obj, py_imu_write_reg);

static mp_obj_t py_imu_read_reg(size_t n_args, const mp_obj_t *args) {
    error_on_not_ready();

    // Burst read into a caller-provided bytearray when buf is given.
    if (n_args > 1 && args[1] != mp_const_none) {
        mp_buffer_info_t bufinfo;
        mp_get_buffer_raise(args[1], &bufinfo, MP_BUFFER_WRITE);
        if (bufinfo.len > 0) {
            LSM_FUNC(read_reg) (&dev_ctx, mp_obj_get_int(args[0]), bufinfo.buf, bufinfo.len);
        }
        return mp_const_none;
    }

    uint8_t v;
    LSM_FUNC(read_reg) (&dev_ctx, mp_obj_get_int(args[0]), &v, sizeof(v));
    return mp_obj_new_int(v);
}
static MP_DEFINE_CONST_FUN_OBJ_VAR_BETWEEN(py_imu_read_reg_obj, 1, 2, py_imu_read_reg);

#if OMV_IMU_MOUNTING_Z_DIRECTION != -1
#error "The camera axes of imu.read() are only defined for IMUs facing backward."
#endif

// Samples dropped after changing the rate, the first ones are invalid.
#define IMU_DISCARD     (4)

typedef struct {
    uint16_t rate;
    uint8_t xl_odr;
    uint8_t gy_odr;
    #if defined(OMV_IMU_CHIP_LSM6DSM)
    uint8_t fifo_odr;
    #endif
} py_imu_rate_t;

#if defined(OMV_IMU_CHIP_LSM6DSM)
#define IMU_RATE(hz, odr) { hz, LSM_CONST(XL_ODR_##odr), LSM_CONST(GY_ODR_##odr), LSM_CONST(FIFO_##odr) }
#else
#define IMU_RATE(hz, odr) { hz, LSM_CONST(XL_ODR_##odr), LSM_CONST(GY_ODR_##odr) }
#endif

static const py_imu_rate_t py_imu_rates[] = {
    IMU_RATE(52, 52Hz),
    IMU_RATE(104, 104Hz),
    IMU_RATE(208, 208Hz),
    #if defined(OMV_IMU_CHIP_LSM6DSOX)
    IMU_RATE(416, 417Hz),
    #else
    IMU_RATE(416, 416Hz),
    #endif
    IMU_RATE(833, 833Hz),
};

static bool py_imu_fifo = false;
static int py_imu_discard = 0;

// config(rate=52, fifo=False)
// Sets the sample rate of both sensors in Hz, and with fifo, batches their samples in the
// IMU's FIFO, which read() returns.
static mp_obj_t py_imu_config(size_t n_args, const mp_obj_t *pos_args, mp_map_t *kw_args) {
    enum { ARG_rate, ARG_fifo };
    static const mp_arg_t allowed_args[] = {
        { MP_QSTR_rate, MP_ARG_INT,  {.u_int = 52} },
        { MP_QSTR_fifo, MP_ARG_BOOL, {.u_bool = false} },
    };

    mp_arg_val_t args[MP_ARRAY_SIZE(allowed_args)];
    mp_arg_parse_all(n_args, pos_args, kw_args, MP_ARRAY_SIZE(allowed_args), allowed_args, args);

    error_on_not_ready();

    const py_imu_rate_t *rate = NULL;
    for (size_t i = 0; i < MP_ARRAY_SIZE(py_imu_rates); i++) {
        if (py_imu_rates[i].rate == args[ARG_rate].u_int) {
            rate = &py_imu_rates[i];
        }
    }

    if (!rate) {
        mp_raise_ValueError(MP_ERROR_TEXT("Expected a rate of 52, 104, 208, 416 or 833 Hz"));
    }

    LSM_FUNC(xl_data_rate_set) (&dev_ctx, rate->xl_odr);
    LSM_FUNC(gy_data_rate_set) (&dev_ctx, rate->gy_odr);

    #if defined(OMV_IMU_CHIP_LSM6DSM)
    // Bypass mode empties the FIFO. Continuous mode keeps the newest samples.
    LSM_FUNC(fifo_mode_set) (&dev_ctx, LSM_CONST(BYPASS_MODE));
    if (args[ARG_fifo].u_bool) {
        LSM_FUNC(fifo_xl_batch_set) (&dev_ctx, LSM_CONST(FIFO_XL_NO_DEC));
        LSM_FUNC(fifo_gy_batch_set) (&dev_ctx, LSM_CONST(FIFO_GY_NO_DEC));
        LSM_FUNC(fifo_data_rate_set) (&dev_ctx, rate->fifo_odr);
        LSM_FUNC(fifo_mode_set) (&dev_ctx, LSM_CONST(STREAM_MODE));
    }
    #else
    if (args[ARG_fifo].u_bool) {
        mp_raise_ValueError(MP_ERROR_TEXT("FIFO not supported"));
    }
    #endif

    py_imu_fifo = args[ARG_fifo].u_bool;
    py_imu_discard = IMU_DISCARD;
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_KW(py_imu_config_obj, 0, py_imu_config);

// Stores a sample of raw gyroscope and accelerometer data in the camera's axes: x right,
// y down and z forward, as in the image. The IMU's x and y are rotated as for roll() and
// pitch(), and its z points backward.
static void py_imu_sample(float *out, const int16_t *gyro, const int16_t *accel) {
    for (int i = 0; i < 2; i++) {
        const int16_t *raw = i ? accel : gyro;
        float x, y, z;
        if (i) {
            x = lsm_from_fs8_to_mg(raw[0]) / 1000.0f;
            y = lsm_from_fs8_to_mg(raw[1]) / 1000.0f;
            z = lsm_from_fs8_to_mg(raw[2]) / 1000.0f;
        } else {
            x = lsm_from_fs2000_to_mdps(raw[0]) / 1000.0f;
            y = lsm_from_fs2000_to_mdps(raw[1]) / 1000.0f;
            z = lsm_from_fs2000_to_mdps(raw[2]) / 1000.0f;
        }
        #if OMV_IMU_X_Y_ROTATION_DEGREES == 0
        float xr = x, yr = y;
        #elif OMV_IMU_X_Y_ROTATION_DEGREES == 90
        float xr = -y, yr = x;
        #elif OMV_IMU_X_Y_ROTATION_DEGREES == 180
        float xr = -x, yr = -y;
        #elif OMV_IMU_X_Y_ROTATION_DEGREES == 270
        float xr = y, yr = -x;
        #endif
        out[(i * 3) + 0] = xr;
        out[(i * 3) + 1] = -yr;
        out[(i * 3) + 2] = -z;
    }
}

// Returns the samples since the last read with the FIFO, or the latest sample, as a (N, 6)
// float array: gyroscope x, y, z in degrees per second, then accelerometer x, y, z in g, in
// the camera's axes.
static mp_obj_t py_imu_read() {
    error_on_not_ready();

    size_t shape[ULAB_MAX_DIMS] = {0};
    shape[ULAB_MAX_DIMS - 1] = 6;

    #if defined(OMV_IMU_CHIP_LSM6DSM)
    if (py_imu_fifo) {
        // The FIFO holds 16-bit words, gyroscope x, y, z then accelerometer x, y, z for each
        // sample. The pattern is the word read next, and the words can be read in one burst.
        uint8_t status[4];
        LSM_FUNC(read_reg) (&dev_ctx, LSM6DSM_FIFO_STATUS1, status, sizeof(status));
        int words = status[0] | ((status[1] & 0x07) << 8);
        int pattern = status[2] | ((status[3] & 0x03) << 8);
        int16_t buf[6 * 20];

        // Skip to the start of a sample, and the samples to drop.
        if (pattern % 6) {
            int skip = 6 - (pattern % 6);
            LSM_FUNC(read_reg) (&dev_ctx, LSM6DSM_FIFO_DATA_OUT_L, (uint8_t *) buf, skip * 2);
            words -= skip;
        }

        int n = words / 6;
        while ((py_imu_discard > 0) && (n > 0)) {
            int count = MIN(MIN(n, py_imu_discard), 20);
            LSM_FUNC(read_reg) (&dev_ctx, LSM6DSM_FIFO_DATA_OUT_L, (uint8_t *) buf, count * 12);
            py_imu_discard -= count;
            n -= count;
        }

        shape[ULAB_MAX_DIMS - 2] = n;
        ndarray_obj_t *array = ndarray_new_dense_ndarray(2, shape, NDARRAY_FLOAT);
        float *out = (float *) array->array;

        for (int i = 0; i < n; ) {
            int count = MIN(n - i, 20);
            LSM_FUNC(read_reg) (&dev_ctx, LSM6DSM_FIFO_DATA_OUT_L, (uint8_t *) buf, count * 12);
            for (int k = 0; k < count; k++, i++) {
                py_imu_sample(out + (i * 6), buf + (k * 6), buf + (k * 6) + 3);
            }
        }

        return MP_OBJ_FROM_PTR(array);
    }
    #endif

    axis3bit16_t gyro, accel;
    LSM_FUNC(angular_rate_raw_get) (&dev_ctx, gyro.u8bit);
    LSM_FUNC(acceleration_raw_get) (&dev_ctx, accel.u8bit);

    shape[ULAB_MAX_DIMS - 2] = 1;
    ndarray_obj_t *array = ndarray_new_dense_ndarray(2, shape, NDARRAY_FLOAT);
    py_imu_sample((float *) array->array, gyro.i16bit, accel.i16bit);
    return MP_OBJ_FROM_PTR(array);
}
static MP_DEFINE_CONST_FUN_OBJ_0(py_imu_read_obj, py_imu_read);

static const mp_rom_map_elem_t globals_dict_table[] = {
    { MP_ROM_QSTR(MP_QSTR___name__),            MP_OBJ_NEW_QSTR(MP_QSTR_imu) },
    { MP_ROM_QSTR(MP_QSTR_acceleration_mg),     MP_ROM_PTR(&py_imu_acceleration_mg_obj) },
    { MP_ROM_QSTR(MP_QSTR_angular_rate_mdps),   MP_ROM_PTR(&py_imu_angular_rate_mdps_obj) },
    { MP_ROM_QSTR(MP_QSTR_temperature_c),       MP_ROM_PTR(&py_imu_temperature_c_obj) },
    { MP_ROM_QSTR(MP_QSTR_roll),                MP_ROM_PTR(&py_imu_roll_obj) },
    { MP_ROM_QSTR(MP_QSTR_pitch),               MP_ROM_PTR(&py_imu_pitch_obj) },
    { MP_ROM_QSTR(MP_QSTR_sleep),               MP_ROM_PTR(&py_imu_sleep_obj) },
    { MP_ROM_QSTR(MP_QSTR___write_reg),         MP_ROM_PTR(&py_imu_write_reg_obj) },
    { MP_ROM_QSTR(MP_QSTR___read_reg),          MP_ROM_PTR(&py_imu_read_reg_obj) },
    { MP_ROM_QSTR(MP_QSTR_config),              MP_ROM_PTR(&py_imu_config_obj) },
    { MP_ROM_QSTR(MP_QSTR_read),                MP_ROM_PTR(&py_imu_read_obj) },
};

static MP_DEFINE_CONST_DICT(globals_dict, globals_dict_table);

const mp_obj_module_t imu_module = {
    .base = { &mp_type_module },
    .globals = (mp_obj_t) &globals_dict
};

void py_imu_init() {
    uint8_t rst = 1;
    uint8_t whoamI = 0;

    platform_init(&imu_bus);

    // Try to read device id...
    for (int i = 0; (i < 10) && (whoamI != LSM_CONST(ID)); i++) {
        LSM_FUNC(device_id_get) (&dev_ctx, &whoamI);
        mp_event_wait_ms(1);
    }

    if (whoamI != LSM_CONST(ID)) {
        platform_deinit(&imu_bus);
        return;
    }

    LSM_FUNC(reset_set) (&dev_ctx, PROPERTY_ENABLE);

    for (int i = 0; (i < 10000) && rst; i++) {
        LSM_FUNC(reset_get) (&dev_ctx, &rst);
    }

    if (rst) {
        platform_deinit(&imu_bus);
        return;
    }

    LSM_FUNC(block_data_update_set) (&dev_ctx, PROPERTY_ENABLE);

    LSM_FUNC(xl_data_rate_set) (&dev_ctx, LSM_CONST(XL_ODR_52Hz));
    LSM_FUNC(gy_data_rate_set) (&dev_ctx, LSM_CONST(GY_ODR_52Hz));

    LSM_FUNC(xl_full_scale_set) (&dev_ctx, LSM_CONST(8g));
    LSM_FUNC(gy_full_scale_set) (&dev_ctx, LSM_CONST(2000dps));

    imu_initialized = true;
}

float py_imu_roll_rotation() {
    if (imu_initialized) {
        return py_imu_get_roll();
    }
    return 0.0f;
}

float py_imu_pitch_rotation() {
    if (imu_initialized) {
        return py_imu_get_pitch();
    }
    return 0.0f;
}

MP_REGISTER_MODULE(MP_QSTR_imu, imu_module);
#endif // MICROPY_PY_IMU
