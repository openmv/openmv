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
 *
 * Written from the E4 HWRM (section 16.4) and ITU-T T.81. Software writes the
 * JPEG header (SOI..SOS) and the hardware writes the entropy-coded data and EOI
 * right after it. All register access is polled, no interrupts are used.
 */
#include <string.h>
#include "soc.h"
#include "vc9000e.h"

// SWREG0: ID register.
#define ID_PRODUCT_SHIFT            (16)
#define ID_PRODUCT                  (0x9000)
#define ID_MAJOR_SHIFT              (8)
#define ID_MAJOR                    (0x10)

// SWREG1: interrupt register. Status bits are cleared by writing 1.
#define IRQ_ENC_IRQ                 (1u << 0)
#define IRQ_DIS                     (1u << 1)
#define IRQ_FRAME_RDY               (1u << 2)
#define IRQ_BUS_ERROR               (1u << 3)
#define IRQ_SW_RESET                (1u << 4)
#define IRQ_BUFFER_FULL             (1u << 5)
#define IRQ_TIMEOUT                 (1u << 6)
#define IRQ_LINE_BUFFER             (1u << 7)
#define IRQ_SLICE_RDY               (1u << 8)
#define IRQ_FUSE_ERROR              (1u << 9)
#define IRQ_TIMEOUT_INT_EN          (1u << 11)
#define IRQ_STRM_SEGMENT            (1u << 12)
#define IRQ_TYPE_MASK               (0x1FFu << 16)
#define IRQ_STATUS_MASK             (IRQ_ENC_IRQ | IRQ_FRAME_RDY | IRQ_BUS_ERROR | IRQ_SW_RESET | \
                                     IRQ_BUFFER_FULL | IRQ_TIMEOUT | IRQ_LINE_BUFFER | IRQ_SLICE_RDY | \
                                     IRQ_FUSE_ERROR | IRQ_STRM_SEGMENT)

// SWREG2: data configuration 0.
#define CFG0_STRM_SWAP_SHIFT        (12)
#define CFG0_PIC_SWAP_SHIFT         (8)

// SWREG4: control 0.
#define CTRL0_MODE_SHIFT            (29)
#define CTRL0_MODE_JPEG             (4)

// SWREG5: control 1.
#define CTRL1_WIDTH_SHIFT           (20)    // Units of 8 pixels.
#define CTRL1_HEIGHT_SHIFT          (8)     // Units of 8 pixels.
#define CTRL1_ENC_E                 (1u << 0)

// SWREG20: JPEG input.
#define JIN_ROWLENGTH_SHIFT         (17)
#define JIN_ROWLENGTH_MASK          (0x7FFF)

// SWREG38: pre-processor configuration.
#define PRP_INPUT_FORMAT_SHIFT      (28)
#define PRP_INPUT_YUV420SP          (1)
#define PRP_LUMOFFSET_SHIFT         (20)

// SWREG80 / SWREG214: synthesis configuration.
#define CFG_HWJPEGSUPPORT           (1u << 15)
#define CFG2_MAXWIDTH_MASK          (0x1FFF)    // Units of 8 pixels.

// SWREG81: hardware configuration 0.
#define HWCFG_MAX_BURST_SHIFT       (24)
#define HWCFG_TIMEOUT_OVERRIDE_E    (1u << 23)

// CGU CLK_ENA JPEG clock enable (HWRM 7.3.2.3.5).
#define CGU_CLK_ENA_JPEG            (1u << 30)

// Settings not specified by the HWRM. These must be confirmed on hardware.
#define VC9000E_STRM_SWAP           (0)     // Output byte swap vector (SWREG2).
#define VC9000E_PIC_SWAP            (0)     // Input byte swap vector (SWREG2).
#define VC9000E_MAX_BURST           (0x10)  // AXI max burst, HWRM default value (SWREG81).
#define VC9000E_AXI_RD_OUTSTANDING  (32)    // AXI read outstanding (SWREG261).
#define VC9000E_AXI_WR_OUTSTANDING  (32)    // AXI write outstanding (SWREG246).
#define VC9000E_IN_ALIGN            (16)    // Input base alignment, the rest goes in LUMOFFSET.
#define VC9000E_ABORT_SPINS         (100000)

// Limits from the HWRM.
#define VC9000E_MIN_SIZE            (32)
#define VC9000E_MAX_SIZE            (16384)
#define VC9000E_MIN_ROWLENGTH       (96)

