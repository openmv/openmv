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
 * Blob detection code.
 */
#include "imlib.h"

typedef struct xylr {
    int16_t x, y, l, r, t_l, b_l;
} xylr_t;

#define BLOB_STACK_SIZE (128)


// Sums of x, x^2 and x^3 for x in [m, n].
static int64_t sum_m_to_n(int64_t m, int64_t n) {
    return ((n * (n + 1)) - (m * (m - 1))) / 2;
}

static int64_t sum_2_m_to_n(int64_t m, int64_t n) {
    return ((n * (n + 1) * ((2 * n) + 1)) - (m * (m - 1) * ((2 * m) - 1))) / 6;
}

static int64_t sum_3_m_to_n(int64_t m, int64_t n) {
    int64_t a = n * (n + 1) / 2;
    int64_t b = m * (m - 1) / 2;
    return a * a - b * b;
}

// Sums hist, which has a count for each column or row, into at most max_size equal bins.
static void blob_bin(const uint16_t *hist, unsigned int size, unsigned int max_size,
                     uint32_t **bins, uint16_t *bins_count) {
    if (*bins) {
        uma_free(*bins);
    }
    *bins_count = IM_MIN(max_size, size);
    *bins = uma_calloc(*bins_count * sizeof(uint32_t), 0);
    for (unsigned int i = 0; i < size; i++) {
        (*bins)[i * *bins_count / size] += hist[i];
    }
}

// Replaces the counts of dst, which start at dst_start, with the counts of both blobs, which start at
// start and span size columns or rows, freeing the counts of src.
static void blob_merge_hist(uint16_t **dst, int dst_start, int dst_size, uint16_t **src, int src_start,
                            int src_size, int start, int size) {
    uint16_t *hist = uma_calloc(size * sizeof(uint16_t), 0);
    for (int i = 0; i < dst_size; i++) {
        hist[dst_start - start + i] += (*dst)[i];
    }
    for (int i = 0; i < src_size; i++) {
        hist[src_start - start + i] += (*src)[i];
    }
    uma_free(*dst);
    uma_free(*src);
    *dst = hist;
    *src = NULL;
}

static float calc_roundness(float blob_a, float blob_b, float blob_c) {
    float roundness_div = fast_sqrtf((blob_b * blob_b) + ((blob_a - blob_c) * (blob_a - blob_c)));
    float roundness_sin = IM_DIV(blob_b, roundness_div);
    float roundness_cos = IM_DIV(blob_a - blob_c, roundness_div);
    float roundness_add = (blob_a + blob_c) / 2;
    float roundness_cos_mul = (blob_a - blob_c) / 2;
    float roundness_sin_mul = blob_b / 2;

    float roundness_0 = roundness_add + (roundness_cos * roundness_cos_mul) + (roundness_sin * roundness_sin_mul);
    float roundness_1 = roundness_add + (roundness_cos * roundness_cos_mul) - (roundness_sin * roundness_sin_mul);
    float roundness_2 = roundness_add - (roundness_cos * roundness_cos_mul) + (roundness_sin * roundness_sin_mul);
    float roundness_3 = roundness_add - (roundness_cos * roundness_cos_mul) - (roundness_sin * roundness_sin_mul);

    float roundness_max = IM_MAX(roundness_0, IM_MAX(roundness_1, IM_MAX(roundness_2, roundness_3)));
    float roundness_min = IM_MIN(roundness_0, IM_MIN(roundness_1, IM_MIN(roundness_2, roundness_3)));

    return IM_DIV(roundness_min, roundness_max);
}

// Returns n pixels (1 to 32) of a binary image row from x, selected by which of 0 and 1 are wanted. A
// binary pixel can only be 0 or 1, so those are tested once instead of each pixel.
static uint32_t blob_binary_word(uint32_t *row, int x, int n, bool zero, bool one) {
    uint32_t *p = row + (x >> UINT32_T_SHIFT);
    int s = x & UINT32_T_MASK;
    uint32_t bits = p[0] >> s;
    if (s && (s + n) > (int) UINT32_T_BITS) {
        bits |= p[1] << (UINT32_T_BITS - s);
    }
    bits = (one ? bits : 0) | (zero ? ~bits : 0);
    return n < (int) UINT32_T_BITS ? bits & ((1U << n) - 1) : bits;
}

// A bitmap the size of the ROI, which may be part of a binary image.
typedef struct blob_bits {
    uint32_t *data;
    int stride;     // In words.
} blob_bits_t;

static uint32_t *blob_bits_row(blob_bits_t *bits, int y) {
    return bits->data + (y * bits->stride);
}

static bool blob_bits_get(blob_bits_t *bits, int x, int y) {
    return IMAGE_GET_BINARY_PIXEL_FAST(blob_bits_row(bits, y), x);
}

// Returns the bits of word w of a row that are in [a, b].
static uint32_t blob_bits_range(int w, int a, int b) {
    uint32_t bits = ~0U;
    if (w == a >> UINT32_T_SHIFT) {
        bits &= ~0U << (a & UINT32_T_MASK);
    }
    if (w == b >> UINT32_T_SHIFT) {
        bits &= ~0U >> (UINT32_T_MASK - (b & UINT32_T_MASK));
    }
    return bits;
}

// Returns the first set bit of a row in [a, b], or -1.
static int blob_bits_find(uint32_t *row, int a, int b) {
    for (int w = a >> UINT32_T_SHIFT; w <= b >> UINT32_T_SHIFT; w++) {
        uint32_t word = row[w] & blob_bits_range(w, a, b);
        if (word) {
            return (w << UINT32_T_SHIFT) + __builtin_ctz(word);
        }
    }
    return -1;
}

// Returns the last bit of the run of set bits that starts at x, stopping at max.
static int blob_bits_run_right(uint32_t *row, int x, int max) {
    for (int w = x >> UINT32_T_SHIFT; ; w++) {
        uint32_t word = ~row[w];
        if (w == x >> UINT32_T_SHIFT) {
            word &= ~0U << (x & UINT32_T_MASK);
        }
        if (word) {
            return IM_MIN((int) (w << UINT32_T_SHIFT) + __builtin_ctz(word) - 1, max);
        }
        if ((w + 1) << UINT32_T_SHIFT > max) {
            return max;
        }
    }
}

// Returns the first bit of the run of set bits that ends at x, stopping at min.
static int blob_bits_run_left(uint32_t *row, int x, int min) {
    for (int w = x >> UINT32_T_SHIFT; ; w--) {
        uint32_t word = ~row[w];
        if (w == x >> UINT32_T_SHIFT) {
            word &= ~0U >> (UINT32_T_MASK - (x & UINT32_T_MASK));
        }
        if (word) {
            return IM_MAX((int) (w << UINT32_T_SHIFT) + (int) UINT32_T_MASK - __builtin_clz(word) + 1, min);
        }
        if (w << UINT32_T_SHIFT <= min) {
            return min;
        }
    }
}

// Sets or clears the bits of a row in [a, b].
static void blob_bits_put(uint32_t *row, int a, int b, bool value) {
    for (int w = a >> UINT32_T_SHIFT; w <= b >> UINT32_T_SHIFT; w++) {
        uint32_t bits = blob_bits_range(w, a, b);
        row[w] = value ? row[w] | bits : row[w] & ~bits;
    }
}

// The bitmaps blobs are found in. Thresholding the image into them is the only step that depends on
// the pixel format, and everything after it works on whole words.
typedef struct blob_mask {
    blob_bits_t fg;         // The pixels of the current threshold.
    blob_bits_t todo;       // The pixels of fg that haven't been filled yet.
    blob_bits_t claimed;    // The pixels of the thresholds before, with more than one.
    rectangle_t *roi;
    int w, h;
} blob_mask_t;

// Builds a word of a threshold's mask from n pixels.
#define BLOB_THRESHOLD_WORD(get_pixel, test_pixel)                \
    ({                                                            \
        uint32_t word = 0;                                        \
        for (int i = 0; i < n; i++) {                             \
            uint32_t pixel = get_pixel;                           \
            word |= (uint32_t) test_pixel(pixel, t, invert) << i; \
        }                                                         \
        word;                                                     \
    })

// Thresholds the ROI into fg and todo. A pixel goes to the first threshold it matches, so the pixels
// claimed by the thresholds before are left out, and then claimed.
static void blob_threshold(blob_mask_t *m, image_t *img, color_thresholds_list_lnk_data_t *t, bool invert) {
    rectangle_t *roi = m->roi;
    bool zero = COLOR_THRESHOLD_BINARY(0, t, invert);
    bool one = COLOR_THRESHOLD_BINARY(1, t, invert);
    size_t line_size = image_line_size(img);

    for (int y = 0; y < m->h; y++) {
        uint8_t *row = img->data + ((roi->y + y) * line_size);
        uint32_t *fg = blob_bits_row(&m->fg, y);
        uint32_t *todo = blob_bits_row(&m->todo, y);

        for (int w = 0; w < m->todo.stride; w++) {
            int x = roi->x + (w << UINT32_T_SHIFT);
            int n = IM_MIN((int) UINT32_T_BITS, m->w - (w << UINT32_T_SHIFT));
            uint32_t word;

            switch (img->pixfmt) {
                case PIXFORMAT_BINARY:
                    word = blob_binary_word((uint32_t *) row, x, n, zero, one);
                    break;
                case PIXFORMAT_GRAYSCALE:
                    word = BLOB_THRESHOLD_WORD(row[x + i], COLOR_THRESHOLD_GRAYSCALE);
                    break;
                default:
                    word = BLOB_THRESHOLD_WORD(((uint16_t *) row)[x + i], COLOR_THRESHOLD_RGB565);
                    break;
            }

            if (m->claimed.data) {
                uint32_t *claimed = blob_bits_row(&m->claimed, y) + w;
                word &= ~*claimed;
                *claimed |= word;
            }
            if (fg != (uint32_t *) row) {
                fg[w] = word;
            }
            todo[w] = word;
        }
    }
}

// Returns the first pixel of mask row y in [x, x_end) on the stride grid that hasn't been filled yet,
// or -1. x is on the grid.
static int blob_find_seed(blob_mask_t *m, int y, int x, int x_end, int x_stride) {
    uint32_t *row = blob_bits_row(&m->todo, y);
    while (x < x_end) {
        int i = blob_bits_find(row, x, x_end - 1);
        if (i < 0) {
            return -1;
        }
        x += ((i - x + x_stride - 1) / x_stride) * x_stride;
        if (x < x_end && IMAGE_GET_BINARY_PIXEL_FAST(row, x)) {
            return x;
        }
        x += x_stride;
    }
    return -1;
}

// The steps of each direction of a chain code, clockwise from +x.
static const int8_t blob_dx[8] = {1, 1, 0, -1, -1, -1, 0, 1};
static const int8_t blob_dy[8] = {0, 1, 1, 1, 0, -1, -1, -1};

