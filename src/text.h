/* text.h - VEGAS's text generators, drawn on the console: the project's font names are looked up among the font files in
 * ux0:data/vegplayer/fonts, with fonts.txt there to replace one font by another */
#ifndef TEXT_H
#define TEXT_H

#include <stddef.h>
#include <stdint.h>
#include "veg.h"

#define FONT_DIR "ux0:data/vegplayer/fonts"
#define FONT_MAP FONT_DIR "/fonts.txt"

/* make the folder, with an example fonts.txt in it */
void text_fonts_setup(void);
/* read the folder (also `extra`, or NULL: the project's own fonts folder) and fonts.txt. Main thread */
void text_fonts_scan(const char *dir, const char *map, const char *extra);
void text_fonts_free(void);
/* what will be used for a font name: returns 1 the font itself, 2 a replacement, 0 the system font; out: a description */
int text_font_lookup(const char *name, int bold, int italic, char *out, size_t outsz);
/* one line about a text's fonts for the UI; returns 0 if any of them had to be replaced */
int text_describe(const VegText *t, char *out, size_t outsz);
/* draw the whole frame (w x h, straight alpha, R G B A bytes, `stride` bytes per line). Returns 0 on success */
int text_render(const VegText *t, uint8_t *rgba, int w, int h, int stride);

#endif