// Only 4:2:0 coding works: 4:2:2 (SWREG18 JPEG_MODE with SWREG20 JPEG format
// 1) and luma only (SWREG20 JPEG format 2) stop with a hardware timeout. The
// encoded size is in 16 pixel MCUs and edge fill only covers up to 7 rows, so
// the hardware encodes the size rounded up to 16 (reading past the image) and
// the header declares the real size, so decoders crop it.
#define VC9000E_MCU_SIZE            (16)

// SWREG18: JPEG control. With JPEG_SLICE set, a run ends with an RST marker
// instead of EOI, so an image can be encoded one band at a time, each run from
// its own input address (measured: the output matches a single run). The low
// latency input controls (SWREG196, SWREG277) don't work: the encoder ignores
// the row pointers (SWREG80 HWLINEBUFSUPPORT is 0).
#define JCTRL_SLICE                 (1u << 25)
#define JCTRL_RST_MARKER            (0xFFD0)

#define ALIGN_UP(x, a)              (((x) + ((a) - 1)) & ~((a) - 1))

// Natural order coefficient index for each zigzag position (T.81 Figure A.6).
static const uint8_t zigzag_to_natural[64] = {
    0,  1,  8,  16, 9,  2,  3,  10,
    17, 24, 32, 25, 18, 11, 4,  5,
    12, 19, 26, 33, 40, 48, 41, 34,
    27, 20, 13, 6,  7,  14, 21, 28,
    35, 42, 49, 56, 57, 50, 43, 36,
    29, 22, 15, 23, 30, 37, 44, 51,
    58, 59, 52, 45, 38, 31, 39, 46,
    53, 60, 61, 54, 47, 55, 62, 63
};

// Natural order coefficient index stored in each quant register byte. Byte 0
// is the MSB of SWREG83 (luma) or SWREG99 (chroma), byte 63 the LSB of SWREG98
// or SWREG114. The HWRM only names these "entry 0..63". Measured on hardware
// (tests/jpeg_hw_qprobe.py): transposed 4x2 tiles, each group of 4 bytes is one
// column of 4 rows.
static const uint8_t quant_reg_to_natural[64] = {
    0,  8,  16, 24, 1,  9,  17, 25,
    32, 40, 48, 56, 33, 41, 49, 57,
    2,  10, 18, 26, 3,  11, 19, 27,
    34, 42, 50, 58, 35, 43, 51, 59,
    4,  12, 20, 28, 5,  13, 21, 29,
    36, 44, 52, 60, 37, 45, 53, 61,
    6,  14, 22, 30, 7,  15, 23, 31,
    38, 46, 54, 62, 39, 47, 55, 63
};

// T.81 Table K.1, natural order.
static const uint8_t std_luma_qt[64] = {
    16, 11, 10, 16, 24,  40,  51,  61,
    12, 12, 14, 19, 26,  58,  60,  55,
    14, 13, 16, 24, 40,  57,  69,  56,
    14, 17, 22, 29, 51,  87,  80,  62,
    18, 22, 37, 56, 68,  109, 103, 77,
    24, 35, 55, 64, 81,  104, 113, 92,
    49, 64, 78, 87, 103, 121, 120, 101,
    72, 92, 95, 98, 112, 100, 103, 99
};

// T.81 Table K.2, natural order.
static const uint8_t std_chroma_qt[64] = {
    17, 18, 24, 47, 99, 99, 99, 99,
    18, 21, 26, 66, 99, 99, 99, 99,
    24, 26, 56, 99, 99, 99, 99, 99,
    47, 66, 99, 99, 99, 99, 99, 99,
    99, 99, 99, 99, 99, 99, 99, 99,
    99, 99, 99, 99, 99, 99, 99, 99,
    99, 99, 99, 99, 99, 99, 99, 99,
    99, 99, 99, 99, 99, 99, 99, 99
};

// T.81 Tables K.3 to K.6. 16 code length counts followed by the values.
static const uint8_t std_dc_luma_ht[16 + 12] = {
    0, 1, 5, 1, 1, 1, 1, 1, 1, 0, 0, 0, 0, 0, 0, 0,
    0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11
};

static const uint8_t std_dc_chroma_ht[16 + 12] = {
    0, 3, 1, 1, 1, 1, 1, 1, 1, 1, 1, 0, 0, 0, 0, 0,
    0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11
};

