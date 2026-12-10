// SPDX-FileCopyrightText: 2026 John Park for Adafruit Industries
//
// SPDX-License-Identifier: MIT

// The on-board scraper: box art, a screenshot, and what's known about each
// game (name, year, developer, publisher, genre, players), from libretro's
// free sources, no account needed:
//   - libretro-database: a file per system (rdb, a few MB, kept in
//     /retro_metro/scraper/) mapping each known ROM's CRC32 to its No-Intro
//     name and metadata;
//   - libretro-thumbnails: pictures named by that No-Intro name
//     (Named_Boxarts, Named_Snaps, Named_Titles), on GitHub.
// A game whose CRC isn't known is tried by its file name.
//
// It writes beside the ROMs, never touching gamelist.xml:
//   <system>/media/covers/<rom name>.png        box art
//   <system>/media/screenshots/<rom name>.png   in-game or title screen
//   <system>/media/scraped.xml                  the metadata, gamelist format
// which the catalog reads (it fills only what gamelist.xml leaves empty).
// Deleting media/ undoes it. Games already in scraped.xml with box art are
// skipped, and entries whose ROM is gone are dropped. Thumbnails that are
// symlinks on GitHub are followed.
//
// The work runs in small steps on the network worker (src/net/rm_net.cpp),
// between its other jobs. Board-agnostic.

#ifndef RM_SCRAPE_H
#define RM_SCRAPE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
  bool running;
  bool paused;
  char system[48];       // the one being done ("Nintendo Entertainment System")
  uint32_t done, total;  // games, in this system
  uint32_t found;        // games with art or metadata, in this system
  uint32_t systems_left; // after this one
  char game[96];         // the one being done, or what's happening
  char message[96];      // how the last run ended, or what went wrong
  bool update_waiting;   // finished, and the game lists haven't taken it in yet
  uint32_t seq;          // +1 on every change
} rm_scrape_status_t;

// The card's root ("/sdcard").
void rm_scrape_begin(const char *root);

// Whether there's a source for this system (by its id, "nes").
bool rm_scrape_supported(const char *system_id);

// ---- From the UI thread ----
// Builds a job: a system, then its games (paths relative to its folder).
// Ignored while one is running.
void rm_scrape_add_system(const char *system_id, const char *name, const char *dir);
void rm_scrape_add_game(const char *rel_path);
// Starts the job built; `redo` scrapes games already done again.
void rm_scrape_start(bool redo);
void rm_scrape_stop(void);
// A game is running: the scraper waits (the card and the network are the game's).
void rm_scrape_pause(bool paused);
void rm_scrape_get(rm_scrape_status_t *out);
// True once after a system has finished: time to rescan the games.
bool rm_scrape_take_finished(void);
// Screenshots from the title screen instead of in-game.
void rm_scrape_set_titles(bool titles);

// ---- On the worker ----
// One piece of work (a download, a ROM's CRC, ...). False if there's nothing to do.
bool rm_scrape_step(void);

#ifdef __cplusplus
}
#endif

#endif  // RM_SCRAPE_H
