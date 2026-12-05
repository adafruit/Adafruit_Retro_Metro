// SPDX-FileCopyrightText: 2026 John Park for Adafruit Industries
//
// SPDX-License-Identifier: MIT

// The Retro_Metro launcher on a computer: the same src/launcher, src/catalog
// and src/rom code as the board, drawn by LVGL in a 1280x720 SDL window.
//
//   launcher_host <card root> [--settings <file>]
//       Interactive. Keyboard stands in for the gamepad:
//         arrows       D-pad
//         Enter / Z    A  (open, play)
//         Esc / X      B  (back)
//         Q / W        L / R  (page up / down; also Page Up / Page Down)
//         S / A        X / Y  (in games: the SNES pad's top row)
//         Space / M    Start (main menu)      Tab  Select
//         H / Home     Home (back to the systems view; in a game, the menu)
//       A gamepad works too (anything SDL knows: Xbox, PlayStation, Switch
//       Pro, 8BitDo, ...; plug in any time). Its buttons go through the same
//       path as a USB pad on the board: by position, then the Button layout
//       setting (src/input/rm_controls). Home/Guide goes back to the
//       systems view, and in a game opens the in-game menu.
//       Picking a game plays it if its system has a core (NES, Game Boy,
//       Game Boy Color, Master System, Game Gear, PC Engine:
//       src/machines/rm_machine.h); Select + Start opens the
//       in-game menu. Other systems load the ROM with the real loader and
//       report size, CRC and load time.
//       RM_FLAT_PANORAMA=1 in the environment draws a theme's panorama
//       flattened, as the board does.
//       Settings load from and save to <card>/retro_metro/settings.json,
//       as on the board, unless --settings names another file.
//
//   launcher_host <card root> --prepare
//       Converts, on this computer, everything the board would otherwise
//       convert on the card (slowly, or not at all for want of memory): box
//       art, each theme's flattened panorama, and every bezel the card's
//       sets supply for its systems and games. The cache names are the same
//       on both (launcher_art.cpp, source_key()), so the board just loads
//       them. Run it after adding games, art, themes or bezels.
//
//   launcher_host <card root> [--settings <file>] [--record out.mp4] --script "right,a,down,shot:out.png"
//       Headless (no window): runs the steps on a simulated clock and
//       writes PNG screenshots. Steps: up down left right a b l r start
//       select home, hold:<button>:<ms>, wait:<ms>, splash:<file.png> (first
//       steps only: the startup splash), shot:<file.png> (after
//       animations settle), snap:<file.png> (right now, mid-animation),
//       sleep:<ms> (real time, for the pretend Wi-Fi's scan and join).

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <chrono>
#include <mutex>
#include <string>
#include <thread>

#include "net/rm_net.h"
#include "net/rm_web.h"
#include "net/rm_scrape.h"
#include <vector>

#define SDL_MAIN_HANDLED
#include <SDL2/SDL.h>
#include "lvgl.h"
#include "miniz.h"

#include "catalog/rm_catalog.h"
#include "catalog/rm_catalog_job.h"
#include "launcher/launcher.h"
#include "launcher/launcher_art.h"
#include "rom/rm_rom_loader.h"
#include "settings/rm_settings.h"
#include "theme/rm_theme.h"
#include "video/rm_bezel.h"
#include "video/rm_fps_overlay.h"
#include "video/rm_video_scale.h"
#include "audio/rm_audio_ring.h"
#include "audio/rm_audio_tone.h"
#include "game/rm_game.h"
#include "game/rm_game_runner.h"
#include "launcher/rm_fonts.h"
#include "input/rm_controls.h"
#include "input/usb_gamepad_decode.h"
#include "machines/rm_machine.h"

#include <sys/stat.h>
#include <sys/statvfs.h>
#include <time.h>

#include <algorithm>
#include <unistd.h>

static std::string g_card;
static char **g_argv;

// ---- Platform callbacks (what the board's sketch will provide) -----------------

static bool game_action(const char *id);
static bool game_slot_info(char *out, size_t cap);

static bool on_action(const char *id, void *) {
  if (!strncmp(id, "game.", 5)) return game_action(id);
  if (!strcmp(id, "rescan") || !strcmp(id, "rescan.auto")) {  // .auto: after a web upload, no "done" box
    launcher_rescan_prepare();
    rm_theme_scan(g_card.c_str(), nullptr);
    rm_settings_set_choices("ui.theme", rm_theme_choices());
    size_t n = rm_catalog_scan(g_card.c_str(), [](const char *l) { printf("%s\n", l); });
    launcher_art_begin(g_card.c_str());  // new or replaced art (quick: a stat each for the rest)
    while (launcher_art_step()) {
    }
    launcher_reload();
    if (id[6]) return true;
    char msg[128];
    snprintf(msg, sizeof(msg), "Found %u systems with games.", (unsigned)n);
    launcher_message("Rescan done", msg);
    return true;
  }
  if (!strcmp(id, "sound.test")) {  // the chime, as on the board
    rm_audio_ring_set_volume(rm_audio_ring_volume_for_percent(rm_settings_get("sound.volume")));
    rm_audio_ring_restart();
    static int16_t buf[RM_AUDIO_RING_MAX_FRAME];
    uint32_t n;
    auto t0 = std::chrono::steady_clock::now();
    for (uint32_t f = 0; (n = rm_audio_test_tone_frame(f, RM_GAME_SAMPLE_RATE, buf, RM_AUDIO_RING_MAX_FRAME)); f++) {
      rm_audio_ring_push(buf, n);
      std::this_thread::sleep_until(t0 + std::chrono::microseconds((f + 1) * 1000000ull / 60));
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(80));
    rm_audio_ring_pause();
    return true;
  }
  if (!strcmp(id, "restart")) {
    rm_settings_save();
    execv(g_argv[0], g_argv);  // start over, like a reboot
    return false;
  }
  return false;  // the rest needs the board
}