static const uint8_t std_ac_luma_ht[16 + 162] = {
    0, 2, 1, 3, 3, 2, 4, 3, 5, 5, 4, 4, 0, 0, 1, 0x7d,
    0x01, 0x02, 0x03, 0x00, 0x04, 0x11, 0x05, 0x12, 0x21,
    0x31, 0x41, 0x06, 0x13, 0x51, 0x61, 0x07, 0x22, 0x71,
    0x14, 0x32, 0x81, 0x91, 0xa1, 0x08, 0x23, 0x42, 0xb1,
    0xc1, 0x15, 0x52, 0xd1, 0xf0, 0x24, 0x33, 0x62, 0x72,
    0x82, 0x09, 0x0a, 0x16, 0x17, 0x18, 0x19, 0x1a, 0x25,
    0x26, 0x27, 0x28, 0x29, 0x2a, 0x34, 0x35, 0x36, 0x37,
    0x38, 0x39, 0x3a, 0x43, 0x44, 0x45, 0x46, 0x47, 0x48,
    0x49, 0x4a, 0x53, 0x54, 0x55, 0x56, 0x57, 0x58, 0x59,
    0x5a, 0x63, 0x64, 0x65, 0x66, 0x67, 0x68, 0x69, 0x6a,
    0x73, 0x74, 0x75, 0x76, 0x77, 0x78, 0x79, 0x7a, 0x83,
    0x84, 0x85, 0x86, 0x87, 0x88, 0x89, 0x8a, 0x92, 0x93,
    0x94, 0x95, 0x96, 0x97, 0x98, 0x99, 0x9a, 0xa2, 0xa3,
    0xa4, 0xa5, 0xa6, 0xa7, 0xa8, 0xa9, 0xaa, 0xb2, 0xb3,
    0xb4, 0xb5, 0xb6, 0xb7, 0xb8, 0xb9, 0xba, 0xc2, 0xc3,
    0xc4, 0xc5, 0xc6, 0xc7, 0xc8, 0xc9, 0xca, 0xd2, 0xd3,
    0xd4, 0xd5, 0xd6, 0xd7, 0xd8, 0xd9, 0xda, 0xe1, 0xe2,
    0xe3, 0xe4, 0xe5, 0xe6, 0xe7, 0xe8, 0xe9, 0xea, 0xf1,
    0xf2, 0xf3, 0xf4, 0xf5, 0xf6, 0xf7, 0xf8, 0xf9, 0xfa
};

static const uint8_t std_ac_chroma_ht[16 + 162] = {
    0, 2, 1, 2, 4, 4, 3, 4, 7, 5, 4, 4, 0, 1, 2, 0x77,
    0x00, 0x01, 0x02, 0x03, 0x11, 0x04, 0x05, 0x21, 0x31,
    0x06, 0x12, 0x41, 0x51, 0x07, 0x61, 0x71, 0x13, 0x22,
    0x32, 0x81, 0x08, 0x14, 0x42, 0x91, 0xa1, 0xb1, 0xc1,
    0x09, 0x23, 0x33, 0x52, 0xf0, 0x15, 0x62, 0x72, 0xd1,
    0x0a, 0x16, 0x24, 0x34, 0xe1, 0x25, 0xf1, 0x17, 0x18,
    0x19, 0x1a, 0x26, 0x27, 0x28, 0x29, 0x2a, 0x35, 0x36,
    0x37, 0x38, 0x39, 0x3a, 0x43, 0x44, 0x45, 0x46, 0x47,
    0x48, 0x49, 0x4a, 0x53, 0x54, 0x55, 0x56, 0x57, 0x58,
    0x59, 0x5a, 0x63, 0x64, 0x65, 0x66, 0x67, 0x68, 0x69,
    0x6a, 0x73, 0x74, 0x75, 0x76, 0x77, 0x78, 0x79, 0x7a,
    0x82, 0x83, 0x84, 0x85, 0x86, 0x87, 0x88, 0x89, 0x8a,
    0x92, 0x93, 0x94, 0x95, 0x96, 0x97, 0x98, 0x99, 0x9a,
    0xa2, 0xa3, 0xa4, 0xa5, 0xa6, 0xa7, 0xa8, 0xa9, 0xaa,
    0xb2, 0xb3, 0xb4, 0xb5, 0xb6, 0xb7, 0xb8, 0xb9, 0xba,
    0xc2, 0xc3, 0xc4, 0xc5, 0xc6, 0xc7, 0xc8, 0xc9, 0xca,
    0xd2, 0xd3, 0xd4, 0xd5, 0xd6, 0xd7, 0xd8, 0xd9, 0xda,
    0xe2, 0xe3, 0xe4, 0xe5, 0xe6, 0xe7, 0xe8, 0xe9, 0xea,
    0xf2, 0xf3, 0xf4, 0xf5, 0xf6, 0xf7, 0xf8, 0xf9, 0xfa
};

