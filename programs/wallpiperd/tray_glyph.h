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

#ifndef WP_TRAY_GLYPH_H
#define WP_TRAY_GLYPH_H

#include <stdbool.h>
#include <stdint.h>

/*
 * A monochrome tray glyph: coverage (0-255) of a square image. Wallpaper
 * Engine's own tray icon is 16 px only, so the glyph is taken from its
 * 256 px application icon (the same symbol, drawn on a disc) and rendered
 * at the sizes a tray host asks for, in the desktop's text color.
 */
typedef struct {
  int size;
  uint8_t *alpha;
} wp_tray_glyph_t;

/* argb: pixels as A,R,G,B bytes. The symbol is what stands out from the
 * icon's dominant (background) color. false if no clear symbol is found. */
bool wp_tray_glyph_from_icon(const uint8_t *argb, int width, int height,
                             wp_tray_glyph_t *out);
void wp_tray_glyph_free(wp_tray_glyph_t *glyph);

/* size x size pixels, as A,R,G,B bytes, into out (size * size * 4) */
void wp_tray_glyph_render(const wp_tray_glyph_t *glyph, int size, uint8_t r,
                          uint8_t g, uint8_t b, uint8_t *out);

#endif