static bool on_info(const char *id, char *out, size_t cap, void *) {
  if (!strcmp(id, "game.slot.info")) return game_slot_info(out, cap);
  if (!strcmp(id, "pad.1")) return snprintf(out, cap, "Keyboard"), true;
  if (!strncmp(id, "pad.", 4)) return snprintf(out, cap, "Not connected"), true;
  if (!strcmp(id, "version")) return snprintf(out, cap, "0.1.2 (computer preview)"), true;
  if (!strcmp(id, "hardware")) return snprintf(out, cap, "Computer preview"), true;
  if (!strcmp(id, "storage")) {
    struct statvfs v;
    if (statvfs(g_card.c_str(), &v) != 0) return false;
    double total = (double)v.f_blocks * v.f_frsize / 1e9, avail = (double)v.f_bavail * v.f_frsize / 1e9;
    snprintf(out, cap, "%.1f GB free of %.1f GB", avail, total);
    return true;
  }
  return false;
}

static void bezel_setting_changed(const char *key);

static void on_setting(const char *key, int value, void *) {
  printf("setting: %s = %d\n", key, value);
  bezel_setting_changed(key);
}

// ---- Game session: the platform side of src/game/rm_game ----------------------
//
// rm_game runs the game (pacing, hotkey, saves, the menu's actions); this
// shows its frames on a full-screen layer over the launcher (lv_layer_top),
// plays its audio through SDL (in --record runs, into the video), draws the
// in-game menu (launcher_game_menu) and the short notes.

// The game runs on a thread of its own (rm_game_runner; the board: a task
// on core 1) and presents into `back`; the UI thread copies the newest frame
// into `screen`, which LVGL draws. Headless runs tick the game inline
// instead, on the simulated clock, so scripts stay deterministic.
struct Session {
  bool on = false;  // a game is loaded (UI thread)
  lv_obj_t *layer = nullptr, *img = nullptr, *toast = nullptr;
  lv_image_dsc_t dsc{};
  std::vector<uint16_t> screen;  // RM_SCREEN_W x RM_SCREEN_H, what LVGL shows
  std::mutex lock;               // guards back and back_seq
  std::vector<uint16_t> back;    // the game thread's latest frame
  unsigned back_seq = 0, shown_seq = 0;
  uint16_t *bezel = nullptr;     // RM_SCREEN_W x RM_SCREEN_H, around the game; NULL: black
  std::string sys, rom;          // the game's, for choosing the bezel again
};
static Session g_s;
static bool g_wait_release;          // after quitting: ignore keys until all are up
static SDL_AudioDeviceID g_audio;    // window mode
static bool g_headless;
static std::vector<int16_t> g_rec_audio;  // --record: the whole run's audio

static uint32_t now_ms();

// The launcher's button bits are the cores' (rm_machine.h), so `held` goes straight to the game.
static_assert(LAUNCHER_UP == RM_BTN_UP && LAUNCHER_DOWN == RM_BTN_DOWN && LAUNCHER_LEFT == RM_BTN_LEFT &&
                  LAUNCHER_RIGHT == RM_BTN_RIGHT && LAUNCHER_A == RM_BTN_A && LAUNCHER_B == RM_BTN_B &&
                  LAUNCHER_START == RM_BTN_START && LAUNCHER_SELECT == RM_BTN_SELECT &&
                  LAUNCHER_X == RM_BTN_X && LAUNCHER_Y == RM_BTN_Y,
              "launcher and machine button bits differ");

static const rm_game_platform_t g_game_platform = {
  [](void *) { return now_ms(); },
  // Present, on the game thread: scale the core's frame into the back
  // buffer (on the board, the PPA does this, straight to the display).
  [](const uint16_t *frame, const rm_video_format_t *fmt, const rm_video_rect_t *rect, bool refit, void *) {
    std::lock_guard<std::mutex> l(g_s.lock);
    if (refit) {  // the borders: the bezel, or black
      if (g_s.bezel) std::copy(g_s.bezel, g_s.bezel + g_s.back.size(), g_s.back.begin());
      else std::fill(g_s.back.begin(), g_s.back.end(), 0);
    }
    rm_video_blit_rgb565(frame, fmt->w, g_s.back.data(), RM_SCREEN_W, rect);
    rm_fps_shown();
    if (rm_settings_get("game.show_fps")) {  // "Show frame rate": over the picture's top-left corner
      uint16_t w, h;
      if (const uint16_t *img = rm_fps_image(now_ms(), &w, &h))
        for (int y = 0; y < h && rect->dst_y + RM_FPS_MARGIN + y < RM_SCREEN_H; y++) {
          int x0 = rect->dst_x + RM_FPS_MARGIN, n = std::min<int>(w, RM_SCREEN_W - x0);
          if (n > 0) std::copy(img + y * w, img + y * w + n, &g_s.back[(size_t)(rect->dst_y + RM_FPS_MARGIN + y) * RM_SCREEN_W + x0]);
        }
    }
    g_s.back_seq++;
  },
  // Audio: into the ring, which SDL's audio thread drains (the board's I2S
  // task will do the same); in --record runs, straight into the recording.
  [](const int16_t *samples, uint32_t n, void *) {
    rm_fps_emulated();  // the core hands over audio once a frame
    if (g_headless) g_rec_audio.insert(g_rec_audio.end(), samples, samples + n);
    else rm_audio_ring_push(samples, n);
  },
  [](void *) { rm_audio_ring_pause(); },
  [](void *) {
    rm_audio_ring_set_volume(rm_audio_ring_volume_for_percent(rm_settings_get("sound.volume")));
    rm_audio_ring_restart();
  },
  nullptr,
};

// The bezel for the game in g_s (src/video/rm_bezel), and the game fitted
// into its window; none: the whole screen. Only while the game thread is
// idle (before the start, or with the in-game menu up).
static void choose_bezel() {
  free(g_s.bezel);
  g_s.bezel = nullptr;
  rm_bezel_t b;
  if (rm_bezel_for_game(g_card.c_str(), g_s.sys.c_str(), g_s.rom.c_str(), &b) && (g_s.bezel = launcher_bezel_load(b.png))) {
    rm_game_set_viewport(b.x, b.y, b.w, b.h);
    printf("bezel: %s, window %ux%u at %u,%u\n", b.png, b.w, b.h, b.x, b.y);
  } else {
    rm_game_set_viewport(0, 0, 0, 0);
  }
}