static const uint8_t jfif_app0[] = {
    0xFF, 0xE0,                     // APP0
    0x00, 0x10,                     // Length 16
    0x4A, 0x46, 0x49, 0x46, 0x00,   // "JFIF"
    0x01, 0x01,                     // Version 1.01
    0x00,                           // No units, aspect ratio only
    0x00, 0x01,                     // Xdensity 1
    0x00, 0x01,                     // Ydensity 1
    0x00, 0x00,                     // No thumbnail
};

void vc9000e_quant_table(uint8_t *table, int quality, bool chroma) {
    const uint8_t *base = chroma ? std_chroma_qt : std_luma_qt;

    // IJG quality scaling.
    quality = (quality < 1) ? 1 : (quality > 100) ? 100 : quality;
    int scale = (quality < 50) ? (5000 / quality) : (200 - quality * 2);

    for (int i = 0; i < 64; i++) {
        int q = (base[i] * scale + 50) / 100;
        table[i] = (q < 1) ? 1 : (q > 255) ? 255 : q;
    }
}

static void vc9000e_write_quant(volatile uint32_t *regs, const uint8_t *table) {
    for (int i = 0; i < 16; i++) {
        uint32_t v = 0;
        for (int j = 0; j < 4; j++) {
            v = (v << 8) | table[quant_reg_to_natural[i * 4 + j]];
        }
        regs[i] = v;
    }
}

static uint8_t *put_u16(uint8_t *p, uint32_t v) {
    *p++ = v >> 8;
    *p++ = v;
    return p;
}

static uint8_t *put_dqt(uint8_t *p, int id, const uint8_t *table) {
    *p++ = id; // Pq = 0 (8-bit), Tq = id
    for (int i = 0; i < 64; i++) {
        *p++ = table[zigzag_to_natural[i]];
    }
    return p;
}

static uint8_t *put_dht(uint8_t *p, int tc_th, const uint8_t *ht, size_t size) {
    *p++ = tc_th;
    memcpy(p, ht, size);
    return p + size;
}