// Returns true if a pixel, in the image, belongs to the current threshold.
static bool blob_trace_test(blob_mask_t *m, int x, int y) {
    x -= m->roi->x;
    y -= m->roi->y;
    return x >= 0 && x < m->w && y >= 0 && y < m->h && blob_bits_get(&m->fg, x, y);
}

// A buffer for the chain codes of the contour being traced, which grows as needed.
typedef struct blob_codes {
    uint8_t *data;
    size_t size;
} blob_codes_t;

static void blob_codes_put(blob_codes_t *codes, size_t i, int code) {
    size_t bit = i * 3;
    if (((bit >> 3) + 2) > codes->size) {
        size_t size = (codes->size * 2) + 64;
        codes->data = uma_realloc(codes->data, size, UMA_DTCM);
        memset(codes->data + codes->size, 0, size - codes->size);
        codes->size = size;
    }
    codes->data[bit >> 3] |= code << (bit & 7);
    codes->data[(bit >> 3) + 1] |= code >> (8 - (bit & 7));
}

// The length of a contour, as counts of its straight and diagonal steps.
typedef struct blob_length {
    uint32_t straight;
    uint32_t diagonal;
} blob_length_t;

static float blob_length(blob_length_t *length) {
    return length->straight + (length->diagonal * (float) M_SQRT2);
}

// Walks a contour of a blob with Suzuki's border following, using the 4 or 8 neighbors of each pixel,
// and measures it. The steps are put in codes, if given, and their count is returned. It starts at a
// pixel of the blob next to the background in direction outside, which is to the left of the blob's
// top-left pixel for its outer contour, and below a pixel for a hole.
static size_t blob_walk(blob_mask_t *m, blob_codes_t *codes, int connectivity, int x, int y, int outside,
                        blob_length_t *length) {
    int step = connectivity == 8 ? 1 : 2;
    int start_x = x;
    int start_y = y;
    size_t n = 0;
    int corner = -1;    // The direction of a 4-connected step that may start a corner to cut.
    length->straight = 0;
    length->diagonal = 0;

    // The last pixel of the contour is the first one found going clockwise from the background.
    int last = -1;
    for (int k = 0; k < 8; k += step) {
        int d = (outside + k) & 7;
        if (blob_trace_test(m, x + blob_dx[d], y + blob_dy[d])) {
            last = d;
            break;
        }
    }

    if (last < 0) {
        return 0;
    }

    int last_x = x + blob_dx[last];
    int last_y = y + blob_dy[last];

    // Each step searches counterclockwise from the pixel before, which always finds a pixel.
    for (int back = last;;) {
        int d = back;
        for (int k = step; k <= 8; k += step) {
            d = (back - k) & 7;
            if (blob_trace_test(m, x + blob_dx[d], y + blob_dy[d])) {
                break;
            }
        }

        if (codes) {
            blob_codes_put(codes, n, d);
        }
        n++;

        // The blob is on the left of each step. A 4-connected step that turns right, away from the
        // blob, cuts the corner between it and the step before, as an 8-connected contour does.
        if (step == 1) {
            length->diagonal += d & 1;
            length->straight += !(d & 1);
        } else if (corner >= 0 && ((d - corner) & 7) == 2) {
            length->diagonal++;
            corner = -1;
        } else {
            length->straight += corner >= 0;
            corner = d;
        }

        int next_x = x + blob_dx[d];
        int next_y = y + blob_dy[d];
        if (next_x == start_x && next_y == start_y && x == last_x && y == last_y) {
            break;
        }

        back = (d + 4) & 7;
        x = next_x;
        y = next_y;
    }

    length->straight += corner >= 0;
    return n;
}

// Traces a contour of a blob, keeping its steps.
static find_blobs_contour_t *blob_trace(blob_mask_t *m, blob_codes_t *codes, int connectivity, int x, int y,
                                        int outside) {
    blob_length_t length;
    size_t n = blob_walk(m, codes, connectivity, x, y, outside, &length);

    size_t bytes = ((n * 3) + 7) >> 3;
    find_blobs_contour_t *contour = uma_malloc(sizeof(find_blobs_contour_t) + bytes, 0);
    point_init(&contour->start, x, y);
    contour->hole = outside != 4;
    contour->approximated = false;
    contour->corners = 0;
    contour->steps = n;
    contour->straight_steps = length.straight;
    contour->diagonal_steps = length.diagonal;
    if (bytes) {
        memcpy(contour->codes, codes->data, bytes);
        memset(codes->data, 0, IM_MIN(bytes + 1, codes->size));
    }
    return contour;
}

// A growing stack of points.
typedef struct blob_points {
    point_t *data;
    size_t len, size;
} blob_points_t;

static void blob_points_push(blob_points_t *points, int x, int y) {
    if (points->len == points->size) {
        points->size = points->size * 2 + 64;
        points->data = uma_realloc(points->data, points->size * sizeof(point_t), UMA_DTCM);
    }
    point_init(&points->data[points->len++], x, y);
}

// The pixels of the blob being filled, for finding holes. The background found inside the blob's
// bounding box is marked in it too, and is cleared with the blob.
typedef struct blob_holes {
    image_t *member;    // The pixels of the blob, the size of the ROI.
    rectangle_t *roi;
    int x, y, w, h;     // The bounding box of the blob, in the ROI.
    int connectivity;   // Of the background.
    blob_points_t stack;
} blob_holes_t;

// Returns true for background in the bounding box that hasn't been found yet.
static bool blob_holes_test(blob_holes_t *h, int x, int y) {
    return x >= 0 && x < h->w && y >= 0 && y < h->h && !IMAGE_GET_BINARY_PIXEL(h->member, x + h->x, y + h->y);
}

// Finds the background connected to a pixel, with a scanline fill.
static void blob_holes_fill(blob_holes_t *h, int x, int y) {
    int e = h->connectivity == 8 ? 1 : 0;
    blob_points_push(&h->stack, x, y);

    while (h->stack.len) {
        point_t p = h->stack.data[--h->stack.len];
        if (!blob_holes_test(h, p.x, p.y)) {
            continue;
        }

        int left = p.x;
        int right = p.x;
        while (blob_holes_test(h, left - 1, p.y)) {
            left--;
        }
        while (blob_holes_test(h, right + 1, p.y)) {
            right++;
        }
        for (int i = left; i <= right; i++) {
            IMAGE_SET_BINARY_PIXEL(h->member, i + h->x, p.y + h->y);
        }

        // Push the first pixel of each run of background above and below.
        for (int ny = p.y - 1; ny <= p.y + 1; ny += 2) {
            for (int i = left - e, prev = false; i <= right + e; i++) {
                bool test = blob_holes_test(h, i, ny);
                if (test && !prev) {
                    blob_points_push(&h->stack, i, ny);
                }
                prev = test;
            }
        }
    }
}

// Adds the contours of the holes of a blob, which are the background inside its bounding box that
// isn't connected to the background around it.
static void blob_find_holes(blob_mask_t *m, blob_holes_t *h, blob_codes_t *codes, int connectivity,
                            find_blobs_list_lnk_data_t *blob) {
    h->x = blob->rect.x - h->roi->x;
    h->y = blob->rect.y - h->roi->y;
    h->w = blob->rect.w;
    h->h = blob->rect.h;
    h->connectivity = connectivity == 8 ? 4 : 8;

    // The background on the edge of the bounding box is around the blob, as is all it connects to.
    for (int x = 0; x < h->w; x++) {
        blob_holes_fill(h, x, 0);
        blob_holes_fill(h, x, h->h - 1);
    }
    for (int y = 0; y < h->h; y++) {
        blob_holes_fill(h, 0, y);
        blob_holes_fill(h, h->w - 1, y);
    }

    // The list of contours grows by doubling, as noise can make many holes.
    size_t size = blob->contours_count;
    for (int y = 1; y < h->h - 1; y++) {
        for (int x = 1; x < h->w - 1; x++) {
            if (blob_holes_test(h, x, y)) {
                if (blob->contours_count == size) {
                    blob->contours = uma_realloc(blob->contours, size * 2 * sizeof(find_blobs_contour_t *), 0);
                    size *= 2;
                }
                // The top-left pixel of a hole, which has a pixel of the blob above it.
                int ty = y + blob->rect.y - 1;
                blob->contours[blob->contours_count++] = blob_trace(m, codes, connectivity, x + blob->rect.x, ty, 2);
                blob_holes_fill(h, x, y);
            }
        }
    }
    blob->contours = uma_realloc(blob->contours, blob->contours_count * sizeof(find_blobs_contour_t *), 0);
}

size_t imlib_find_blobs_contour_size(find_blobs_contour_t *contour) {
    if (contour->approximated) {
        return sizeof(find_blobs_contour_t) + contour->corners * sizeof(point_t);
    }
    return sizeof(find_blobs_contour_t) + ((contour->steps * 3 + 7) >> 3);
}

// A closed contour has a point for each step, except one pixel, which has none.
size_t imlib_find_blobs_contour_len(find_blobs_contour_t *contour) {
    return contour->approximated ? contour->corners : IM_MAX(contour->steps, (uint32_t) 1);
}

// The length of a contour, from its straight and diagonal steps.
float imlib_find_blobs_contour_arc_length(find_blobs_contour_t *contour) {
    blob_length_t length = {contour->straight_steps, contour->diagonal_steps};
    return blob_length(&length);
}

// Moves a point by step i of a contour that isn't approximated.
void imlib_find_blobs_contour_step(find_blobs_contour_t *contour, size_t i, point_t *p) {
    size_t bit = i * 3;
    uint32_t bits = contour->codes[bit >> 3];
    if ((bit & 7) > 5) {
        bits |= contour->codes[(bit >> 3) + 1] << 8;
    }
    int code = (bits >> (bit & 7)) & 7;
    p->x += blob_dx[code];
    p->y += blob_dy[code];
}

// Writes the points of a contour, which has room for max(steps, 1) points, and returns how many.
size_t imlib_find_blobs_contour_decode(find_blobs_contour_t *contour, point_t *points) {
    if (contour->approximated) {
        memcpy(points, contour->points, contour->corners * sizeof(point_t));
        return contour->corners;
    }

    point_t p = contour->start;
    points[0] = p;
    for (size_t i = 0; (i + 1) < contour->steps; i++) {
        imlib_find_blobs_contour_step(contour, i, &p);
        points[i + 1] = p;
    }
    return imlib_find_blobs_contour_len(contour);
}

// Moves p, point i of a contour, to point i + 1, which is the first after the last.
static void blob_contour_next(find_blobs_contour_t *contour, size_t i, point_t *p) {
    if (contour->approximated) {
        *p = contour->points[(i + 1) % contour->corners];
    } else {
        imlib_find_blobs_contour_step(contour, i, p);
    }
}