// The arcade rotation, changed in the in-game menu (the game is ours), can
// call for another bezel (upright or on its side); it shows when it resumes.
static void bezel_setting_changed(const char *key) {
  if (g_s.on && !strncmp(key, "game.arcade_rotation", 20)) choose_bezel();
}

static bool game_start(const rm_system_t *sys, const rm_entry_t *entry, char *err, size_t cap) {
  char path[1024];
  rm_catalog_entry_path(sys, entry, path, sizeof(path));
  // Saves: <card>/retro_metro/saves/<system>/<rom file without extension>.*
  std::string stem = entry->file;
  if (size_t dot = stem.rfind('.'); dot != std::string::npos) stem.resize(dot);
  std::string saves = g_card + "/retro_metro/saves/" + sys->info->id + "/" + stem;
  g_s.screen.assign((size_t)RM_SCREEN_W * RM_SCREEN_H, 0);
  g_s.sys = sys->info->id;
  g_s.rom = entry->file;
  choose_bezel();
  {
    std::lock_guard<std::mutex> l(g_s.lock);
    g_s.back.assign(g_s.screen.size(), 0);
    g_s.back_seq = g_s.shown_seq = 0;
  }
  // Audio output first, then the game: opening the device takes a moment, and
  // a game already running would fill the ring well past its target meanwhile.
  if (!g_headless && !g_audio) {  // the consumer: SDL's audio thread pulls from the ring
    SDL_InitSubSystem(SDL_INIT_AUDIO);
    SDL_AudioSpec want = {}, have;
    want.freq = RM_GAME_SAMPLE_RATE;
    want.format = AUDIO_S16SYS;
    want.channels = 1;
    want.samples = 256;
    want.callback = [](void *, Uint8 *stream, int len) { rm_audio_ring_pull((int16_t *)stream, (uint32_t)len / 2); };
    g_audio = SDL_OpenAudioDevice(nullptr, 0, &want, &have, 0);
    if (g_audio) SDL_PauseAudioDevice(g_audio, 0);
  }
  if (!rm_game_start(&g_game_platform, sys->info->id, path, saves.c_str(), entry->name, err, cap)) return false;
  g_s.dsc = {};
  g_s.dsc.header.magic = LV_IMAGE_HEADER_MAGIC;
  g_s.dsc.header.cf = LV_COLOR_FORMAT_RGB565;
  g_s.dsc.header.w = RM_SCREEN_W;
  g_s.dsc.header.h = RM_SCREEN_H;
  g_s.dsc.header.stride = RM_SCREEN_W * 2;
  g_s.dsc.data = (const uint8_t *)g_s.screen.data();
  g_s.dsc.data_size = (uint32_t)(g_s.screen.size() * 2);
  g_s.layer = lv_obj_create(lv_layer_top());
  lv_obj_remove_style_all(g_s.layer);
  lv_obj_set_size(g_s.layer, RM_SCREEN_W, RM_SCREEN_H);
  lv_obj_set_style_bg_color(g_s.layer, lv_color_black(), 0);
  lv_obj_set_style_bg_opa(g_s.layer, LV_OPA_COVER, 0);
  g_s.img = lv_image_create(g_s.layer);
  lv_image_set_src(g_s.img, &g_s.dsc);
  const rm_machine_t *m = rm_game_machine();
  printf("game: %s (%s, %s), saves %s.*\n", path, m->name, m->info(), saves.c_str());
  g_s.on = true;
  rm_game_runner_begin();  // the game thread has it from here
  return true;
}

// UI thread: the game thread's newest frame onto the screen image.
static void show_game_frame() {
  std::lock_guard<std::mutex> l(g_s.lock);
  if (g_s.back_seq == g_s.shown_seq) return;
  g_s.shown_seq = g_s.back_seq;
  std::copy(g_s.back.begin(), g_s.back.end(), g_s.screen.begin());
  if (g_s.img) lv_obj_invalidate(g_s.img);
}

static void game_stop() {  // the UI owns the game (from the in-game menu)
  if (!g_s.on) return;
  rm_game_stop();  // exit state, battery save
  rm_game_runner_end();
  g_s.on = false;
  free(g_s.bezel);
  g_s.bezel = nullptr;
  lv_obj_delete(g_s.layer);
  g_s.layer = g_s.img = g_s.toast = nullptr;
  g_wait_release = true;
  printf("game: stopped\n");
}

// A short note over the game ("Saved to slot 2"), gone after 1.5 s.
static void toast(const char *text) {
  if (g_s.toast) lv_obj_delete(g_s.toast);
  lv_obj_t *t = g_s.toast = lv_label_create(g_s.layer);
  lv_label_set_text(t, text);
  lv_obj_set_style_text_font(t, rm_font(20), 0);
  lv_obj_set_style_text_color(t, lv_color_white(), 0);
  lv_obj_set_style_bg_color(t, lv_color_black(), 0);
  lv_obj_set_style_bg_opa(t, LV_OPA_70, 0);
  lv_obj_set_style_pad_all(t, 14, 0);
  lv_obj_set_style_radius(t, 10, 0);
  lv_obj_align(t, LV_ALIGN_TOP_LEFT, 16, 16);  // mostly in the side border at 4:3
  lv_timer_create([](lv_timer_t *timer) {
    if (g_s.toast) lv_obj_delete(g_s.toast);
    g_s.toast = nullptr;
    lv_timer_delete(timer);
  }, 1500, nullptr);
}

static bool game_slot_info(char *out, size_t cap) {
  rm_game_slot_info(out, cap);
  return true;
}

static bool game_action(const char *id) {
  char note[64];
  switch (rm_game_action(id, note, sizeof(note))) {
    case RM_GAME_ACTION_DONE:
      launcher_game_menu_close();  // back to the game, which resumes
      toast(note);
      printf("game: %s\n", note);
      return true;
    case RM_GAME_ACTION_QUIT:
      launcher_game_menu_close();
      game_stop();
      return true;
    default:
      return false;  // DECLINED: the menu explains (nothing saved in this slot)
  }
}