int vc9000e_write_header(uint8_t *buf, size_t size, uint32_t buf_addr, const vc9000e_config_t *cfg) {
    // Always 3 components, 4:2:0.
    int ncomp = 3;
    int ntables = 2;

    // Header size before padding.
    size_t dht_len = 2 + sizeof(std_dc_luma_ht) + 1 + sizeof(std_ac_luma_ht) + 1 +
                     sizeof(std_dc_chroma_ht) + 1 + sizeof(std_ac_chroma_ht) + 1;

    size_t dri_size = cfg->band_height ? 6 : 0;
    size_t hdr_size = 2 + sizeof(jfif_app0) +
                      2 + 2 + ntables * 65 +
                      2 + 8 + ncomp * 3 +
                      2 + dht_len +
                      dri_size +
                      2 + 6 + ncomp * 2;

    // Pad with a COM segment (4 bytes minimum) so the hardware output is aligned.
    size_t pad = ALIGN_UP(buf_addr + hdr_size, VC9000E_OUT_ALIGN) - (buf_addr + hdr_size);
    if (pad && pad < 4) {
        pad += VC9000E_OUT_ALIGN;
    }

    if ((hdr_size + pad) > size) {
        return VC9000E_ERR_OVERFLOW;
    }

    uint8_t *p = buf;

    // SOI
    p = put_u16(p, 0xFFD8);

    // APP0
    memcpy(p, jfif_app0, sizeof(jfif_app0));
    p += sizeof(jfif_app0);

    // COM padding.
    if (pad) {
        p = put_u16(p, 0xFFFE);
        p = put_u16(p, pad - 2);
        memset(p, 0, pad - 4);
        p += pad - 4;
    }

    // DQT
    p = put_u16(p, 0xFFDB);
    p = put_u16(p, 2 + ntables * 65);
    p = put_dqt(p, 0, cfg->qt_luma);
    p = put_dqt(p, 1, cfg->qt_chroma);

    // SOF0
    p = put_u16(p, 0xFFC0);
    p = put_u16(p, 8 + ncomp * 3);
    *p++ = 8;
    p = put_u16(p, cfg->height);
    p = put_u16(p, cfg->width);
    *p++ = ncomp;
    *p++ = 1;   // Y
    *p++ = 0x22;
    *p++ = 0;
    *p++ = 2;   // Cb
    *p++ = 0x11;
    *p++ = 1;
    *p++ = 3;   // Cr
    *p++ = 0x11;
    *p++ = 1;

    // DHT
    p = put_u16(p, 0xFFC4);
    p = put_u16(p, dht_len);
    p = put_dht(p, 0x00, std_dc_luma_ht, sizeof(std_dc_luma_ht));
    p = put_dht(p, 0x10, std_ac_luma_ht, sizeof(std_ac_luma_ht));
    p = put_dht(p, 0x01, std_dc_chroma_ht, sizeof(std_dc_chroma_ht));
    p = put_dht(p, 0x11, std_ac_chroma_ht, sizeof(std_ac_chroma_ht));

    // DRI: one restart interval per band.
    if (cfg->band_height) {
        p = put_u16(p, 0xFFDD);
        p = put_u16(p, 4);
        p = put_u16(p, (ALIGN_UP(cfg->width, VC9000E_MCU_SIZE) / VC9000E_MCU_SIZE) *
                    (cfg->band_height / VC9000E_MCU_SIZE));
    }

    // SOS
    p = put_u16(p, 0xFFDA);
    p = put_u16(p, 6 + ncomp * 2);
    *p++ = ncomp;
    *p++ = 1;
    *p++ = 0x00;
    *p++ = 2;
    *p++ = 0x11;
    *p++ = 3;
    *p++ = 0x11;
    *p++ = 0;   // Ss
    *p++ = 63;  // Se
    *p++ = 0;   // Ah/Al

    return p - buf;
}

int vc9000e_init(void) {
    CGU->CLK_ENA |= CGU_CLK_ENA_JPEG;

    uint32_t id = JPEG->JPEG_SWREG0;
    if (((id >> ID_PRODUCT_SHIFT) != ID_PRODUCT) ||
        (((id >> ID_MAJOR_SHIFT) & 0xFF) != ID_MAJOR) ||
        !(JPEG->JPEG_SWREG80 & CFG_HWJPEGSUPPORT)) {
        return VC9000E_ERR_ID;
    }

    // Make sure the encoder is stopped.
    JPEG->JPEG_SWREG5 = 0;

    // Polled mode: disable the IRQ output, keep the HW timeout, clear status.
    JPEG->JPEG_SWREG1 = (JPEG->JPEG_SWREG1 & IRQ_TYPE_MASK) | IRQ_DIS | IRQ_TIMEOUT_INT_EN | IRQ_STATUS_MASK;

    // Byte swapping, AXI IDs 0.
    JPEG->JPEG_SWREG2 = (VC9000E_STRM_SWAP << CFG0_STRM_SWAP_SHIFT) |
                        (VC9000E_PIC_SWAP << CFG0_PIC_SWAP_SHIFT);

    // AXI burst length, HW controlled timeout.
    JPEG->JPEG_SWREG81 = (VC9000E_MAX_BURST << HWCFG_MAX_BURST_SHIFT);
    JPEG->JPEG_SWREG185 = 0;

    // AXI outstanding transactions.
    JPEG->JPEG_SWREG261 = (VC9000E_AXI_RD_OUTSTANDING & 0xFF) << 4;
    JPEG->JPEG_SWREG246 = (VC9000E_AXI_WR_OUTSTANDING & 0xFF) << 6;

    // JPEG mode.
    JPEG->JPEG_SWREG4 = (CTRL0_MODE_JPEG << CTRL0_MODE_SHIFT);

    return VC9000E_OK;
}

void vc9000e_deinit(void) {
    vc9000e_abort();
    CGU->CLK_ENA &= ~CGU_CLK_ENA_JPEG;
}

void vc9000e_abort(void) {
    // The HWRM has no abort procedure. Clear the enable bit and wait for
    // the AXI bus to drain.
    JPEG->JPEG_SWREG5 &= ~CTRL1_ENC_E;
    for (int i = 0; (i < VC9000E_ABORT_SPINS) && JPEG->JPEG_SWREG317; i++) {
    }
    JPEG->JPEG_SWREG1 = (JPEG->JPEG_SWREG1 & ~IRQ_STATUS_MASK) | IRQ_STATUS_MASK;
}