static point_t blob_contour_first(find_blobs_contour_t *contour) {
    return contour->approximated ? contour->points[0] : contour->start;
}

// The area of the polygon through the points of a contour, with the shoelace formula.
float imlib_find_blobs_contour_area(find_blobs_contour_t *contour) {
    size_t n = contour->approximated ? contour->corners : contour->steps;
    point_t p = blob_contour_first(contour);
    int64_t area = 0;
    for (size_t i = 0; i < n; i++) {
        point_t q = p;
        blob_contour_next(contour, i, &q);
        area += ((int64_t) p.x * q.y) - ((int64_t) q.x * p.y);
        p = q;
    }
    return llabs(area) / 2.0f;
}

// Returns true if a point is on or inside the polygon through the points of a contour, which it's inside
// if an odd number of edges cross its row to its right.
bool imlib_find_blobs_contour_contains(find_blobs_contour_t *contour, int x, int y) {
    size_t n = contour->approximated ? contour->corners : contour->steps;
    point_t p = blob_contour_first(contour);
    if (p.x == x && p.y == y) {
        return true;
    }

    bool inside = false;
    for (size_t i = 0; i < n; i++) {
        point_t q = p;
        blob_contour_next(contour, i, &q);
        int64_t cross = ((int64_t) (q.x - p.x) * (y - p.y)) - ((int64_t) (q.y - p.y) * (x - p.x));
        if (!cross && x >= IM_MIN(p.x, q.x) && x <= IM_MAX(p.x, q.x) && y >= IM_MIN(p.y, q.y)
            && y <= IM_MAX(p.y, q.y)) {
            return true;
        }
        // The edge crosses the point's row, and the sign of the cross product says on which side.
        if ((p.y > y) != (q.y > y) && (q.y > p.y ? cross < 0 : cross > 0)) {
            inside = !inside;
        }
        p = q;
    }
    return inside;
}

// Douglas-Peucker: keeps the points of a closed polygon that are further than epsilon from the
// polygon through the points kept, in place, and returns how many there are. The first point is kept,
// as is the one furthest from it, and each side is split at its furthest point until none are.
size_t imlib_approx_poly(point_t *points, size_t n, float epsilon) {
    if (n <= 2) {
        return n;
    }

    uint8_t *keep = uma_calloc(n, UMA_DTCM);
    size_t stack_size = 64;
    size_t stack_len = 0;
    uint32_t *stack = uma_malloc(stack_size * sizeof(uint32_t), UMA_DTCM);

    size_t far = 0;
    int64_t far_d = -1;
    for (size_t i = 1; i < n; i++) {
        int64_t dx = points[i].x - points[0].x;
        int64_t dy = points[i].y - points[0].y;
        if (((dx * dx) + (dy * dy)) > far_d) {
            far_d = (dx * dx) + (dy * dy);
            far = i;
        }
    }

    keep[0] = true;
    keep[far] = true;
    uint32_t sides[4] = {0, far, far, n};
    for (int i = 0; i < 4; i++) {
        stack[stack_len++] = sides[i];
    }

    while (stack_len) {
        size_t b = stack[--stack_len];
        size_t a = stack[--stack_len];
        point_t *pa = &points[a];
        point_t *pb = &points[b % n];
        int64_t dx = pb->x - pa->x;
        int64_t dy = pb->y - pa->y;
        int64_t len_sq = (dx * dx) + (dy * dy);

        // The point furthest from the line has the largest cross product with it, or, when the ends are
        // the same point, is the furthest from it.
        size_t max_i = 0;
        int64_t max_d = -1;
        for (size_t i = a + 1; i < b; i++) {
            int64_t px = points[i].x - pa->x;
            int64_t py = points[i].y - pa->y;
            int64_t d = len_sq ? llabs((px * dy) - (py * dx)) : (px * px) + (py * py);
            if (d > max_d) {
                max_d = d;
                max_i = i;
            }
        }

        // The distance is the cross product over the length, or the square root of the squared distance.
        float d_sq = len_sq ? ((float) max_d * max_d) / len_sq : max_d;
        if (max_i && d_sq > epsilon * epsilon) {
            keep[max_i] = true;
            if ((stack_len + 4) > stack_size) {
                stack_size *= 2;
                stack = uma_realloc(stack, stack_size * sizeof(uint32_t), UMA_DTCM);
            }
            stack[stack_len++] = a;
            stack[stack_len++] = max_i;
            stack[stack_len++] = max_i;
            stack[stack_len++] = b;
        }
    }

    size_t kept = 0;
    for (size_t i = 0; i < n; i++) {
        if (keep[i]) {
            points[kept++] = points[i];
        }
    }

    uma_free(stack);
    uma_free(keep);
    return kept;
}

// Replaces a contour with the corners of a polygon approximating it.
static find_blobs_contour_t *blob_approx(find_blobs_contour_t *contour, blob_points_t *temp, float epsilon) {
    size_t n = IM_MAX(contour->steps, (uint32_t) 1);
    if (n > temp->size) {
        temp->size = n;
        temp->data = uma_realloc(temp->data, n * sizeof(point_t), UMA_DTCM);
    }

    imlib_find_blobs_contour_decode(contour, temp->data);
    size_t corners = imlib_approx_poly(temp->data, n, epsilon);

    find_blobs_contour_t *approx = uma_malloc(sizeof(find_blobs_contour_t) + (corners * sizeof(point_t)), 0);
    memcpy(approx, contour, sizeof(find_blobs_contour_t));
    approx->approximated = true;
    approx->corners = corners;
    memcpy(approx->points, temp->data, corners * sizeof(point_t));
    uma_free(contour);
    return approx;
}

static int blob_float_compare(const void *a, const void *b) {
    float p = *((const float *) a);
    float q = *((const float *) b);
    return (p > q) - (p < q);
}

// Draws contours, filling the area inside them with the even-odd rule, so holes stay empty, and then
// drawing their outlines, which are on the pixels at their edges.
void imlib_draw_contours(image_t *img, find_blobs_contour_t **contours, size_t n, int c, int thickness, bool fill) {
    size_t total = 0;
    for (size_t i = 0; i < n; i++) {
        total += IM_MAX(contours[i]->approximated ? contours[i]->corners : contours[i]->steps, (uint32_t) 1);
    }

    point_t *points = uma_malloc(total * sizeof(point_t), UMA_DTCM);
    size_t *starts = uma_malloc((n + 1) * sizeof(size_t), UMA_DTCM);
    int y_min = INT_MAX;
    int y_max = INT_MIN;

    starts[0] = 0;
    for (size_t i = 0; i < n; i++) {
        starts[i + 1] = starts[i] + imlib_find_blobs_contour_decode(contours[i], points + starts[i]);
    }

    for (size_t i = 0; i < total; i++) {
        y_min = IM_MIN(y_min, points[i].y);
        y_max = IM_MAX(y_max, points[i].y);
    }

    if (fill && total) {
        float *crossings = uma_malloc(total * sizeof(float), UMA_DTCM);

        for (int y = IM_MAX(y_min, 0); y <= IM_MIN(y_max, img->h - 1); y++) {
            size_t k = 0;
            for (size_t i = 0; i < n; i++) {
                for (size_t j = starts[i]; j < starts[i + 1]; j++) {
                    point_t *a = &points[j];
                    point_t *b = &points[((j + 1) < starts[i + 1]) ? (j + 1) : starts[i]];
                    if ((a->y <= y) != (b->y <= y)) {
                        crossings[k++] = a->x + (((float) (y - a->y) * (b->x - a->x)) / (b->y - a->y));
                    }
                }
            }

            qsort(crossings, k, sizeof(float), blob_float_compare);
            for (size_t i = 0; (i + 1) < k; i += 2) {
                int x0 = fast_ceilf(crossings[i]);
                int x1 = fast_floorf(crossings[i + 1]);
                if (x0 <= x1) {
                    imlib_draw_line(img, x0, y, x1, y, c, 1);
                }
            }
        }

        uma_free(crossings);
    }

    for (size_t i = 0; i < n; i++) {
        for (size_t j = starts[i]; j < starts[i + 1]; j++) {
            point_t *a = &points[j];
            point_t *b = &points[((j + 1) < starts[i + 1]) ? (j + 1) : starts[i]];
            imlib_draw_line(img, a->x, a->y, b->x, b->y, c, thickness);
        }
    }

    uma_free(starts);
    uma_free(points);
}

void imlib_find_blobs_free(find_blobs_list_lnk_data_t *blob) {
    uma_free(blob->hull);
    for (int i = 0; i < blob->contours_count; i++) {
        uma_free(blob->contours[i]);
    }
    if (blob->contours) {
        uma_free(blob->contours);
    }
    if (blob->x_hist_bins) {
        uma_free(blob->x_hist_bins);
    }
    if (blob->y_hist_bins) {
        uma_free(blob->y_hist_bins);
    }
    if (blob->x_hist) {
        uma_free(blob->x_hist);
    }
    if (blob->y_hist) {
        uma_free(blob->y_hist);
    }
}

// Adds the contours of src to dst.
static void blob_merge_contours(find_blobs_list_lnk_data_t *dst, find_blobs_list_lnk_data_t *src) {
    if (!src->contours_count) {
        return;
    }
    int n = dst->contours_count + src->contours_count;
    find_blobs_contour_t **contours = uma_malloc(n * sizeof(find_blobs_contour_t *), 0);
    memcpy(contours, dst->contours, dst->contours_count * sizeof(find_blobs_contour_t *));
    memcpy(contours + dst->contours_count, src->contours, src->contours_count * sizeof(find_blobs_contour_t *));
    if (dst->contours) {
        uma_free(dst->contours);
    }
    uma_free(src->contours);
    dst->contours = contours;
    dst->contours_count = n;
    src->contours = NULL;
    src->contours_count = 0;
}

static int64_t blob_cross(point_t *o, point_t *a, point_t *b) {
    return (int64_t) (a->x - o->x) * (b->y - o->y) - (int64_t) (a->y - o->y) * (b->x - o->x);
}

// Writes the convex hull of points sorted by y and then x to hull, which must have room for one more
// point than there are points, and returns its length. Uses Andrew's monotone chain.
static int blob_hull(point_t *points, int n, point_t *hull) {
    if (n < 3) {
        memcpy(hull, points, n * sizeof(point_t));
        return n == 2 && points[0].x == points[1].x && points[0].y == points[1].y ? 1 : n;
    }

    int k = 0;

    for (int i = 0; i < n; i++) {
        while (k >= 2 && blob_cross(&hull[k - 2], &hull[k - 1], &points[i]) <= 0) {
            k--;
        }
        hull[k++] = points[i];
    }

    for (int i = n - 2, t = k + 1; i >= 0; i--) {
        while (k >= t && blob_cross(&hull[k - 2], &hull[k - 1], &points[i]) <= 0) {
            k--;
        }
        hull[k++] = points[i];
    }

    return k - 1;
}