// Every input tick: the game if one runs, else the launcher.
static void drive(uint32_t held, uint32_t now) {
  if (g_s.on) {
    rm_game_runner_set_input(held);
    if (g_headless) rm_game_runner_step();  // headless: the game ticks here, on the simulated clock
    show_game_frame();
    if (rm_game_runner_take_menu()) {  // the game thread paused for the hotkey: the game is ours
      launcher_game_menu(rm_game_title());
      g_wait_release = true;  // the hotkey's own buttons don't drive the menu
      return;
    }
    if (rm_game_runner_playing()) return;
    if (!launcher_game_menu_is_open()) {  // the menu closed: back to the game thread
      rm_game_runner_resume();
      return;
    }
  }
  if (g_wait_release) {
    if (held) {
      launcher_input(0, now);
      return;
    }
    g_wait_release = false;
  }
  launcher_input(held, now);
}

static void on_play(const rm_system_t *sys, const rm_entry_t *game, void *) {
  if (rm_machine_for(sys->info->id)) {
    char err[128];
    if (!game_start(sys, game, err, sizeof(err))) launcher_message("Can't start this game", err);
    return;
  }
  char path[1024];
  rm_catalog_entry_path(sys, game, path, sizeof(path));
  rm_rom_t rom;
  rm_rom_status_t st = rm_rom_load(path, sys->info, 0, &rom);
  char body[512];
  if (st != RM_ROM_OK) {
    snprintf(body, sizeof(body), "%s\n\n%s", game->file, rm_rom_status_str(st));
    launcher_message("Can't load this game", body);
    return;
  }
  // The video settings this game would run with: this system's overrides
  // (View options), else Game settings; and where the scaler puts the frame.
  const char *id = sys->info->id;
  int aspect = rm_settings_get_for("game.aspect", id), crop = rm_settings_get_for("game.overscan", id);
  bool own = rm_settings_override("game.aspect", id) >= 0 || rm_settings_override("game.overscan", id) >= 0;
  char video[160] = "";
  if (const rm_video_format_t *vf = rm_video_system_format(id)) {
    rm_video_rect_t r;
    rm_video_fit(vf, (rm_aspect_mode_t)aspect, crop, RM_SCREEN_W, RM_SCREEN_H, &r);
    snprintf(video, sizeof(video), "%s%s: %ux%u shown at %ux%u (%s settings)",
             rm_settings_def("game.aspect")->choices[aspect],
             crop && (vf->crop_top || vf->crop_bottom) ? ", overscan cropped" : "", r.src_w, r.src_h, r.dst_w, r.dst_h,
             own ? sys->info->short_name : "global");
  }
  snprintf(body, sizeof(body),
           "%s%s\n%.0f KB  -  CRC %08X  -  loaded in %u ms\n%s\n\n"
           "This is the computer preview, so no emulator runs here. On the board, the %s core starts now.",
           rom.name, rom.from_zip ? " (unzipped)" : "", rom.size / 1024.0, (unsigned)rom.crc32,
           (unsigned)rom.load_ms, video, sys->info->short_name);
  printf("play: %s -> %zu bytes, CRC %08X\n", path, rom.size, (unsigned)rom.crc32);
  rm_rom_free(&rom);
  launcher_message(game->name, body);
}

static const launcher_platform_t g_platform = {on_play, on_action, on_info, on_setting, nullptr};

// ---- Interactive -------------------------------------------------------------

static uint32_t keys_held() {
  const Uint8 *k = SDL_GetKeyboardState(nullptr);
  uint32_t m = 0;
  if (k[SDL_SCANCODE_UP]) m |= LAUNCHER_UP;
  if (k[SDL_SCANCODE_DOWN]) m |= LAUNCHER_DOWN;
  if (k[SDL_SCANCODE_LEFT]) m |= LAUNCHER_LEFT;
  if (k[SDL_SCANCODE_RIGHT]) m |= LAUNCHER_RIGHT;
  if (k[SDL_SCANCODE_RETURN] || k[SDL_SCANCODE_KP_ENTER] || k[SDL_SCANCODE_Z]) m |= LAUNCHER_A;
  if (k[SDL_SCANCODE_ESCAPE] || k[SDL_SCANCODE_X] || k[SDL_SCANCODE_BACKSPACE]) m |= LAUNCHER_B;
  if (k[SDL_SCANCODE_S]) m |= LAUNCHER_X;  // beside Z (A) and X (B), as a SNES pad's top row
  if (k[SDL_SCANCODE_A]) m |= LAUNCHER_Y;
  if (k[SDL_SCANCODE_Q] || k[SDL_SCANCODE_PAGEUP]) m |= LAUNCHER_L;
  if (k[SDL_SCANCODE_W] || k[SDL_SCANCODE_PAGEDOWN]) m |= LAUNCHER_R;
  if (k[SDL_SCANCODE_SPACE] || k[SDL_SCANCODE_M]) m |= LAUNCHER_START;
  if (k[SDL_SCANCODE_TAB]) m |= LAUNCHER_SELECT;
  if (k[SDL_SCANCODE_H] || k[SDL_SCANCODE_HOME]) m |= LAUNCHER_HOME;
  return m;
}

// ---- Gamepads ----------------------------------------------------------------

// Every SDL game controller, by position as the board's USB decoder reports
// them (USB_PAD_*: SDL's A/B/X/Y are the bottom/right/left/top buttons),
// then to launcher buttons with the Button layout setting.
static std::vector<SDL_GameController *> g_pads;
static int g_pad_count = -1;