static int vc9000e_check(const vc9000e_config_t *cfg) {
    uint32_t w = cfg->width;
    uint32_t h = cfg->height;
    uint32_t max_w = (JPEG->JPEG_SWREG214 & CFG2_MAXWIDTH_MASK) * 8;
    if ((w < VC9000E_MIN_SIZE) || (w > max_w) || (w > VC9000E_MAX_SIZE) || (w & 1) ||
        (h < VC9000E_MIN_SIZE) || (h > VC9000E_MAX_SIZE) ||
        (cfg->row_length < w) || (cfg->row_length < VC9000E_MIN_ROWLENGTH) ||
        (cfg->row_length > JIN_ROWLENGTH_MASK) ||
        (cfg->band_height % VC9000E_MCU_SIZE)) {
        return VC9000E_ERR_PARAM;
    }

    // Bands pass their own UV address.
    if (!cfg->qt_luma || !cfg->qt_chroma || (!cfg->band_height && !cfg->chroma_addr)) {
        return VC9000E_ERR_PARAM;
    }
    return VC9000E_OK;
}

// Encodes enc_h rows (a multiple of 16) from in_addr.
static void vc9000e_run(const vc9000e_config_t *cfg, uint32_t in_addr, uint32_t uv_addr, uint32_t enc_h,
                        uint32_t jctrl, uint32_t strm_addr, uint32_t strm_size) {
    uint32_t enc_w = ALIGN_UP(cfg->width, VC9000E_MCU_SIZE);
    uint32_t in_base = in_addr & ~(VC9000E_IN_ALIGN - 1);
    uint32_t in_offset = in_addr & (VC9000E_IN_ALIGN - 1);

    // Stop and clear any pending status.
    JPEG->JPEG_SWREG5 = 0;
    JPEG->JPEG_SWREG1 = (JPEG->JPEG_SWREG1 & IRQ_TYPE_MASK) | IRQ_DIS | IRQ_TIMEOUT_INT_EN | IRQ_STATUS_MASK;

    JPEG->JPEG_SWREG4 = (CTRL0_MODE_JPEG << CTRL0_MODE_SHIFT);

    // Output stream.
    JPEG->JPEG_SWREG8 = strm_addr;
    JPEG->JPEG_SWREG59 = 0;
    JPEG->JPEG_SWREG9 = strm_size;

    // Input buffers.
    JPEG->JPEG_SWREG12 = in_base;
    // NV12: the UV plane, SWREG14 (the Cr plane for planar input) is unused.
    JPEG->JPEG_SWREG13 = uv_addr;
    JPEG->JPEG_SWREG14 = uv_addr;
    JPEG->JPEG_SWREG53 = 0;
    JPEG->JPEG_SWREG54 = 0;
    JPEG->JPEG_SWREG55 = 0;
    JPEG->JPEG_SWREG37 = 0;
    JPEG->JPEG_SWREG210 = cfg->row_length << 12;
    JPEG->JPEG_SWREG211 = cfg->chroma_stride << 12;

    // Pre-processor: input format (NV12) and luma offset, no edge fill.
    JPEG->JPEG_SWREG38 = (PRP_INPUT_YUV420SP << PRP_INPUT_FORMAT_SHIFT) |
                         (in_offset << PRP_LUMOFFSET_SHIFT);
    JPEG->JPEG_SWREG44 = 0;
    JPEG->JPEG_SWREG45 = 0;
    JPEG->JPEG_SWREG224 = 0;

    // JPEG mode: 4:2:0, ending with EOI or RST, header is byte aligned.
    JPEG->JPEG_SWREG18 = jctrl;
    JPEG->JPEG_SWREG19 = 0;
    JPEG->JPEG_SWREG21 = 0;
    JPEG->JPEG_SWREG20 = (cfg->row_length << JIN_ROWLENGTH_SHIFT);
    JPEG->JPEG_SWREG249 = 0;

    // Quant tables.
    vc9000e_write_quant(&JPEG->JPEG_SWREG83, cfg->qt_luma);
    vc9000e_write_quant(&JPEG->JPEG_SWREG99, cfg->qt_chroma);

    // Low latency input off.
    JPEG->JPEG_SWREG196 = 0;
    JPEG->JPEG_SWREG197 = 0;
    JPEG->JPEG_SWREG281 = 0;
    JPEG->JPEG_SWREG277 = 0;

    // Start.
    __DSB();
    JPEG->JPEG_SWREG5 = ((enc_w / 8) << CTRL1_WIDTH_SHIFT) |
                        ((enc_h / 8) << CTRL1_HEIGHT_SHIFT) | CTRL1_ENC_E;
}

