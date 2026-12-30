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
 * VC9000E hardware JPEG encoder driver (Alif Ensemble E4).
 */
#ifndef __VC9000E_H__
#define __VC9000E_H__
#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

// Error codes.
#define VC9000E_OK              (0)
#define VC9000E_ERR_PARAM       (-1)    // Unsupported format, size or alignment.
#define VC9000E_ERR_ID          (-2)    // Unexpected ID or no JPEG support.
#define VC9000E_ERR_OVERFLOW    (-3)    // Output buffer full.
#define VC9000E_ERR_BUS         (-4)    // AXI bus error.
#define VC9000E_ERR_HW_TIMEOUT  (-5)    // Hardware idle timeout.
#define VC9000E_ERR_TIMEOUT     (-6)    // Software timeout.
#define VC9000E_ERR_FAILED      (-7)    // Any other hardware error.

// Alignment of the hardware output address. Covers the 128-bit bus and the
// 32-byte cache line, so the CPU-written header never shares a cache line with
// the hardware-written data.
#define VC9000E_OUT_ALIGN       (32)

// Input: the encoder only reads NV12 (a Y plane and an interleaved UV plane at
// half the height), whatever the input format field says (measured: the I420,
// YUYV and UYVY codes all read NV12).

// Returns a free running millisecond counter.
typedef uint32_t (*vc9000e_ticks_ms_t)(void);

typedef struct {
    uint32_t in_addr;       // Y plane bus address.
    uint32_t width;         // Image width in pixels (even).
    uint32_t height;        // Image height in pixels.
    uint32_t row_length;    // Y plane row length (stride) in pixels.
    // UV plane (Cb Cr pairs) bus address and row stride in bytes. A stride of 0
    // reads one row for the whole image, e.g. 128s for gray.
    uint32_t chroma_addr;
    uint32_t chroma_stride;
    const uint8_t *qt_luma;     // 64 entries, natural (raster) order.
    const uint8_t *qt_chroma;   // 64 entries, natural order.
    uint8_t *out;           // Output buffer, CPU address (the header is written here).
    uint32_t out_addr;      // Output buffer bus address (same memory as out).
    uint32_t out_size;      // Output buffer size in bytes.
    // Band height in rows (a multiple of 16) when the image is encoded one band
    // at a time from separate input buffers, 0 to encode it in one run.
    uint32_t band_height;
} vc9000e_config_t;

int vc9000e_init(void);
void vc9000e_deinit(void);

// Fills a 64-entry natural order quant table scaled for quality 1..100.
void vc9000e_quant_table(uint8_t *table, int quality, bool chroma);

// Writes SOI..SOS to buf, padded with a COM segment so that buf_addr + size
// is aligned to VC9000E_OUT_ALIGN. With bands, a DRI segment sets the restart
// interval to one band. Returns the header size or a negative error.
int vc9000e_write_header(uint8_t *buf, size_t size, uint32_t buf_addr, const vc9000e_config_t *cfg);

// Starts encoding band `band` (cfg->band_height rows, the last band has the
// rest) from in_addr (Y) and uv_addr (UV), writing the stream to strm_addr.
// Every band but the last ends with an RST marker, the last with EOI. The header must be written first,
// and each band started after the previous one is done, right after its output.
int vc9000e_start_band(const vc9000e_config_t *cfg, uint32_t in_addr, uint32_t uv_addr, uint32_t band,
                       uint32_t strm_addr, uint32_t strm_size);

// Writes the header and starts the encoder. Returns the header size or a negative error.
int vc9000e_start(const vc9000e_config_t *cfg);

// Returns 0 if busy, the number of bytes written by the hardware when done,
// or a negative error code.
int vc9000e_poll(void);

// Polls until done. Returns the number of bytes written by the hardware or a
// negative error code. Aborts the encoder on error or timeout.
int vc9000e_wait(uint32_t timeout_ms, vc9000e_ticks_ms_t ticks_ms);

// Stops the encoder.
void vc9000e_abort(void);

// Encodes one frame. Returns the total JPEG size (header + hardware bytes)
// written to cfg->out, or a negative error code.
int vc9000e_encode(const vc9000e_config_t *cfg, uint32_t timeout_ms, vc9000e_ticks_ms_t ticks_ms);

#endif // __VC9000E_H__
