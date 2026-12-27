/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Ethan Alexander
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
 * OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
 * SOFTWARE.
 */

#include "tray_glyph.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

/* below this, a pixel isn't part of the symbol (for cropping) */
#define GLYPH_CROP_ALPHA 16
/* margin around the symbol, relative to its size */
#define GLYPH_MARGIN 0.04

static double luminance(const uint8_t *px) {
  return 0.2126 * px[1] + 0.7152 * px[2] + 0.0722 * px[3];
}

bool wp_tray_glyph_from_icon(const uint8_t *argb, int width, int height,
                             wp_tray_glyph_t *out) {
  memset(out, 0, sizeof(*out));
  if (!argb || width < 32 || height < 32) {
    return false;
  }
  size_t count = (size_t)width * (size_t)height;

  /* background: the most common opaque color (4 bits per channel) */
  static unsigned buckets[4096];
  memset(buckets, 0, sizeof(buckets));
  for (size_t i = 0; i < count; i++) {
    const uint8_t *px = argb + i * 4;
    if (px[0] > 250) {
      buckets[(px[1] >> 4) << 8 | (px[2] >> 4) << 4 | (px[3] >> 4)]++;
    }
  }
  unsigned best = 0;
  for (unsigned i = 1; i < 4096; i++) {
    if (buckets[i] > buckets[best]) {
      best = i;
    }
  }
  if (buckets[best] < count / 10) {
    return false; /* no background to cut the symbol from */
  }
  uint8_t bg[4] = {255, (uint8_t)((best >> 8) * 17),
                   (uint8_t)(((best >> 4) & 15) * 17),
                   (uint8_t)((best & 15) * 17)};
  double bg_lum = luminance(bg);

  /* coverage: how far a pixel's brightness is from the background */
  uint8_t *mask = malloc(count);
  if (!mask) {
    return false;
  }
  int min_x = width, min_y = height, max_x = -1, max_y = -1;
  size_t covered = 0;
  for (int y = 0; y < height; y++) {
    for (int x = 0; x < width; x++) {
      const uint8_t *px = argb + ((size_t)y * width + x) * 4;
      double m = (fabs(luminance(px) - bg_lum) - 20.0) / 80.0;
      m = m < 0 ? 0 : m > 1 ? 1 : m;
      uint8_t a = (uint8_t)lround(m * px[0]);
      mask[(size_t)y * width + x] = a;
      if (a >= GLYPH_CROP_ALPHA) {
        covered++;
        min_x = x < min_x ? x : min_x;
        max_x = x > max_x ? x : max_x;
        min_y = y < min_y ? y : min_y;
        max_y = y > max_y ? y : max_y;
      }
    }
  }
  if (covered < count / 50 || covered > count * 3 / 5) {
    free(mask);
    return false;
  }

  /* square crop around the symbol */
  int box_w = max_x - min_x + 1;
  int box_h = max_y - min_y + 1;
  int side = box_w > box_h ? box_w : box_h;
  side += 2 * (int)lround(side * GLYPH_MARGIN);
  int x0 = min_x + box_w / 2 - side / 2;
  int y0 = min_y + box_h / 2 - side / 2;

  out->alpha = calloc((size_t)side * side, 1);
  if (!out->alpha) {
    free(mask);
    return false;
  }
  out->size = side;
  for (int y = 0; y < side; y++) {
    int sy = y0 + y;
    if (sy < 0 || sy >= height) {
      continue;
    }
    for (int x = 0; x < side; x++) {
      int sx = x0 + x;
      if (sx >= 0 && sx < width) {
        out->alpha[(size_t)y * side + x] = mask[(size_t)sy * width + sx];
      }
    }
  }
  free(mask);
  return true;
}

void wp_tray_glyph_free(wp_tray_glyph_t *glyph) {
  free(glyph->alpha);
  glyph->alpha = NULL;
  glyph->size = 0;
}

void wp_tray_glyph_render(const wp_tray_glyph_t *glyph, int size, uint8_t r,
                          uint8_t g, uint8_t b, uint8_t *out) {
  /* area average: each output pixel covers scale x scale source pixels */
  double scale = (double)glyph->size / size;
  for (int y = 0; y < size; y++) {
    double sy0 = y * scale, sy1 = (y + 1) * scale;
    for (int x = 0; x < size; x++) {
      double sx0 = x * scale, sx1 = (x + 1) * scale;
      double sum = 0, area = 0;
      for (int sy = (int)sy0; sy < glyph->size && sy < sy1; sy++) {
        double wy = fmin(sy + 1, sy1) - fmax(sy, sy0);
        for (int sx = (int)sx0; sx < glyph->size && sx < sx1; sx++) {
          double w = wy * (fmin(sx + 1, sx1) - fmax(sx, sx0));
          sum += w * glyph->alpha[(size_t)sy * glyph->size + sx];
          area += w;
        }
      }
      uint8_t *px = out + ((size_t)y * size + x) * 4;
      px[0] = area > 0 ? (uint8_t)lround(sum / area) : 0;
      px[1] = r;
      px[2] = g;
      px[3] = b;
    }
  }
}