static int blob_point_compare(const void *a, const void *b) {
    const point_t *p = a;
    const point_t *q = b;
    return p->y != q->y ? p->y - q->y : p->x - q->x;
}

// Finds the convexity defects of a contour: between each two corners of its hull, in the order of the
// contour, the point of the contour furthest from the edge between them, if it's min_depth or further.
// defects needs room for one per point of the contour.
size_t imlib_find_blobs_contour_defects(find_blobs_contour_t *contour, float min_depth, find_blobs_defect_t *defects) {
    size_t n = imlib_find_blobs_contour_len(contour);
    point_t *points = uma_malloc(n * sizeof(point_t) * 4, UMA_DTCM);
    point_t *sorted = points + n;
    point_t *hull = sorted + n;
    n = imlib_find_blobs_contour_decode(contour, points);
    memcpy(sorted, points, n * sizeof(point_t));
    qsort(sorted, n, sizeof(point_t), blob_point_compare);
    int h = blob_hull(sorted, n, hull);

    // The corners of the hull, as indices of the contour, in its order.
    uint32_t *corners = (uint32_t *) sorted;
    size_t count = 0;
    for (size_t i = 0; i < n; i++) {
        for (int j = 0; j < h; j++) {
            if (points[i].x == hull[j].x && points[i].y == hull[j].y) {
                corners[count++] = i;
                hull[j].x = INT16_MIN;
                break;
            }
        }
    }

    size_t found = 0;
    for (size_t k = 0; count >= 3 && k < count; k++) {
        point_t *a = &points[corners[k]];
        point_t *b = &points[corners[(k + 1) % count]];
        int64_t dx = b->x - a->x;
        int64_t dy = b->y - a->y;
        int64_t max_cross = 0;
        size_t far = 0;
        for (size_t i = (corners[k] + 1) % n; i != corners[(k + 1) % count]; i = (i + 1) % n) {
            int64_t cross = llabs(((points[i].x - a->x) * dy) - ((points[i].y - a->y) * dx));
            if (cross > max_cross) {
                max_cross = cross;
                far = i;
            }
        }

        float depth = max_cross / fast_sqrtf((dx * dx) + (dy * dy));
        if (max_cross && depth >= min_depth) {
            defects[found].start = *a;
            defects[found].end = *b;
            defects[found].far = points[far];
            defects[found].depth = depth;
            found++;
        }
    }

    uma_free(points);
    return found;
}

// The Bhattacharyya distance between two histograms of n bins, which is 0 when they're the same and 1
// when they don't overlap. They don't need to be normalized.
float imlib_match_histograms(const float *a, const float *b, size_t n) {
    float sum_a = 0;
    float sum_b = 0;
    float sum_ab = 0;
    for (size_t i = 0; i < n; i++) {
        float p = IM_MAX(a[i], 0.0f);
        float q = IM_MAX(b[i], 0.0f);
        sum_a += p;
        sum_b += q;
        sum_ab += fast_sqrtf(p * q);
    }
    if (sum_a <= 0 || sum_b <= 0) {
        return sum_a <= 0 && sum_b <= 0 ? 0 : 1;
    }
    return fast_sqrtf(IM_MAX(1 - (sum_ab / fast_sqrtf(sum_a * sum_b)), 0.0f));
}

// Replaces the hull of dst with the hull of both blobs, freeing the hull of src.
static void blob_merge_hulls(find_blobs_list_lnk_data_t *dst, find_blobs_list_lnk_data_t *src) {
    int n = dst->hull_count + src->hull_count;
    point_t *points = uma_malloc((n * 2 + 1) * sizeof(point_t), UMA_DTCM);
    memcpy(points, dst->hull, dst->hull_count * sizeof(point_t));
    memcpy(points + dst->hull_count, src->hull, src->hull_count * sizeof(point_t));
    qsort(points, n, sizeof(point_t), blob_point_compare);

    point_t *hull = points + n;
    int k = blob_hull(points, n, hull);

    uma_free(dst->hull);
    uma_free(src->hull);
    dst->hull = uma_malloc(k * sizeof(point_t), 0);
    dst->hull_count = k;
    memcpy(dst->hull, hull, k * sizeof(point_t));
    uma_free(points);
    src->hull = NULL;
    src->hull_count = 0;
}

// Computes the centroid and central moments of a blob from its raw moments. The raw moments are
// first moved exactly to the pixel the centroid is in, so what's left for floats are small
// differences, instead of differences of large sums.
void imlib_find_blobs_moments(find_blobs_list_lnk_data_t *blob, find_blobs_moments_t *moments) {
    int64_t n = blob->pixels;
    int64_t x = blob->m10 / n;
    int64_t y = blob->m01 / n;
    float s10 = (float) (blob->m10 - x * n);
    float s01 = (float) (blob->m01 - y * n);
    float s20 = (float) (blob->m20 - 2 * x * blob->m10 + x * x * n);
    float s11 = (float) (blob->m11 - x * blob->m01 - y * blob->m10 + x * y * n);
    float s02 = (float) (blob->m02 - 2 * y * blob->m01 + y * y * n);
    float s30 = (float) (blob->m30 - 3 * x * blob->m20 + 3 * x * x * blob->m10 - x * x * x * n);
    float s21 = (float) (blob->m21 - 2 * x * blob->m11 - y * blob->m20 + 2 * x * y * blob->m10
                         + x * x * blob->m01 - x * x * y * n);
    float s12 = (float) (blob->m12 - 2 * y * blob->m11 - x * blob->m02 + 2 * x * y * blob->m01
                         + y * y * blob->m10 - x * y * y * n);
    float s03 = (float) (blob->m03 - 3 * y * blob->m02 + 3 * y * y * blob->m01 - y * y * y * n);
    float dx = s10 / (float) n;
    float dy = s01 / (float) n;

    moments->m00 = (float) n;
    moments->cx = (float) x + dx;
    moments->cy = (float) y + dy;
    moments->mu20 = s20 - dx * s10;
    moments->mu11 = s11 - dx * s01;
    moments->mu02 = s02 - dy * s01;
    moments->mu30 = s30 - 3 * dx * s20 + 2 * dx * dx * s10;
    moments->mu21 = s21 - 2 * dx * s11 - dy * s20 + 2 * dx * dx * s01;
    moments->mu12 = s12 - 2 * dy * s11 - dx * s02 + 2 * dy * dy * s10;
    moments->mu03 = s03 - 3 * dy * s02 + 2 * dy * dy * s01;
}

// The central moment mu_pq, for p + q <= 3, where mu00 is m00 and mu10 and mu01 are 0.
float imlib_find_blobs_mu(find_blobs_moments_t *moments, int p, int q) {
    switch (p * 4 + q) {
        case 0:
            return moments->m00;
        case 2 * 4 + 0:
            return moments->mu20;
        case 1 * 4 + 1:
            return moments->mu11;
        case 0 * 4 + 2:
            return moments->mu02;
        case 3 * 4 + 0:
            return moments->mu30;
        case 2 * 4 + 1:
            return moments->mu21;
        case 1 * 4 + 2:
            return moments->mu12;
        case 0 * 4 + 3:
            return moments->mu03;
        default:
            return 0;
    }
}

// The scale invariant moment nu_pq, mu_pq / m00^(1 + (p + q) / 2).
float imlib_find_blobs_nu(find_blobs_moments_t *moments, int p, int q) {
    return imlib_find_blobs_mu(moments, p, q) / powf(moments->m00, 1 + (p + q) / 2.0f);
}

// The raw moment m_pq, for p + q <= 3, which is a sum over the central moments:
// m_pq = sum(C(p, i) * C(q, j) * cx^(p - i) * cy^(q - j) * mu_ij).
float imlib_find_blobs_raw_moment(find_blobs_moments_t *moments, int p, int q) {
    static const uint8_t binomial[4][4] = {{1}, {1, 1}, {1, 2, 1}, {1, 3, 3, 1}};
    float value = 0;
    for (int i = 0; i <= p; i++) {
        for (int j = 0; j <= q; j++) {
            value += binomial[p][i] * binomial[q][j] * powf(moments->cx, p - i) * powf(moments->cy, q - j) *
                     imlib_find_blobs_mu(moments, i, j);
        }
    }
    return value;
}

// log10(|x|) with the sign of x.
static float blob_signed_log10(float x) {
    float log = log10f(fast_fabsf(x));
    return x < 0 ? -log : log;
}

// The seven Hu invariants, which don't change when a shape moves, scales or rotates. They span many
// orders of magnitude, so with log they're -sign(h) * log10(|h|) instead.
void imlib_find_blobs_hu(find_blobs_moments_t *moments, float *hu, bool log) {
    float n20 = imlib_find_blobs_nu(moments, 2, 0);
    float n11 = imlib_find_blobs_nu(moments, 1, 1);
    float n02 = imlib_find_blobs_nu(moments, 0, 2);
    float n30 = imlib_find_blobs_nu(moments, 3, 0);
    float n21 = imlib_find_blobs_nu(moments, 2, 1);
    float n12 = imlib_find_blobs_nu(moments, 1, 2);
    float n03 = imlib_find_blobs_nu(moments, 0, 3);

    float a = n30 + n12;
    float b = n21 + n03;
    float c = n30 - 3 * n12;
    float d = 3 * n21 - n03;
    hu[0] = n20 + n02;
    hu[1] = (n20 - n02) * (n20 - n02) + 4 * n11 * n11;
    hu[2] = c * c + d * d;
    hu[3] = a * a + b * b;
    hu[4] = c * a * (a * a - 3 * b * b) + d * b * (3 * a * a - b * b);
    hu[5] = (n20 - n02) * (a * a - b * b) + 4 * n11 * a * b;
    hu[6] = d * a * (a * a - 3 * b * b) - c * b * (3 * a * a - b * b);

    for (int i = 0; log && (i < 7); i++) {
        hu[i] = hu[i] == 0 ? 0 : blob_signed_log10(-hu[i]);
    }
}

// Compares two shapes by their Hu invariants, summing the differences of the inverses of their logs,
// which weighs the first invariants, which are the most stable, the most. 0 is a perfect match.
float imlib_match_shapes(const float *hu_a, const float *hu_b) {
    float result = 0;
    for (int i = 0; i < 7; i++) {
        // Values too small to compare are skipped.
        if (fast_fabsf(hu_a[i]) * 100000 <= 1 || fast_fabsf(hu_b[i]) * 100000 <= 1) {
            continue;
        }
        result += fast_fabsf(1 / blob_signed_log10(hu_b[i]) - 1 / blob_signed_log10(hu_a[i]));
    }
    return result;
}