int vc9000e_start(const vc9000e_config_t *cfg) {
    int ret = vc9000e_check(cfg);
    if (ret < 0) {
        return ret;
    }
    if (cfg->band_height) {
        return VC9000E_ERR_PARAM;
    }

    // Write the header, the hardware output follows it.
    int hdr_size = vc9000e_write_header(cfg->out, cfg->out_size, cfg->out_addr, cfg);
    if (hdr_size < 0) {
        return hdr_size;
    }

    uint32_t strm_size = (cfg->out_size - hdr_size) & ~(VC9000E_OUT_ALIGN - 1);
    if (!strm_size) {
        return VC9000E_ERR_OVERFLOW;
    }

    vc9000e_run(cfg, cfg->in_addr, cfg->chroma_addr, ALIGN_UP(cfg->height, VC9000E_MCU_SIZE), 0,
                cfg->out_addr + hdr_size, strm_size);
    return hdr_size;
}

int vc9000e_start_band(const vc9000e_config_t *cfg, uint32_t in_addr, uint32_t uv_addr, uint32_t band,
                       uint32_t strm_addr, uint32_t strm_size) {
    int ret = vc9000e_check(cfg);
    if (ret < 0) {
        return ret;
    }

    uint32_t y = band * cfg->band_height;
    if (!cfg->band_height || (y >= cfg->height) || !strm_size) {
        return VC9000E_ERR_PARAM;
    }

    // Every band but the last ends with an RST marker, numbered by band.
    uint32_t rows = cfg->height - y;
    bool last = (rows <= cfg->band_height);
    uint32_t jctrl = (last ? 0 : JCTRL_SLICE) | (JCTRL_RST_MARKER + (band % 8));
    vc9000e_run(cfg, in_addr, uv_addr, last ? ALIGN_UP(rows, VC9000E_MCU_SIZE) : cfg->band_height, jctrl,
                strm_addr, strm_size);
    return VC9000E_OK;
}

int vc9000e_poll(void) {
    uint32_t status = JPEG->JPEG_SWREG1;

    if (status & IRQ_BUS_ERROR) {
        return VC9000E_ERR_BUS;
    } else if (status & IRQ_BUFFER_FULL) {
        return VC9000E_ERR_OVERFLOW;
    } else if (status & IRQ_TIMEOUT) {
        return VC9000E_ERR_HW_TIMEOUT;
    } else if (status & (IRQ_FUSE_ERROR | IRQ_SW_RESET)) {
        return VC9000E_ERR_FAILED;
    } else if (status & IRQ_FRAME_RDY) {
        // SWREG9 holds the output size once the frame is done.
        int size = JPEG->JPEG_SWREG9;
        JPEG->JPEG_SWREG1 = (status & ~IRQ_STATUS_MASK) | IRQ_STATUS_MASK;
        return (size > 0) ? size : VC9000E_ERR_FAILED;
    }
    return 0;
}

int vc9000e_wait(uint32_t timeout_ms, vc9000e_ticks_ms_t ticks_ms) {
    uint32_t start = ticks_ms();

    for (;;) {
        int ret = vc9000e_poll();
        if (ret > 0) {
            return ret;
        } else if (ret < 0) {
            vc9000e_abort();
            return ret;
        } else if ((ticks_ms() - start) > timeout_ms) {
            vc9000e_abort();
            return VC9000E_ERR_TIMEOUT;
        }
    }
}

int vc9000e_encode(const vc9000e_config_t *cfg, uint32_t timeout_ms, vc9000e_ticks_ms_t ticks_ms) {
    int hdr_size = vc9000e_start(cfg);
    if (hdr_size < 0) {
        return hdr_size;
    }

    int size = vc9000e_wait(timeout_ms, ticks_ms);
    if (size < 0) {
        return size;
    }

    if ((uint32_t) size > (cfg->out_size - hdr_size)) {
        return VC9000E_ERR_FAILED;
    }
    return hdr_size + size;
}