// A pad SDL has no layout for, but the board's USB decoder knows by
// VID:PID (src/input/usb_gamepad_decode.cpp: the Mantapad, the Retro-bit
// Genesis): an SDL mapping made from the decoder's own button table, so the
// pad works here as it does on the board. SDL numbers a pad's buttons from
// 0 in report order, the table from 1. The D-pad is the pad's hat if it
// has one, else its first two axes (as these cheap pads usually report it).
static bool map_known_pad(int i) {
  unsigned count = 0;
  const char *name = nullptr;
  const uint32_t *map =
      usb_pad_known_buttons(SDL_JoystickGetDeviceVendor(i), SDL_JoystickGetDeviceProduct(i), &count, &name);
  if (!map) return false;
  SDL_Joystick *j = SDL_JoystickOpen(i);
  if (!j) return false;
  int hats = SDL_JoystickNumHats(j), axes = SDL_JoystickNumAxes(j), buttons = SDL_JoystickNumButtons(j);
  SDL_JoystickClose(j);
  static const struct {
    uint32_t pos;
    const char *sdl;
  } kNames[] = {
    {USB_PAD_SOUTH, "a"},           {USB_PAD_EAST, "b"},           {USB_PAD_WEST, "x"},
    {USB_PAD_NORTH, "y"},           {USB_PAD_L1, "leftshoulder"},  {USB_PAD_R1, "rightshoulder"},
    {USB_PAD_L2, "lefttrigger"},    {USB_PAD_R2, "righttrigger"},  {USB_PAD_SELECT, "back"},
    {USB_PAD_START, "start"},       {USB_PAD_HOME, "guide"},       {USB_PAD_L3, "leftstick"},
    {USB_PAD_R3, "rightstick"},
  };
  char guid[33];
  SDL_JoystickGetGUIDString(SDL_JoystickGetDeviceGUID(i), guid, sizeof(guid));
  std::string m = std::string(guid) + "," + name;
  for (unsigned b = 0; b < count && (int)b < buttons; b++)
    for (const auto &k : kNames)
      if (map[b] == k.pos) m += "," + std::string(k.sdl) + ":b" + std::to_string(b);
  if (hats > 0) m += ",dpup:h0.1,dpright:h0.2,dpdown:h0.4,dpleft:h0.8";
  else if (axes >= 2) m += ",dpup:-a1,dpdown:+a1,dpleft:-a0,dpright:+a0";
  bool ok = SDL_GameControllerAddMapping(m.c_str()) >= 0;
  printf("gamepad: \"%s\" is the %s: %d buttons, %d axes, %d hats; mapped from the board's table%s\n",
         SDL_JoystickNameForIndex(i), name, buttons, axes, hats, ok ? "" : " (SDL refused it)");
  return ok && SDL_IsGameController(i);
}

static void pads_refresh() {
  int n = SDL_NumJoysticks();
  if (n == g_pad_count) return;
  g_pad_count = n;
  for (SDL_GameController *c : g_pads) SDL_GameControllerClose(c);
  g_pads.clear();
  for (int i = 0; i < n; i++) {
    if (!SDL_IsGameController(i) && !map_known_pad(i)) {
      printf("gamepad: \"%s\" isn't one SDL knows the layout of (skipped)\n", SDL_JoystickNameForIndex(i));
      continue;
    }
    if (SDL_GameController *c = SDL_GameControllerOpen(i)) {
      g_pads.push_back(c);
      printf("gamepad %d: %s\n", i + 1, SDL_GameControllerName(c));
    }
  }
  if (!n) printf("gamepad: none connected\n");
}

static uint32_t pads_held() {
  SDL_GameControllerUpdate();
  pads_refresh();
  const int DEAD = 16000;  // half a stick's travel
  const bool stick = true;  // the left stick moves the D-pad, as on the board
  uint32_t m = 0;
  for (SDL_GameController *c : g_pads) {
    auto btn = [c](SDL_GameControllerButton b) { return SDL_GameControllerGetButton(c, b) != 0; };
    auto axis = [c](SDL_GameControllerAxis a) { return (int)SDL_GameControllerGetAxis(c, a); };
    uint32_t p = 0;
    if (btn(SDL_CONTROLLER_BUTTON_DPAD_UP) || (stick && axis(SDL_CONTROLLER_AXIS_LEFTY) < -DEAD)) p |= USB_PAD_UP;
    if (btn(SDL_CONTROLLER_BUTTON_DPAD_DOWN) || (stick && axis(SDL_CONTROLLER_AXIS_LEFTY) > DEAD)) p |= USB_PAD_DOWN;
    if (btn(SDL_CONTROLLER_BUTTON_DPAD_LEFT) || (stick && axis(SDL_CONTROLLER_AXIS_LEFTX) < -DEAD)) p |= USB_PAD_LEFT;
    if (btn(SDL_CONTROLLER_BUTTON_DPAD_RIGHT) || (stick && axis(SDL_CONTROLLER_AXIS_LEFTX) > DEAD)) p |= USB_PAD_RIGHT;
    if (btn(SDL_CONTROLLER_BUTTON_A)) p |= USB_PAD_SOUTH;
    if (btn(SDL_CONTROLLER_BUTTON_B)) p |= USB_PAD_EAST;
    if (btn(SDL_CONTROLLER_BUTTON_X)) p |= USB_PAD_WEST;
    if (btn(SDL_CONTROLLER_BUTTON_Y)) p |= USB_PAD_NORTH;
    if (btn(SDL_CONTROLLER_BUTTON_LEFTSHOULDER)) p |= USB_PAD_L1;
    if (btn(SDL_CONTROLLER_BUTTON_RIGHTSHOULDER)) p |= USB_PAD_R1;
    if (axis(SDL_CONTROLLER_AXIS_TRIGGERLEFT) > DEAD) p |= USB_PAD_L2;
    if (axis(SDL_CONTROLLER_AXIS_TRIGGERRIGHT) > DEAD) p |= USB_PAD_R2;
    if (btn(SDL_CONTROLLER_BUTTON_BACK)) p |= USB_PAD_SELECT;
    if (btn(SDL_CONTROLLER_BUTTON_START)) p |= USB_PAD_START;
    if (btn(SDL_CONTROLLER_BUTTON_GUIDE)) p |= USB_PAD_HOME;
    m |= rm_controls_from_pad(p, rm_settings_get("input.layout"));
  }
  return m;
}

static uint32_t sdl_ticks() { return SDL_GetTicks(); }

// Startup as on the board: splash, scan the card on a thread of its own
// (rm_catalog_job: the board uses a FreeRTOS task) while the splash keeps
// animating, each system's line on the splash; then the box art; hold the
// splash for the theme's minimum time; then the launcher. `tick` runs LVGL.
static void scan_card(void (*tick)()) {
  rm_catalog_job_reset();
  std::thread worker(rm_catalog_job_run, g_card.c_str());
  uint32_t t0 = SDL_GetTicks();
  size_t n = 0;
  char line[128];
  for (;;) {
    bool done = rm_catalog_job_done(&n);  // before the status, so the last line is shown
    if (rm_catalog_job_status(line, sizeof(line))) {
      printf("%s\n", line);
      char status[96];
      snprintf(status, sizeof(status), "SCANNING  %.80s", line);
      launcher_splash_status(status);
    }
    if (done) break;
    tick();
  }
  worker.join();
  printf("catalog: scanned on a worker thread in %u ms\n", SDL_GetTicks() - t0);
  if (!n) fprintf(stderr, "catalog: %s\n", rm_catalog_error());
  launcher_art_begin(g_card.c_str());
}