// Returns the hull point furthest in direction (dx, dy), averaging the two ends of an edge facing it.
static point_t blob_extreme(find_blobs_list_lnk_data_t *blob, int dx, int dy) {
    int best = INT_MIN;
    int sum_x = 0;
    int sum_y = 0;
    int n = 0;
    for (int i = 0; i < blob->hull_count; i++) {
        int d = blob->hull[i].x * dx + blob->hull[i].y * dy;
        if (d > best) {
            best = d;
            sum_x = 0;
            sum_y = 0;
            n = 0;
        }
        if (d == best) {
            sum_x += blob->hull[i].x;
            sum_y += blob->hull[i].y;
            n += 1;
        }
    }
    return (point_t) {
        sum_x / n, sum_y / n
    };
}

// The left, top, right and bottom most points of a blob's hull, and the smallest rectangle around it.
void imlib_find_blobs_corners(find_blobs_list_lnk_data_t *blob, point_t *corners, point_t *min_corners) {
    corners[0] = blob_extreme(blob, -1, 0);
    corners[1] = blob_extreme(blob, 0, -1);
    corners[2] = blob_extreme(blob, 1, 0);
    corners[3] = blob_extreme(blob, 0, 1);
    point_min_area_rectangle(blob->hull, min_corners, blob->hull_count);
}

// Computes the centroid, rotation and roundness of a blob from its raw moments.
static void blob_update(find_blobs_list_lnk_data_t *blob) {
    find_blobs_moments_t m;
    imlib_find_blobs_moments(blob, &m);
    blob->centroid_x = m.cx;
    blob->centroid_y = m.cy;
    blob->rotation = fast_atan2f(2 * m.mu11, m.mu20 - m.mu02) / 2.0f;
    blob->roundness = calc_roundness(m.mu20, m.mu11, m.mu02);

    // A color code points from the centroid of its first color to that of its last, all the way around.
    if (blob->code & (blob->code - 1)) {
        float dx = ((float) blob->last_m10 / blob->last_pixels) - ((float) blob->first_m10 / blob->first_pixels);
        float dy = ((float) blob->last_m01 / blob->last_pixels) - ((float) blob->first_m01 / blob->first_pixels);
        blob->rotation = fast_atan2f(dy, dx);
    }
}

// Combines the first and last colors of two color codes, before their codes are.
static void blob_merge_code(find_blobs_list_lnk_data_t *dst, find_blobs_list_lnk_data_t *src) {
    int dst_first = __builtin_ctz(dst->code);
    int src_first = __builtin_ctz(src->code);
    if (src_first < dst_first) {
        dst->first_pixels = src->first_pixels;
        dst->first_m10 = src->first_m10;
        dst->first_m01 = src->first_m01;
    } else if (src_first == dst_first) {
        dst->first_pixels += src->first_pixels;
        dst->first_m10 += src->first_m10;
        dst->first_m01 += src->first_m01;
    }

    int dst_last = __builtin_clz(dst->code);
    int src_last = __builtin_clz(src->code);
    if (src_last < dst_last) {
        dst->last_pixels = src->last_pixels;
        dst->last_m10 = src->last_m10;
        dst->last_m01 = src->last_m01;
    } else if (src_last == dst_last) {
        dst->last_pixels += src->last_pixels;
        dst->last_m10 += src->last_m10;
        dst->last_m01 += src->last_m01;
    }
}

// Returns true if p is within the square root of limit_sq of the segment from a to b, in integers.
static bool blob_segment_near(point_t *p, point_t *a, point_t *b, int64_t limit_sq) {
    int64_t dx = b->x - a->x;
    int64_t dy = b->y - a->y;
    int64_t px = p->x - a->x;
    int64_t py = p->y - a->y;
    int64_t dot = (px * dx) + (py * dy);
    int64_t len_sq = (dx * dx) + (dy * dy);

    // Past the ends of the segment, the nearest point is an end.
    if (dot <= 0) {
        return ((px * px) + (py * py)) <= limit_sq;
    }
    if (dot >= len_sq) {
        int64_t qx = p->x - b->x;
        int64_t qy = p->y - b->y;
        return ((qx * qx) + (qy * qy)) <= limit_sq;
    }

    // Otherwise it's the distance to the line, which is cross / |ab|.
    int64_t cross = (px * dy) - (py * dx);
    return (cross * cross) <= (limit_sq * len_sq);
}

// Returns true if the projections of two hulls on an axis don't overlap.
static bool blob_hulls_apart_on(point_t *a, int na, point_t *b, int nb, int ax, int ay) {
    int a_min = INT_MAX;
    int a_max = INT_MIN;
    for (int i = 0; i < na; i++) {
        int d = (a[i].x * ax) + (a[i].y * ay);
        a_min = IM_MIN(a_min, d);
        a_max = IM_MAX(a_max, d);
    }
    int b_min = INT_MAX;
    int b_max = INT_MIN;
    for (int i = 0; i < nb; i++) {
        int d = (b[i].x * ax) + (b[i].y * ay);
        b_min = IM_MIN(b_min, d);
        b_max = IM_MAX(b_max, d);
    }
    return a_max < b_min || b_max < a_min;
}

// Returns true if two hulls overlap, which they do if no edge's normal separates them, nor the direction
// of a hull that is a line.
static bool blob_hulls_overlap(point_t *a, int na, point_t *b, int nb) {
    bool tested = false;
    for (int k = 0; k < 2; k++) {
        point_t *p = k ? b : a;
        int n = k ? nb : na;
        for (int i = 0; n > 1 && i < n; i++) {
            int dx = p[(i + 1) % n].x - p[i].x;
            int dy = p[(i + 1) % n].y - p[i].y;
            if (blob_hulls_apart_on(a, na, b, nb, -dy, dx)) {
                return false;
            }
            if (n == 2 && blob_hulls_apart_on(a, na, b, nb, dx, dy)) {
                return false;
            }
            tested = true;
        }
    }
    return tested;
}

// Returns true if a corner of hull a is within the square root of limit_sq of an edge of hull b.
static bool blob_hull_near(point_t *a, int na, point_t *b, int nb, int64_t limit_sq) {
    for (int i = 0; i < na; i++) {
        for (int j = 0; j < nb; j++) {
            if (blob_segment_near(&a[i], &b[j], &b[(j + 1) % nb], limit_sq)) {
                return true;
            }
        }
    }
    return false;
}

// Returns true if two blobs are within margin pixels of each other, measured between their hulls.
// Pixels that touch at a side or a corner are 0 apart, so a margin of m allows a squared distance
// between the centers of the pixels of (m + 1)^2 + 1.
static bool blob_near(find_blobs_list_lnk_data_t *a, find_blobs_list_lnk_data_t *b, int margin) {
    if (blob_hulls_overlap(a->hull, a->hull_count, b->hull, b->hull_count)) {
        return true;
    }
    int64_t limit_sq = ((int64_t) (margin + 1) * (margin + 1)) + 1;
    return blob_hull_near(a->hull, a->hull_count, b->hull, b->hull_count, limit_sq)
           || blob_hull_near(b->hull, b->hull_count, a->hull, a->hull_count, limit_sq);
}

