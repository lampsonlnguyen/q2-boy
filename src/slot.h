// SPDX-License-Identifier: GPL-2.0-or-later
// Cartridges and the cartridge insert, after q2-n64's (and slot., slot-cfw.fyi): Cover Flow shows
// each game as its console's cartridge with its cover as the label, and picking one drops it
// into the console before the game starts. A console's scene is art/slot-<system>.q2s (made by
// tools/make-slot-scene.py from a render of it); a system without one keeps plain covers. NES and
// SNES games from Japan (a "(Japan)", "(J)" tag in the file name) go into the Famicom
// (slot-fc.q2s) and the Super Famicom (slot-sfc.q2s).
#ifndef Q2_BOY_SLOT_H
#define Q2_BOY_SLOT_H

#include <stdbool.h>
#include <stdint.h>

#include "cover.h"

typedef struct {
    /* text into target (WIDTH x HEIGHT); size 16, 20 or 24 */
    void (*text)(uint32_t *target, int x, int y, const char *s, uint32_t ink, int size);
    int (*text_width)(const char *s, int size);
    /* drain input: true when a press asks to skip */
    bool (*pump)(void);
} SlotHost;

/* Reads every system's scene it finds: data_dir/slot-<system>.q2s first (to try another), then
 * app_dir's. */
void slot_open(const char *app_dir, const char *data_dir, const SlotHost *host);
bool slot_ready(enum CartridgeSystem system);
/* A game of system is starting: let go of every other system's cartridge (its own, and the
 * Famicom's or Super Famicom's for NES and SNES, stay for the way back to Cover Flow). */
void slot_keep(enum CartridgeSystem system);
/* Cover Flow's dresser (cover_set_dresser): a game of a system with a scene as its cartridge. */
void slot_dress(enum CartridgeSystem system, const uint32_t *art, unsigned width, unsigned height,
                bool has_art, const char *name, uint32_t *out, unsigned *out_width, unsigned *out_height);
/* Plays the insert for a game (name: its file name) over what the screen shows now. from_cover:
 * Cover Flow shows it in the middle, dressed; its cartridge starts there. Leaves the last frame
 * (seated, light on, "Loading") on the screen. */
void slot_play(enum CartridgeSystem system, const char *directory, const char *fallback, const char *name,
               bool from_cover);

#endif