// Box art: convert what isn't cached yet, one picture per call, so the
// splash keeps drawing (`tick` runs LVGL between pictures).
static void cache_art(void (*tick)()) {
  uint32_t t0 = SDL_GetTicks();
  while (launcher_art_step()) tick();
  if (launcher_art_built())
    printf("art cache: %u pictures converted in %u ms\n", (unsigned)launcher_art_built(), SDL_GetTicks() - t0);
  launcher_splash_status("READY");
}

// --prepare: see the top of this file.
static int run_prepare() {
  using clk = std::chrono::steady_clock;
  auto ms = [](clk::time_point t0) { return (long)std::chrono::duration_cast<std::chrono::milliseconds>(clk::now() - t0).count(); };
  auto t0 = clk::now();
  size_t n = rm_catalog_scan(g_card.c_str(), nullptr);
  printf("catalog: %u systems\n", (unsigned)n);

  // Box art: the launcher's own list (covers, thumbnails, marquees).
  auto t = clk::now();
  launcher_art_begin(g_card.c_str());
  while (launcher_art_step()) {
  }
  printf("box art: %u converted (the rest were ready), %ld ms\n", (unsigned)launcher_art_built(), ms(t));

  // Panoramas, flattened (the board draws them so): every theme that has one.
  t = clk::now();
  int panos = 0;
  for (size_t i = 0; i < rm_theme_count(); i++) {
    const rm_theme_t *th = rm_theme_at(i);
    if (th->panorama_layers < 1) continue;
    std::vector<std::string> layers;
    for (int k = 0; k < th->panorama_layers; k++) {
      char p[512];
      rm_theme_panorama_path(th, k, p, sizeof(p));
      layers.push_back(p);
    }
    std::string bin = art_flat_panorama(layers, th->panorama_scale, th->background, "A:");
    printf("panorama: %s -> %s\n", th->name, bin.empty() ? "FAILED" : bin.c_str());
    panos += !bin.empty();
  }
  printf("panoramas: %d, %ld ms\n", panos, ms(t));

  // Theme backgrounds: what every theme shows behind every system on the
  // card, at screen size (the board can't decode a converted theme's JPEGs).
  t = clk::now();
  {
    std::vector<std::string> bgs;
    for (size_t i = 0; i < rm_theme_count(); i++) {
      const rm_theme_t *th = rm_theme_at(i);
      for (size_t k = 0; k < rm_catalog_system_count(); k++) {
        char p[512];
        if (!rm_theme_asset(th, rm_catalog_system(k)->info->id, "background", p, sizeof(p))) continue;
        if (std::find(bgs.begin(), bgs.end(), std::string(p)) == bgs.end()) bgs.push_back(p);
      }
    }
    int ok = 0, bad = 0;
    for (const std::string &p : bgs) {
      if (art_cache_build(p, ArtVariant::BACKGROUND, "A:")) ok++;
      else {
        bad++;
        printf("background: couldn't convert %s\n", p.c_str() + g_card.size());
      }
    }
    printf("backgrounds: %d ready, %d failed, %ld ms\n", ok, bad, ms(t));
  }

  // Bezels: what every set gives every system on the card (and its games,
  // and arcade's rotations), each picture once.
  t = clk::now();
  std::vector<std::string> pngs;
  auto add = [&](const rm_bezel_t &b) {
    if (std::find(pngs.begin(), pngs.end(), std::string(b.png)) == pngs.end()) pngs.push_back(b.png);
  };
  const char *const *sets = rm_bezel_choices();
  for (int si = 1; sets[si]; si++) {  // 0 is "Off"
    for (size_t i = 0; i < rm_catalog_system_count(); i++) {
      const rm_system_t *sys = rm_catalog_system(i);
      const char *id = sys->info->id;
      int rots = !strcmp(id, "arcade") ? 4 : 1;
      rm_bezel_t b;
      for (int r = 0; r < rots; r++)
        if (rm_bezel_find(g_card.c_str(), sets[si], id, nullptr, r, &b)) add(b);
      for (uint32_t k = 0; k < sys->entry_count; k++) {  // per-game bezels, where the set has them
        const rm_entry_t *e = &sys->entries[k];
        if (e->is_folder) continue;
        if (rm_bezel_find(g_card.c_str(), sets[si], id, e->file, 0, &b) && strstr(b.png, "/games/")) add(b);
      }
    }
  }
  int built = 0, failed = 0;
  for (const std::string &p : pngs) {
    printf("bezel: %s -> %s\n", p.c_str() + g_card.size(), art_cache_file(p, ArtVariant::BEZEL).c_str() + g_card.size());
    if (art_cache_build(p, ArtVariant::BEZEL, "A:")) built++;
    else {
      failed++;
      printf("bezel: couldn't convert %s\n", p.c_str());
    }
  }
  printf("bezels: %d of %u ready (%d couldn't be converted), %ld ms\n", built, (unsigned)pngs.size(), failed, ms(t));
  printf("prepared in %ld ms\n", ms(t0));
  return failed ? 1 : 0;
}