void imlib_find_blobs(list_t *out, image_t *ptr, rectangle_t *roi, unsigned int x_stride, unsigned int y_stride,
                      list_t *thresholds, bool invert, unsigned int area_threshold, unsigned int pixels_threshold,
                      bool merge, int margin, bool (*threshold_cb) (void *, find_blobs_list_lnk_data_t *),
                      void *threshold_cb_arg,
                      bool (*merge_cb) (void *, find_blobs_list_lnk_data_t *, find_blobs_list_lnk_data_t *),
                      void *merge_cb_arg, unsigned int x_hist_bins_max, unsigned int y_hist_bins_max,
                      unsigned int connectivity, bool contours, bool holes, float approx) {
    list_init(out, sizeof(find_blobs_list_lnk_data_t));

    if (ptr->pixfmt != PIXFORMAT_BINARY && ptr->pixfmt != PIXFORMAT_GRAYSCALE && ptr->pixfmt != PIXFORMAT_RGB565) {
        return;
    }

    size_t thresholds_n = list_size(thresholds);
    color_thresholds_list_lnk_data_t **t = uma_malloc(thresholds_n * sizeof(*t), UMA_DTCM);
    size_t n = 0;
    list_for_each(it, thresholds) {
        t[n++] = list_get_data(it);
    }

    // A binary image that is its own mask is used in place, as the fill only clears todo.
    blob_mask_t m;
    m.roi = roi;
    m.w = roi->w;
    m.h = roi->h;
    m.todo.stride = (roi->w + UINT32_T_MASK) >> UINT32_T_SHIFT;
    size_t mask_size = m.todo.stride * roi->h * sizeof(uint32_t);
    m.todo.data = uma_malloc(mask_size, UMA_DTCM);

    bool in_place = ptr->pixfmt == PIXFORMAT_BINARY
                    && thresholds_n == 1
                    && COLOR_THRESHOLD_BINARY(1, t[0], invert)
                    && !COLOR_THRESHOLD_BINARY(0, t[0], invert)
                    && !(roi->x & UINT32_T_MASK);
    if (in_place) {
        m.fg.stride = IMAGE_BINARY_LINE_LEN(ptr);
        m.fg.data = ((uint32_t *) ptr->data) + (roi->y * m.fg.stride) + (roi->x >> UINT32_T_SHIFT);
    } else {
        m.fg.stride = m.todo.stride;
        m.fg.data = uma_malloc(mask_size, UMA_DTCM);
    }

    // With more than one threshold, a pixel goes to the first one it matches.
    m.claimed.stride = m.todo.stride;
    m.claimed.data = NULL;
    if (thresholds_n > 1) {
        m.claimed.data = uma_calloc(mask_size, UMA_DTCM);
    }

    uint16_t *x_hist_bins = NULL;
    if (x_hist_bins_max) {
        x_hist_bins = uma_malloc(ptr->w * sizeof(uint16_t), UMA_DTCM);
    }

    uint16_t *y_hist_bins = NULL;
    if (y_hist_bins_max) {
        y_hist_bins = uma_malloc(ptr->h * sizeof(uint16_t), UMA_DTCM);
    }

    // The first and last pixel of each row of the blob being filled, whose convex hull is the blob's.
    int16_t *row_left = uma_malloc(roi->h * sizeof(int16_t) * 2, UMA_DTCM);
    int16_t *row_right = row_left + roi->h;
    point_t *hull_points = uma_malloc((roi->h * 2 + 1) * sizeof(point_t) * 2, UMA_DTCM);
    point_t *hull = hull_points + roi->h * 2;

    for (int i = 0; i < roi->h; i++) {
        row_left[i] = INT16_MAX;
        row_right[i] = INT16_MIN;
    }

    blob_codes_t codes = {NULL, 0};
    blob_points_t approx_points = {NULL, 0, 0};

    // Finding holes needs to know which pixels belong to the blob being filled.
    image_t member = {.w = roi->w, .h = roi->h, .pixfmt = PIXFORMAT_BINARY};
    blob_holes_t holes_ctx = {.member = &member, .roi = roi};
    if (holes) {
        member.data = uma_calloc(image_size(&member), UMA_DTCM);
    }

    // The stack grows as the fill needs it. If it can't, the fill stops and the rest of the blob is
    // found as other blobs.
    lifo_t lifo = {.data_len = sizeof(xylr_t)};
    lifo_resize(&lifo, BLOB_STACK_SIZE, UMA_DTCM);

    for (size_t code = 0; code < thresholds_n; code++) {
        blob_threshold(&m, ptr, t[code], invert);

        for (int y = roi->y, yy = roi->y + roi->h; y < yy; y += y_stride) {
            imlib_poll_events();
            for (int x = roi->x + (y % x_stride); ; x += x_stride) {
                int my = y - roi->y;
                int mx = blob_find_seed(&m, my, x - roi->x, roi->w, x_stride);
                if (mx < 0) {
                    break;
                }
                x = mx + roi->x;

                int old_x = x;
                int old_y = y;

                int x_min = x;
                int x_max = x;
                int y_min = y;
                int y_max = y;
                int blob_pixels = 0;
                bool blob_split = false;    // The stack ran out, so the rest of the blob is found later.
                int64_t m10 = 0;
                int64_t m01 = 0;
                int64_t m20 = 0;
                int64_t m11 = 0;
                int64_t m02 = 0;
                int64_t m30 = 0;
                int64_t m21 = 0;
                int64_t m12 = 0;
                int64_t m03 = 0;

                if (x_hist_bins) {
                    memset(x_hist_bins, 0, ptr->w * sizeof(uint16_t));
                }
                if (y_hist_bins) {
                    memset(y_hist_bins, 0, ptr->h * sizeof(uint16_t));
                }

                // Scanline Flood Fill Algorithm //

                for (;;) {
                    uint32_t *todo_row = blob_bits_row(&m.todo, y - roi->y);
                    int left = blob_bits_run_left(todo_row, x - roi->x, 0) + roi->x;
                    int right = blob_bits_run_right(todo_row, x - roi->x, roi->w - 1) + roi->x;
                    blob_bits_put(todo_row, left - roi->x, right - roi->x, false);

                    if (holes) {
                        uint32_t *member_row = IMAGE_COMPUTE_BINARY_PIXEL_ROW_PTR(&member, y - roi->y);
                        blob_bits_put(member_row, left - roi->x, right - roi->x, true);
                    }

                    int64_t sum = sum_m_to_n(left, right);
                    int64_t sum_2 = sum_2_m_to_n(left, right);
                    int64_t sum_3 = sum_3_m_to_n(left, right);
                    int cnt = right - left + 1;

                    x_min = IM_MIN(x_min, left);
                    x_max = IM_MAX(x_max, right);
                    y_min = IM_MIN(y_min, y);
                    y_max = IM_MAX(y_max, y);
                    row_left[y - roi->y] = IM_MIN(row_left[y - roi->y], left);
                    row_right[y - roi->y] = IM_MAX(row_right[y - roi->y], right);

                    blob_pixels += cnt;
                    m10 += sum;
                    m01 += y * cnt;
                    m20 += sum_2;
                    m11 += y * sum;
                    m02 += (int64_t) y * y * cnt;
                    m30 += sum_3;
                    m21 += y * sum_2;
                    m12 += (int64_t) y * y * sum;
                    m03 += (int64_t) y * y * y * cnt;

                    if (y_hist_bins) {
                        y_hist_bins[y] += cnt;
                    }
                    if (x_hist_bins) {
                        for (int i = left; i <= right; i++) {
                            x_hist_bins[i] += 1;
                        }
                    }

                    // With 8-connectivity, the pixels diagonal to the line's ends are next to it too.
                    int top_left = (connectivity == 8) ? IM_MAX(left - 1, roi->x) : left;
                    int bot_left = top_left;
                    bool break_out = false;
                    for (;;) {
                        if (lifo_is_not_full(&lifo) || lifo_resize(&lifo, lifo.size * 2, UMA_DTCM | UMA_MAYBE)) {
                            bool recurse = false;

                            // Look for more of the blob above and then below the line.
                            for (int dy = -1; dy <= 1; dy += 2) {
                                int ny = y + dy;
                                int *from = (dy < 0) ? &top_left : &bot_left;

                                if ((ny < roi->y) || (ny > (roi->y + roi->h - 1))) {
                                    continue;
                                }

                                int near_right = (connectivity == 8) ? IM_MIN(right + 1, roi->x + roi->w - 1) : right;
                                int i = blob_bits_find(blob_bits_row(&m.todo, ny - roi->y), *from - roi->x,
                                                       near_right - roi->x);

                                if (i >= 0) {
                                    i += roi->x;
                                    xylr_t context;
                                    context.x = x;
                                    context.y = y;
                                    context.l = left;
                                    context.r = right;
                                    context.t_l = top_left;
                                    context.b_l = bot_left;
                                    *((dy < 0) ? &context.t_l : &context.b_l) = i + 1; // Don't test it again.
                                    lifo_enqueue(&lifo, &context);
                                    x = i;
                                    y = ny;
                                    recurse = true;
                                }

                                if (recurse) {
                                    break;
                                }
                            }

                            if (recurse) {
                                break;
                            }
                        } else {
                            blob_split = true;
                        }

                        if (!lifo_size(&lifo)) {
                            break_out = true;
                            break;
                        }

                        xylr_t context;
                        lifo_dequeue(&lifo, &context);
                        x = context.x;
                        y = context.y;
                        left = context.l;
                        right = context.r;
                        top_left = context.t_l;
                        bot_left = context.b_l;
                    }

                    if (break_out) {
                        break;
                    }
                }

                // Contours and holes need memory after the fill, so give back what its stack grew into.
                if (contours && (lifo.size > BLOB_STACK_SIZE)) {
                    lifo_resize(&lifo, BLOB_STACK_SIZE, UMA_DTCM | UMA_MAYBE);
                }

                rectangle_t rect;
                rect.x = x_min;
                rect.y = y_min;
                rect.w = x_max - x_min + 1;
                rect.h = y_max - y_min + 1;

                // The blob's top-left pixel, where its contour starts.
                int start_x = row_left[y_min - roi->y];

                // Part of a split blob may have more of the blob to its left, so the contour starts at
                // the end of the run instead, and its holes can't be told apart from the rest of it.
                while (blob_split && blob_trace_test(&m, start_x - 1, y_min)) {
                    start_x--;
                }

                // The ends of the rows, in order, which also resets them for the next blob.
                int hull_n = 0;
                for (int i = y_min - roi->y; i <= (y_max - roi->y); i++) {
                    point_init(&hull_points[hull_n++], row_left[i], i + roi->y);
                    if (row_right[i] != row_left[i]) {
                        point_init(&hull_points[hull_n++], row_right[i], i + roi->y);
                    }
                    row_left[i] = INT16_MAX;
                    row_right[i] = INT16_MIN;
                }

                if (((rect.w * rect.h) >= area_threshold) && (blob_pixels >= pixels_threshold)) {

                    find_blobs_list_lnk_data_t lnk_blob;
                    memcpy(&lnk_blob.rect, &rect, sizeof(rectangle_t));
                    lnk_blob.hull_count = blob_hull(hull_points, hull_n, hull);
                    lnk_blob.hull = uma_malloc(lnk_blob.hull_count * sizeof(point_t), 0);
                    memcpy(lnk_blob.hull, hull, lnk_blob.hull_count * sizeof(point_t));
                    lnk_blob.contours_count = 0;
                    lnk_blob.contours = NULL;

                    // The perimeter is the length of the outer contour, which is kept if asked for.
                    if (contours) {
                        lnk_blob.contours = uma_malloc(sizeof(find_blobs_contour_t *), 0);
                        lnk_blob.contours[0] = blob_trace(&m, &codes, connectivity, start_x, y_min, 4);
                        lnk_blob.contours_count = 1;
                        lnk_blob.perimeter = imlib_find_blobs_contour_arc_length(lnk_blob.contours[0]);
                    } else {
                        blob_length_t length;
                        blob_walk(&m, NULL, connectivity, start_x, y_min, 4, &length);
                        lnk_blob.perimeter = blob_length(&length);
                    }

                    if (holes && !blob_split) {
                        blob_find_holes(&m, &holes_ctx, &codes, connectivity, &lnk_blob);
                    }

                    for (int i = 0; (approx > 0) && (i < lnk_blob.contours_count); i++) {
                        lnk_blob.contours[i] = blob_approx(lnk_blob.contours[i], &approx_points, approx);
                    }
                    lnk_blob.pixels = blob_pixels;
                    lnk_blob.code = 1 << code;
                    lnk_blob.count = 1;
                    lnk_blob.m10 = m10;
                    lnk_blob.m01 = m01;
                    lnk_blob.m20 = m20;
                    lnk_blob.m11 = m11;
                    lnk_blob.m02 = m02;
                    lnk_blob.m30 = m30;
                    lnk_blob.m21 = m21;
                    lnk_blob.m12 = m12;
                    lnk_blob.m03 = m03;
                    lnk_blob.first_pixels = blob_pixels;
                    lnk_blob.last_pixels = blob_pixels;
                    lnk_blob.first_m10 = m10;
                    lnk_blob.last_m10 = m10;
                    lnk_blob.first_m01 = m01;
                    lnk_blob.last_m01 = m01;
                    blob_update(&lnk_blob);
                    lnk_blob.x_hist_bins = NULL;
                    lnk_blob.y_hist_bins = NULL;
                    lnk_blob.x_hist = NULL;
                    lnk_blob.y_hist = NULL;
                    lnk_blob.x_hist_bins_count = 0;
                    lnk_blob.y_hist_bins_count = 0;

                    // Merging needs the count of each column and row to bin the merged blob exactly.
                    if (x_hist_bins) {
                        blob_bin(x_hist_bins + rect.x, rect.w, x_hist_bins_max,
                                 &lnk_blob.x_hist_bins, &lnk_blob.x_hist_bins_count);
                        if (merge) {
                            lnk_blob.x_hist = uma_malloc(rect.w * sizeof(uint16_t), 0);
                            memcpy(lnk_blob.x_hist, x_hist_bins + rect.x, rect.w * sizeof(uint16_t));
                        }
                    }

                    if (y_hist_bins) {
                        blob_bin(y_hist_bins + rect.y, rect.h, y_hist_bins_max,
                                 &lnk_blob.y_hist_bins, &lnk_blob.y_hist_bins_count);
                        if (merge) {
                            lnk_blob.y_hist = uma_malloc(rect.h * sizeof(uint16_t), 0);
                            memcpy(lnk_blob.y_hist, y_hist_bins + rect.y, rect.h * sizeof(uint16_t));
                        }
                    }

                    bool add_to_list = threshold_cb_arg == NULL;
                    if (!add_to_list) {
                        add_to_list = threshold_cb(threshold_cb_arg, &lnk_blob);
                    }

                    if (add_to_list) {
                        list_push_back(out, &lnk_blob);
                    } else {
                        imlib_find_blobs_free(&lnk_blob);
                    }
                }

                if (holes) {
                    for (int i = y_min; i <= y_max; i++) {
                        uint32_t *member_row = IMAGE_COMPUTE_BINARY_PIXEL_ROW_PTR(&member, i - roi->y);
                        blob_bits_put(member_row, x_min - roi->x, x_max - roi->x, false);
                    }
                }

                x = old_x;
                y = old_y;
            }
        }
    }

    lifo_free(&lifo);
    uma_free(y_hist_bins);
    uma_free(x_hist_bins);
    if (codes.data) {
        uma_free(codes.data);
    }
    if (approx_points.data) {
        uma_free(approx_points.data);
    }
    if (holes_ctx.stack.data) {
        uma_free(holes_ctx.stack.data);
    }
    if (member.data) {
        uma_free(member.data);
    }
    uma_free(hull_points);
    uma_free(row_left);
    if (m.claimed.data) {
        uma_free(m.claimed.data);
    }
    if (!in_place) {
        uma_free(m.fg.data);
    }
    uma_free(m.todo.data);
    uma_free(t);

    if (merge) {
        for (;;) {
            bool merge_occured = false;

            list_t out_temp;
            list_init(&out_temp, sizeof(find_blobs_list_lnk_data_t));

            while (list_size(out)) {
                find_blobs_list_lnk_data_t lnk_blob;
                list_pop_front(out, &lnk_blob);

                for (size_t k = 0, l = list_size(out); k < l; k++) {
                    find_blobs_list_lnk_data_t tmp_blob;
                    list_pop_front(out, &tmp_blob);

                    // The rectangles, with the margin and a pixel for touching around one, rule out
                    // most blobs before their hulls are compared.
                    int grow = margin + 1;
                    rectangle_t temp;
                    temp.x = __SSAT(tmp_blob.rect.x - grow, 16);
                    temp.y = __SSAT(tmp_blob.rect.y - grow, 16);
                    temp.w = __USAT(tmp_blob.rect.w + (grow * 2), 15);
                    temp.h = __USAT(tmp_blob.rect.h + (grow * 2), 15);

                    if (rectangle_overlap(&(lnk_blob.rect), &temp)
                        && blob_near(&lnk_blob, &tmp_blob, margin)
                        && ((merge_cb_arg == NULL) || merge_cb(merge_cb_arg, &lnk_blob, &tmp_blob))) {
                        // Merge hulls and contours...
                        blob_merge_hulls(&lnk_blob, &tmp_blob);
                        blob_merge_contours(&lnk_blob, &tmp_blob);
                        // Merge rects...
                        rectangle_t rect = lnk_blob.rect;
                        rectangle_united(&(lnk_blob.rect), &(tmp_blob.rect));
                        if (lnk_blob.x_hist) {
                            blob_merge_hist(&lnk_blob.x_hist, rect.x, rect.w, &tmp_blob.x_hist, tmp_blob.rect.x,
                                            tmp_blob.rect.w, lnk_blob.rect.x, lnk_blob.rect.w);
                            blob_bin(lnk_blob.x_hist, lnk_blob.rect.w, x_hist_bins_max,
                                     &lnk_blob.x_hist_bins, &lnk_blob.x_hist_bins_count);
                        }
                        if (lnk_blob.y_hist) {
                            blob_merge_hist(&lnk_blob.y_hist, rect.y, rect.h, &tmp_blob.y_hist, tmp_blob.rect.y,
                                            tmp_blob.rect.h, lnk_blob.rect.y, lnk_blob.rect.h);
                            blob_bin(lnk_blob.y_hist, lnk_blob.rect.h, y_hist_bins_max,
                                     &lnk_blob.y_hist_bins, &lnk_blob.y_hist_bins_count);
                        }
                        // Merge counters...
                        lnk_blob.pixels += tmp_blob.pixels; // won't overflow
                        lnk_blob.perimeter += tmp_blob.perimeter; // won't overflow
                        blob_merge_code(&lnk_blob, &tmp_blob);
                        lnk_blob.code |= tmp_blob.code; // won't overflow
                        lnk_blob.count += tmp_blob.count; // won't overflow
                        // Merge moments...
                        lnk_blob.m10 += tmp_blob.m10;
                        lnk_blob.m01 += tmp_blob.m01;
                        lnk_blob.m20 += tmp_blob.m20;
                        lnk_blob.m11 += tmp_blob.m11;
                        lnk_blob.m02 += tmp_blob.m02;
                        lnk_blob.m30 += tmp_blob.m30;
                        lnk_blob.m21 += tmp_blob.m21;
                        lnk_blob.m12 += tmp_blob.m12;
                        lnk_blob.m03 += tmp_blob.m03;
                        blob_update(&lnk_blob);
                        imlib_find_blobs_free(&tmp_blob);
                        merge_occured = true;
                    } else {
                        list_push_back(out, &tmp_blob);
                    }
                }

                list_push_back(&out_temp, &lnk_blob);
            }

            list_copy(out, &out_temp);

            if (!merge_occured) {
                break;
            }
        }

        // The counts of each column and row were only needed for merging.
        for (size_t i = 0, n = list_size(out); i < n; i++) {
            find_blobs_list_lnk_data_t lnk_blob;
            list_pop_front(out, &lnk_blob);
            if (lnk_blob.x_hist) {
                uma_free(lnk_blob.x_hist);
                lnk_blob.x_hist = NULL;
            }
            if (lnk_blob.y_hist) {
                uma_free(lnk_blob.y_hist);
                lnk_blob.y_hist = NULL;
            }
            list_push_back(out, &lnk_blob);
        }
    }
}

