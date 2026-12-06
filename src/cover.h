// SPDX-License-Identifier: GPL-2.0-or-later
#ifndef Q2_BOY_COVER_H
#define Q2_BOY_COVER_H

#include <stdbool.h>
#include <stdint.h>

enum CartridgeSystem { SYSTEM_GB, SYSTEM_GBC, SYSTEM_GBA, SYSTEM_NES, SYSTEM_SNES, SYSTEM_COUNT };
#define COVER_SIZE 160
#define COVER_DRAG_PIXELS 90
#define COVER_REACH 3.5f

void cover_clear(void);
/* A game is starting: the covers held go, their memory back to the system. */
void cover_release(void);
void cover_cache_open(const char *data_dir);
void cover_cache_clear(void);
void cover_prefetch(const char *directory, const char *fallback, const char *name,
                    enum CartridgeSystem system);
void cover_draw(uint32_t *canvas, const char *directory, const char *fallback, const char *name,
                enum CartridgeSystem system, float distance, int offset_y);
bool cover_hit(const char *directory, const char *fallback, const char *name, enum CartridgeSystem system,
               float distance, int x, int y);
bool cover_badge_position(const char *directory, const char *fallback, const char *name,
                          enum CartridgeSystem system, float distance, int size, int *x, int *y);

/* What Cover Flow shows for a game: given its artwork as read (has_art false: none, the pixels a
 * plain cartridge), fill out (COVER_SIZE square at most) and its size; a size of 0 shows the
 * artwork as it is. Setting it clears the covers held. slot.c shows each game as its cartridge. */
typedef void (*CoverDresser)(enum CartridgeSystem system, const uint32_t *art, unsigned width,
                             unsigned height, bool has_art, const char *name, uint32_t *out,
                             unsigned *out_width, unsigned *out_height);
void cover_set_dresser(CoverDresser fn);
/* The artwork as read, undressed; false when the game has none (pixels a plain cartridge). */
bool cover_image(const char *directory, const char *fallback, const char *name, enum CartridgeSystem system,
                 const uint32_t **pixels, unsigned *width, unsigned *height);
/* Where Cover Flow draws the selected cover (distance 0), as shown, in the 375x320 view. */
void cover_centre_rect(const char *directory, const char *fallback, const char *name,
                       enum CartridgeSystem system, int *x, int *y, int *width, int *height);

#endif