static int run_window() {
  lv_tick_set_cb(sdl_ticks);
  lv_display_t *d = lv_sdl_window_create(LAUNCHER_WIDTH, LAUNCHER_HEIGHT);
  lv_sdl_window_set_title(d, "Retro Metro - launcher preview");
  launcher_splash("A:");
  scan_card([] {
    lv_timer_handler();
    SDL_Delay(5);
  });
  cache_art([] { lv_timer_handler(); });
  while (!launcher_splash_ready()) {
    lv_timer_handler();
    SDL_Delay(5);
  }
  launcher_create("A:", &g_platform);
  SDL_SetHint(SDL_HINT_JOYSTICK_ALLOW_BACKGROUND_EVENTS, "1");  // the pad works with the window unfocused
  // Face buttons by position, as the board reads them: SDL2 otherwise reports
  // Nintendo-style pads (Switch Pro, 8BitDo in Switch mode) by their printed
  // labels, which swaps A/B and X/Y against every other pad.
  SDL_SetHint(SDL_HINT_GAMECONTROLLER_USE_BUTTON_LABELS, "0");
  SDL_InitSubSystem(SDL_INIT_GAMECONTROLLER);
  // The game thread, for the life of the program (the board: a task pinned
  // to core 1). It idles while the UI owns the game, or there is none.
  std::thread([] {
    for (;;) SDL_Delay(rm_game_runner_step() ? 1 : 5);
  }).detach();
  for (;;) {
    drive(keys_held() | pads_held(), SDL_GetTicks());
    uint32_t next = lv_timer_handler();
    SDL_Delay(g_s.on ? 2 : (next < 5 ? next : 5));
  }
}

// ---- Headless ------------------------------------------------------------------

static uint32_t g_sim_ms;
static uint32_t now_ms() { return g_headless ? g_sim_ms : SDL_GetTicks(); }
static uint32_t sim_ticks() { return g_sim_ms; }
static uint16_t g_fb[LAUNCHER_WIDTH * LAUNCHER_HEIGHT];
static lv_display_t *g_disp;

static void flush_cb(lv_display_t *d, const lv_area_t *, uint8_t *) { lv_display_flush_ready(d); }

// --record <file.mp4>: every frame at 30 fps of simulated time, piped to ffmpeg.
static FILE *g_rec;
static std::string g_rec_path;
static uint32_t g_rec_next;
static const uint32_t REC_FPS = 30;

static void rgb888(std::vector<uint8_t> &rgb) {
  rgb.resize(LAUNCHER_WIDTH * LAUNCHER_HEIGHT * 3);
  for (int i = 0; i < LAUNCHER_WIDTH * LAUNCHER_HEIGHT; i++) {
    uint16_t p = g_fb[i];
    uint8_t r = (p >> 11) & 0x1F, g = (p >> 5) & 0x3F, b = p & 0x1F;
    rgb[i * 3 + 0] = (uint8_t)((r << 3) | (r >> 2));
    rgb[i * 3 + 1] = (uint8_t)((g << 2) | (g >> 4));
    rgb[i * 3 + 2] = (uint8_t)((b << 3) | (b >> 2));
  }
}

static void record_frame() {
  if (!g_rec) return;
  while ((int32_t)(g_sim_ms - g_rec_next) >= 0) {
    lv_refr_now(g_disp);
    static std::vector<uint8_t> rgb;
    rgb888(rgb);
    fwrite(rgb.data(), 1, rgb.size(), g_rec);
    g_rec_next += 1000 / REC_FPS;
  }
}

static void advance(uint32_t ms, uint32_t held) {
  for (uint32_t t = 0; t < ms; t += 10) {
    g_sim_ms += 10;
    drive(held, g_sim_ms);
    lv_timer_handler();
    record_frame();
    // Silence wherever no game made sound, so audio and video stay in step.
    if (g_rec && g_rec_audio.size() < (size_t)g_sim_ms * RM_GAME_SAMPLE_RATE / 1000)
      g_rec_audio.resize((size_t)g_sim_ms * RM_GAME_SAMPLE_RATE / 1000, 0);
  }
}

static bool save_png(const char *file) {
  if (getenv("FULL_REDRAW")) lv_obj_invalidate(lv_screen_active());
  lv_refr_now(g_disp);
  std::vector<uint8_t> rgb;
  rgb888(rgb);
  size_t len = 0;
  void *png = tdefl_write_image_to_png_file_in_memory_ex(rgb.data(), LAUNCHER_WIDTH, LAUNCHER_HEIGHT, 3, &len, 6, MZ_FALSE);
  if (!png) return false;
  FILE *f = fopen(file, "wb");
  bool ok = f && fwrite(png, 1, len, f) == len;
  if (f) fclose(f);
  mz_free(png);
  printf("shot: %s\n", file);
  return ok;
}

static uint32_t button(const std::string &s) {
  struct { const char *n; uint32_t b; } map[] = {
    {"up", LAUNCHER_UP}, {"down", LAUNCHER_DOWN}, {"left", LAUNCHER_LEFT}, {"right", LAUNCHER_RIGHT},
    {"a", LAUNCHER_A},   {"b", LAUNCHER_B},       {"l", LAUNCHER_L},       {"r", LAUNCHER_R},
    {"start", LAUNCHER_START}, {"select", LAUNCHER_SELECT}, {"home", LAUNCHER_HOME},
  };
  if (size_t plus = s.find('+'); plus != std::string::npos) {  // combos: "select+start"
    uint32_t a = button(s.substr(0, plus)), b = button(s.substr(plus + 1));
    return a && b ? a | b : 0;
  }
  for (auto &m : map)
    if (s == m.n) return m.b;
  return 0;
}