void imlib_flood_fill_int(image_t *out, image_t *img, int x, int y,
                          int seed_threshold, int floating_threshold,
                          flood_fill_call_back_t cb, void *data) {
    lifo_t lifo;
    size_t lifo_len;
    lifo_alloc_all(&lifo, &lifo_len, sizeof(xylr_t));

    switch (img->pixfmt) {
        case PIXFORMAT_BINARY: {
            for (int seed_pixel = IMAGE_GET_BINARY_PIXEL(img, x, y);;) {
                int left = x, right = x;
                uint32_t *row     = IMAGE_COMPUTE_BINARY_PIXEL_ROW_PTR(img, y);
                uint32_t *out_row = IMAGE_COMPUTE_BINARY_PIXEL_ROW_PTR(out, y);

                while ((left > 0)
                       && (!IMAGE_GET_BINARY_PIXEL_FAST(out_row, left - 1))
                       && COLOR_BOUND_BINARY(IMAGE_GET_BINARY_PIXEL_FAST(row, left - 1), seed_pixel, seed_threshold)
                       && COLOR_BOUND_BINARY(IMAGE_GET_BINARY_PIXEL_FAST(row, left - 1),
                                             IMAGE_GET_BINARY_PIXEL_FAST(row, left), floating_threshold)) {
                    left--;
                }

                while ((right < (img->w - 1))
                       && (!IMAGE_GET_BINARY_PIXEL_FAST(out_row, right + 1))
                       && COLOR_BOUND_BINARY(IMAGE_GET_BINARY_PIXEL_FAST(row, right + 1), seed_pixel, seed_threshold)
                       && COLOR_BOUND_BINARY(IMAGE_GET_BINARY_PIXEL_FAST(row, right + 1),
                                             IMAGE_GET_BINARY_PIXEL_FAST(row, right), floating_threshold)) {
                    right++;
                }

                for (int i = left; i <= right; i++) {
                    IMAGE_SET_BINARY_PIXEL_FAST(out_row, i);
                }

                int top_left = left;
                int bot_left = left;
                bool break_out = false;
                for (;;) {
                    if (lifo_size(&lifo) < lifo_len) {
                        uint32_t *old_row = IMAGE_COMPUTE_BINARY_PIXEL_ROW_PTR(img, y);

                        if (y > 0) {
                            row = IMAGE_COMPUTE_BINARY_PIXEL_ROW_PTR(img, y - 1);
                            out_row = IMAGE_COMPUTE_BINARY_PIXEL_ROW_PTR(out, y - 1);

                            bool recurse = false;
                            for (int i = top_left; i <= right; i++) {
                                if ((!IMAGE_GET_BINARY_PIXEL_FAST(out_row, i))
                                    && COLOR_BOUND_BINARY(IMAGE_GET_BINARY_PIXEL_FAST(row, i), seed_pixel, seed_threshold)
                                    && COLOR_BOUND_BINARY(IMAGE_GET_BINARY_PIXEL_FAST(row, i),
                                                          IMAGE_GET_BINARY_PIXEL_FAST(old_row, i), floating_threshold)) {
                                    xylr_t context;
                                    context.x = x;
                                    context.y = y;
                                    context.l = left;
                                    context.r = right;
                                    context.t_l = i + 1; // Don't test the same pixel again...
                                    context.b_l = bot_left;
                                    lifo_enqueue(&lifo, &context);
                                    x = i;
                                    y = y - 1;
                                    recurse = true;
                                    break;
                                }
                            }
                            if (recurse) {
                                break;
                            }
                        }

                        if (y < (img->h - 1)) {
                            row = IMAGE_COMPUTE_BINARY_PIXEL_ROW_PTR(img, y + 1);
                            out_row = IMAGE_COMPUTE_BINARY_PIXEL_ROW_PTR(out, y + 1);

                            bool recurse = false;
                            for (int i = bot_left; i <= right; i++) {
                                if ((!IMAGE_GET_BINARY_PIXEL_FAST(out_row, i))
                                    && COLOR_BOUND_BINARY(IMAGE_GET_BINARY_PIXEL_FAST(row, i), seed_pixel, seed_threshold)
                                    && COLOR_BOUND_BINARY(IMAGE_GET_BINARY_PIXEL_FAST(row, i),
                                                          IMAGE_GET_BINARY_PIXEL_FAST(old_row, i), floating_threshold)) {
                                    xylr_t context;
                                    context.x = x;
                                    context.y = y;
                                    context.l = left;
                                    context.r = right;
                                    context.t_l = top_left;
                                    context.b_l = i + 1; // Don't test the same pixel again...
                                    lifo_enqueue(&lifo, &context);
                                    x = i;
                                    y = y + 1;
                                    recurse = true;
                                    break;
                                }
                            }
                            if (recurse) {
                                break;
                            }
                        }
                    }

                    if (cb) {
                        cb(img, y, left, right, data);
                    }

                    if (!lifo_size(&lifo)) {
                        break_out = true;
                        break;
                    }

                    xylr_t context;
                    lifo_dequeue(&lifo, &context);
                    x = context.x;
                    y = context.y;
                    left = context.l;
                    right = context.r;
                    top_left = context.t_l;
                    bot_left = context.b_l;
                }

                if (break_out) {
                    break;
                }
            }
            break;
        }
        case PIXFORMAT_GRAYSCALE: {
            for (int seed_pixel = IMAGE_GET_GRAYSCALE_PIXEL(img, x, y);;) {
                int left = x, right = x;
                uint8_t *row = IMAGE_COMPUTE_GRAYSCALE_PIXEL_ROW_PTR(img, y);
                uint32_t *out_row = IMAGE_COMPUTE_BINARY_PIXEL_ROW_PTR(out, y);

                while ((left > 0)
                       && (!IMAGE_GET_BINARY_PIXEL_FAST(out_row, left - 1))
                       && COLOR_BOUND_GRAYSCALE(IMAGE_GET_GRAYSCALE_PIXEL_FAST(row, left - 1), seed_pixel, seed_threshold)
                       && COLOR_BOUND_GRAYSCALE(IMAGE_GET_GRAYSCALE_PIXEL_FAST(row, left - 1),
                                                IMAGE_GET_GRAYSCALE_PIXEL_FAST(row, left), floating_threshold)) {
                    left--;
                }

                while ((right < (img->w - 1))
                       && (!IMAGE_GET_BINARY_PIXEL_FAST(out_row, right + 1))
                       && COLOR_BOUND_GRAYSCALE(IMAGE_GET_GRAYSCALE_PIXEL_FAST(row, right + 1), seed_pixel, seed_threshold)
                       && COLOR_BOUND_GRAYSCALE(IMAGE_GET_GRAYSCALE_PIXEL_FAST(row, right + 1),
                                                IMAGE_GET_GRAYSCALE_PIXEL_FAST(row, right), floating_threshold)) {
                    right++;
                }

                for (int i = left; i <= right; i++) {
                    IMAGE_SET_BINARY_PIXEL_FAST(out_row, i);
                }

                int top_left = left;
                int bot_left = left;
                bool break_out = false;
                for (;;) {
                    if (lifo_size(&lifo) < lifo_len) {
                        uint8_t *old_row = IMAGE_COMPUTE_GRAYSCALE_PIXEL_ROW_PTR(img, y);

                        if (y > 0) {
                            row = IMAGE_COMPUTE_GRAYSCALE_PIXEL_ROW_PTR(img, y - 1);
                            out_row = IMAGE_COMPUTE_BINARY_PIXEL_ROW_PTR(out, y - 1);

                            bool recurse = false;
                            for (int i = top_left; i <= right; i++) {
                                if ((!IMAGE_GET_BINARY_PIXEL_FAST(out_row, i))
                                    && COLOR_BOUND_GRAYSCALE(IMAGE_GET_GRAYSCALE_PIXEL_FAST(row, i), seed_pixel, seed_threshold)
                                    && COLOR_BOUND_GRAYSCALE(IMAGE_GET_GRAYSCALE_PIXEL_FAST(row, i),
                                                             IMAGE_GET_GRAYSCALE_PIXEL_FAST(old_row, i), floating_threshold)) {
                                    xylr_t context;
                                    context.x = x;
                                    context.y = y;
                                    context.l = left;
                                    context.r = right;
                                    context.t_l = i + 1; // Don't test the same pixel again...
                                    context.b_l = bot_left;
                                    lifo_enqueue(&lifo, &context);
                                    x = i;
                                    y = y - 1;
                                    recurse = true;
                                    break;
                                }
                            }
                            if (recurse) {
                                break;
                            }
                        }

                        if (y < (img->h - 1)) {
                            row = IMAGE_COMPUTE_GRAYSCALE_PIXEL_ROW_PTR(img, y + 1);
                            out_row = IMAGE_COMPUTE_BINARY_PIXEL_ROW_PTR(out, y + 1);

                            bool recurse = false;
                            for (int i = bot_left; i <= right; i++) {
                                if ((!IMAGE_GET_BINARY_PIXEL_FAST(out_row, i))
                                    && COLOR_BOUND_GRAYSCALE(IMAGE_GET_GRAYSCALE_PIXEL_FAST(row, i), seed_pixel, seed_threshold)
                                    && COLOR_BOUND_GRAYSCALE(IMAGE_GET_GRAYSCALE_PIXEL_FAST(row, i),
                                                             IMAGE_GET_GRAYSCALE_PIXEL_FAST(old_row, i), floating_threshold)) {
                                    xylr_t context;
                                    context.x = x;
                                    context.y = y;
                                    context.l = left;
                                    context.r = right;
                                    context.t_l = top_left;
                                    context.b_l = i + 1; // Don't test the same pixel again...
                                    lifo_enqueue(&lifo, &context);
                                    x = i;
                                    y = y + 1;
                                    recurse = true;
                                    break;
                                }
                            }
                            if (recurse) {
                                break;
                            }
                        }
                    }

                    if (cb) {
                        cb(img, y, left, right, data);
                    }

                    if (!lifo_size(&lifo)) {
                        break_out = true;
                        break;
                    }

                    xylr_t context;
                    lifo_dequeue(&lifo, &context);
                    x = context.x;
                    y = context.y;
                    left = context.l;
                    right = context.r;
                    top_left = context.t_l;
                    bot_left = context.b_l;
                }

                if (break_out) {
                    break;
                }
            }
            break;
        }
        case PIXFORMAT_RGB565: {
            for (int seed_pixel = IMAGE_GET_RGB565_PIXEL(img, x, y);;) {
                int left = x, right = x;
                uint16_t *row     = IMAGE_COMPUTE_RGB565_PIXEL_ROW_PTR(img, y);
                uint32_t *out_row = IMAGE_COMPUTE_BINARY_PIXEL_ROW_PTR(out, y);

                while ((left > 0)
                       && (!IMAGE_GET_BINARY_PIXEL_FAST(out_row, left - 1))
                       && COLOR_BOUND_RGB565(IMAGE_GET_RGB565_PIXEL_FAST(row, left - 1), seed_pixel, seed_threshold)
                       && COLOR_BOUND_RGB565(IMAGE_GET_RGB565_PIXEL_FAST(row, left - 1),
                                             IMAGE_GET_RGB565_PIXEL_FAST(row, left), floating_threshold)) {
                    left--;
                }

                while ((right < (img->w - 1))
                       && (!IMAGE_GET_BINARY_PIXEL_FAST(out_row, right + 1))
                       && COLOR_BOUND_RGB565(IMAGE_GET_RGB565_PIXEL_FAST(row, right + 1), seed_pixel, seed_threshold)
                       && COLOR_BOUND_RGB565(IMAGE_GET_RGB565_PIXEL_FAST(row, right + 1),
                                             IMAGE_GET_RGB565_PIXEL_FAST(row, right), floating_threshold)) {
                    right++;
                }

                for (int i = left; i <= right; i++) {
                    IMAGE_SET_BINARY_PIXEL_FAST(out_row, i);
                }

                int top_left = left;
                int bot_left = left;
                bool break_out = false;
                for (;;) {
                    if (lifo_size(&lifo) < lifo_len) {
                        uint16_t *old_row = IMAGE_COMPUTE_RGB565_PIXEL_ROW_PTR(img, y);

                        if (y > 0) {
                            row = IMAGE_COMPUTE_RGB565_PIXEL_ROW_PTR(img, y - 1);
                            out_row = IMAGE_COMPUTE_BINARY_PIXEL_ROW_PTR(out, y - 1);

                            bool recurse = false;
                            for (int i = top_left; i <= right; i++) {
                                if ((!IMAGE_GET_BINARY_PIXEL_FAST(out_row, i))
                                    && COLOR_BOUND_RGB565(IMAGE_GET_RGB565_PIXEL_FAST(row, i), seed_pixel, seed_threshold)
                                    && COLOR_BOUND_RGB565(IMAGE_GET_RGB565_PIXEL_FAST(row, i),
                                                          IMAGE_GET_RGB565_PIXEL_FAST(old_row, i), floating_threshold)) {
                                    xylr_t context;
                                    context.x = x;
                                    context.y = y;
                                    context.l = left;
                                    context.r = right;
                                    context.t_l = i + 1; // Don't test the same pixel again...
                                    context.b_l = bot_left;
                                    lifo_enqueue(&lifo, &context);
                                    x = i;
                                    y = y - 1;
                                    recurse = true;
                                    break;
                                }
                            }
                            if (recurse) {
                                break;
                            }
                        }

                        if (y < (img->h - 1)) {
                            row = IMAGE_COMPUTE_RGB565_PIXEL_ROW_PTR(img, y + 1);
                            out_row = IMAGE_COMPUTE_BINARY_PIXEL_ROW_PTR(out, y + 1);

                            bool recurse = false;
                            for (int i = bot_left; i <= right; i++) {
                                if ((!IMAGE_GET_BINARY_PIXEL_FAST(out_row, i))
                                    && COLOR_BOUND_RGB565(IMAGE_GET_RGB565_PIXEL_FAST(row, i), seed_pixel, seed_threshold)
                                    && COLOR_BOUND_RGB565(IMAGE_GET_RGB565_PIXEL_FAST(row, i),
                                                          IMAGE_GET_RGB565_PIXEL_FAST(old_row, i), floating_threshold)) {
                                    xylr_t context;
                                    context.x = x;
                                    context.y = y;
                                    context.l = left;
                                    context.r = right;
                                    context.t_l = top_left;
                                    context.b_l = i + 1; // Don't test the same pixel again...
                                    lifo_enqueue(&lifo, &context);
                                    x = i;
                                    y = y + 1;
                                    recurse = true;
                                    break;
                                }
                            }
                            if (recurse) {
                                break;
                            }
                        }
                    }

                    if (cb) {
                        cb(img, y, left, right, data);
                    }

                    if (!lifo_size(&lifo)) {
                        break_out = true;
                        break;
                    }

                    xylr_t context;
                    lifo_dequeue(&lifo, &context);
                    x = context.x;
                    y = context.y;
                    left = context.l;
                    right = context.r;
                    top_left = context.t_l;
                    bot_left = context.b_l;
                }

                if (break_out) {
                    break;
                }
            }
            break;
        }
        default: {
            break;
        }
    }

    lifo_free(&lifo);
}