static int run_script(const char *script) {
  lv_tick_set_cb(sim_ticks);
  g_disp = lv_display_create(LAUNCHER_WIDTH, LAUNCHER_HEIGHT);
  lv_display_set_color_format(g_disp, LV_COLOR_FORMAT_RGB565);
  lv_display_set_buffers(g_disp, g_fb, nullptr, sizeof(g_fb), LV_DISPLAY_RENDER_MODE_DIRECT);
  lv_display_set_flush_cb(g_disp, flush_cb);
  launcher_splash("A:");
  // Leading "splash:<file>" steps capture the splash (after <ms> of it).
  std::string pre(script);
  while (pre.rfind("splash:", 0) == 0) {
    size_t comma = pre.find(',');
    std::string file = pre.substr(7, comma == std::string::npos ? std::string::npos : comma - 7);
    advance(700, 0);
    if (!save_png(file.c_str())) return 1;
    pre = comma == std::string::npos ? "" : pre.substr(comma + 1);
  }
  scan_card([] { advance(10, 0); });
  cache_art([] { advance(10, 0); });
  while (!launcher_splash_ready()) advance(10, 0);
  launcher_create("A:", &g_platform);
  advance(300, 0);
  script = strdup(pre.c_str());

  std::string s(script);
  size_t pos = 0;
  while (pos <= s.size()) {
    size_t comma = s.find(',', pos);
    std::string step = s.substr(pos, comma == std::string::npos ? std::string::npos : comma - pos);
    pos = comma == std::string::npos ? s.size() + 1 : comma + 1;
    if (step.empty()) continue;
    if (step.rfind("snap:", 0) == 0) {  // capture now, mid-animation
      if (!save_png(step.substr(5).c_str())) return 1;
    } else if (step.rfind("shot:", 0) == 0) {
      advance(400, 0);  // let animations finish and art load
      if (!save_png(step.substr(5).c_str())) return 1;
    } else if (step.rfind("sleep:", 0) == 0) {  // real time: lets the Wi-Fi worker get on
      std::this_thread::sleep_for(std::chrono::milliseconds(atoi(step.c_str() + 6)));
      advance(100, 0);
    } else if (step.rfind("wait:", 0) == 0) {
      advance((uint32_t)atoi(step.c_str() + 5), 0);
    } else if (step.rfind("hold:", 0) == 0) {
      size_t c2 = step.find(':', 5);
      uint32_t b = button(step.substr(5, c2 - 5));
      uint32_t ms = c2 == std::string::npos ? 1000 : (uint32_t)atoi(step.c_str() + c2 + 1);
      advance(ms, b);
      advance(100, 0);
    } else if (uint32_t b = button(step)) {
      advance(30, b);
      advance(150, 0);
    } else {
      fprintf(stderr, "unknown step \"%s\"\n", step.c_str());
      return 2;
    }
  }
  return 0;
}

int main(int argc, char **argv) {
  if (argc < 2) {
    fprintf(stderr, "usage: %s <card root> [--settings <file>] [--script \"steps\"]\n       %s <card root> --prepare\n",
            argv[0], argv[0]);
    return 2;
  }
  g_argv = argv;
  g_card = argv[1];
  bool prepare = argc >= 3 && !strcmp(argv[2], "--prepare");
  std::string settings = g_card + "/retro_metro/settings.json";
  const char *script = nullptr;
  for (int i = 2; i + 1 < argc; i += 2) {
    if (!strcmp(argv[i], "--settings")) settings = argv[i + 1];
    else if (!strcmp(argv[i], "--script")) script = argv[i + 1];
    else if (!strcmp(argv[i], "--record")) {
      g_rec_path = argv[i + 1];
      std::string cmd = std::string("ffmpeg -v error -y -f rawvideo -pix_fmt rgb24 -s 1280x720 -r 30 -i - "
                                    "-c:v libx264 -preset slow -crf 18 -pix_fmt yuv420p '") +
                        g_rec_path + ".video.mp4'";
      g_rec = popen(cmd.c_str(), "w");
      if (!g_rec) {
        perror("ffmpeg");
        return 2;
      }
    }
  }
  // Themes first, so a saved theme name resolves when settings load.
  // RM_FLAT_PANORAMA=1: the panorama as the board draws it, flattened (no
  // parallax; extras/THEMES.md).
  if (getenv("RM_FLAT_PANORAMA")) launcher_set_flat_panorama(true);
  rm_theme_scan(g_card.c_str(), [](const char *l) { printf("%s\n", l); });
  rm_settings_set_choices("ui.theme", rm_theme_choices());
  rm_bezel_scan(g_card.c_str());
  rm_settings_set_choices("game.bezel", rm_bezel_choices());
  rm_settings_load(settings.c_str());
  printf("settings: %s\n", rm_settings_path());
  // Wi-Fi: a pretend AirLift (fake_net.cpp) behind the real manager.
  rm_net_begin(g_card.c_str());
  rm_scrape_begin(g_card.c_str());
  rm_web_begin(g_card.c_str(), [](uint64_t *total, uint64_t *free_bytes) {
    struct statvfs v;
    if (statvfs(g_card.c_str(), &v) != 0) return false;
    *total = (uint64_t)v.f_blocks * v.f_frsize;
    *free_bytes = (uint64_t)v.f_bavail * v.f_frsize;
    return true;
  });
  rm_net_web(rm_settings_get("net.web") != 0);
  std::thread(rm_net_run).detach();
  rm_net_enable(rm_settings_get("net.wifi") != 0);
  lv_init();
  if (prepare) return run_prepare();
  rm_audio_ring_init(RM_AUDIO_RING_TARGET_DEFAULT);
  if (script) {
    g_headless = true;
    int rc = run_script(script);
    game_stop();
    if (g_rec) {
      advance(500, 0);  // a beat at the end
      pclose(g_rec);
      // Mux the game audio (silence elsewhere) with the video.
      std::string wav = g_rec_path + ".audio.wav";
      if (FILE *f = fopen(wav.c_str(), "wb")) {
        uint32_t data = (uint32_t)(g_rec_audio.size() * 2), riff = 36 + data, rate = RM_GAME_SAMPLE_RATE, br = RM_GAME_SAMPLE_RATE * 2,
                 fl = 16;
        uint16_t pcm = 1, ch = 1, al = 2, bits = 16;
        fwrite("RIFF", 1, 4, f); fwrite(&riff, 4, 1, f); fwrite("WAVEfmt ", 1, 8, f); fwrite(&fl, 4, 1, f);
        fwrite(&pcm, 2, 1, f); fwrite(&ch, 2, 1, f); fwrite(&rate, 4, 1, f); fwrite(&br, 4, 1, f);
        fwrite(&al, 2, 1, f); fwrite(&bits, 2, 1, f); fwrite("data", 1, 4, f); fwrite(&data, 4, 1, f);
        fwrite(g_rec_audio.data(), 2, g_rec_audio.size(), f);
        fclose(f);
      }
      std::string mux = "ffmpeg -v error -y -i '" + g_rec_path + ".video.mp4' -i '" + wav +
                        "' -c:v copy -c:a aac -b:a 128k -shortest -movflags +faststart '" + g_rec_path + "' && rm -f '" +
                        g_rec_path + ".video.mp4' '" + wav + "'";
      if (system(mux.c_str()) == 0) printf("recorded: %s\n", g_rec_path.c_str());
    }
    return rc;
  }
  return run_window();
}
