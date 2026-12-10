// SPDX-FileCopyrightText: 2026 John Park for Adafruit Industries
//
// SPDX-License-Identifier: MIT

// See rm_scrape.h.

#include "net/rm_scrape.h"

#include "catalog/rm_gamelist.h"
#include "net/rm_http.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>

#include <atomic>
#include <chrono>
#include <map>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

namespace {

// ---- Sources ----

struct Source {
  const char *id;        // ours
  const char *libretro;  // libretro-database's name (and libretro-thumbnails', unless...)
  const char *thumbs;    // ...this, when the thumbnails go by another
};
const Source SOURCES[] = {
  // The arcade sets are MAME 2003-Plus's (src/machines/arcade); its database
  // matches them by zip name, and MAME's thumbnails use the same titles.
  {"arcade", "MAME 2003-Plus", "MAME"},
  {"nes", "Nintendo - Nintendo Entertainment System"},
  {"snes", "Nintendo - Super Nintendo Entertainment System"},
  {"gb", "Nintendo - Game Boy"},
  {"gbc", "Nintendo - Game Boy Color"},
  {"gba", "Nintendo - Game Boy Advance"},
  {"megadrive", "Sega - Mega Drive - Genesis"},
  {"mastersystem", "Sega - Master System - Mark III"},
  {"gamegear", "Sega - Game Gear"},
  {"pcengine", "NEC - PC Engine - TurboGrafx 16"},
  {"atari2600", "Atari - 2600"},
  {"atarilynx", "Atari - Lynx"},
  {"coleco", "Coleco - ColecoVision"},
};

const char *libretro_name(const std::string &id) {
  for (const Source &s : SOURCES)
    if (id == s.id) return s.libretro;
  return nullptr;
}

const char *thumbs_name(const std::string &id) {
  for (const Source &s : SOURCES)
    if (id == s.id) return s.thumbs ? s.thumbs : s.libretro;
  return nullptr;
}

std::string lower(std::string s) {
  for (char &c : s) c = (char)tolower((unsigned char)c);
  return s;
}

const char *DB_URL = "https://raw.githubusercontent.com/libretro/libretro-database/master/rdb/";
const char *ART_URL = "https://raw.githubusercontent.com/libretro-thumbnails/";
const char *LIST_URL = "https://api.github.com/repos/libretro-thumbnails/";

// ---- State ----

struct Meta {
  bool known = false;      // the CRC was in the database
  int rank = 0;            // No-Intro (its file named as it is) over TOSEC, then the most details
  std::string name;        // No-Intro name ("Super Mario Bros. (World)")
  std::string art_name;    // the thumbnails' name for it, when not name: No-Intro's file
                           // name, for games it tags past their name ("Foo (World)
                           // (Aftermarket) (Unl)", as homebrew's thumbnails go)
  std::string developer, publisher, genre;
  int year = 0, month = 0, users = 0;
};

struct Game {
  std::string rel;         // "Shooters/Foo.nes"
  uint32_t crc[2] = {0, 0};  // the file's, and without a copier header (0 = none)
  Meta meta;
  bool art = false, shot = false;
  std::string thumb;       // the thumbnails' name for it, when found by the list (closest_boxart)
};

struct SysJob {
  std::string id, name, dir;
  std::vector<std::string> games;
};

enum Phase { IDLE, START_SYSTEM, DATABASE, CRCS, MATCH, ART, SHOT, FINISH_SYSTEM };

std::mutex g_mu;
std::string g_root;
std::vector<SysJob> g_build;     // being built by the UI (under g_mu)
std::vector<SysJob> g_jobs;      // running (worker only, once started)
std::atomic<bool> g_start{false}, g_stop{false}, g_paused{false}, g_finished{false}, g_titles{false};
bool g_redo = false;
bool g_arcade = false;  // the system being done is the arcade's
rm_scrape_status_t g_st = {};

// Worker-only.
uint32_t g_run_done = 0, g_run_found = 0;  // this run, all systems
std::string g_run_name;                      // its system's name, or "" for several
Phase g_phase = IDLE;
size_t g_sys = 0, g_i = 0;
std::vector<Game> g_games;
std::map<std::string, std::string> g_xml;  // rel path -> its <game> element, from before and now
std::string g_media;
std::vector<std::string> g_boxarts;  // the system's box art names, once one wasn't found by name
bool g_boxarts_tried = false;

void status(const char *game, bool count_done = false, bool count_found = false) {
  std::lock_guard<std::mutex> l(g_mu);
  if (game) snprintf(g_st.game, sizeof(g_st.game), "%s", game);
  if (count_done) g_st.done++;
  if (count_found) g_st.found++;
  g_st.seq++;
}

void message(const char *m) {
  std::lock_guard<std::mutex> l(g_mu);
  snprintf(g_st.message, sizeof(g_st.message), "%s", m);
  g_st.seq++;
}

bool exists(const std::string &p) {
  struct stat st;
  return stat(p.c_str(), &st) == 0;
}

void mkdirs(const std::string &p) {
  for (size_t i = 1; i <= p.size(); i++)
    if (i == p.size() || p[i] == '/') mkdir(p.substr(0, i).c_str(), 0775);
}

std::string stem(const std::string &rel) {
  size_t slash = rel.rfind('/');
  std::string f = slash == std::string::npos ? rel : rel.substr(slash + 1);
  size_t dot = f.rfind('.');
  return dot == std::string::npos ? f : f.substr(0, dot);
}

std::string display_name(const std::string &n);

// For matching by name: lower-case letters and digits only, the No-Intro
// tags gone ("Legend of Zelda, The (USA)" -> "legendofzeldathe").
std::string name_key(const std::string &n) {
  std::string k;
  for (char c : display_name(n))
    if (isalnum((unsigned char)c)) k += (char)tolower((unsigned char)c);
  return k;
}

// Which of several same-named entries to take for a game known only by
// name: a release over a beta or a hack, and USA, then World, then Europe.
int name_score(const std::string &n) {
  int s = 0;
  if (n.find("(USA") != std::string::npos) s += 30;
  else if (n.find("(World") != std::string::npos) s += 20;
  else if (n.find("(Europe") != std::string::npos) s += 10;
  static const char *const BAD[] = {"(Beta", "(Proto", "(Demo", "(Sample", "(Pirate", "(Hack", "(Unl", "(Aftermarket", "[b"};
  for (const char *b : BAD)
    if (n.find(b) != std::string::npos) s -= 100;
  if (n.find("(Rev") != std::string::npos) s -= 1;
  return s;
}

// ---- Downloads ----

struct FileSink {
  FILE *f;
  bool ok = true;
  uint64_t n = 0;  // bytes written
};
bool to_file(const void *d, size_t n, void *ctx) {
  FileSink *s = (FileSink *)ctx;
  if (fwrite(d, 1, n, s->f) != n) s->ok = false;
  else s->n += n;
  return s->ok && !g_stop;
}

// GETs url into path (via path.part). 200: true. 404 and the like: false, no file.
// A download that breaks off is finished from where it stopped, after a
// pause, for as long as tries keep getting somewhere: the C6 sometimes drops
// or stalls a TLS connection partway (a 660 KB cover: at 240 KB, twice; then
// 97 KB, 311 KB, 15 KB) and can't always make a new one straight away
// (DEVNOTES #77). Three tries in a row that get nothing, or 12 in all, give up.
bool download(const std::string &url, const std::string &path, int *status_out, char *err, size_t cap) {
  std::string part = path + ".part";
  uint64_t have = 0;
  int status = -1, idle = 0;  // tries in a row that got nothing
  for (int attempt = 0; attempt < 12 && idle < 3 && !g_stop; attempt++) {
    if (attempt) {
      int wait = idle ? 2 << (idle - 1) : 1;  // 1 s after a try that got somewhere, else 2, 4 s
      printf("scrape: %s: %s; again in %d s, from byte %llu\n", url.c_str(), err, wait, (unsigned long long)have);
      std::this_thread::sleep_for(std::chrono::seconds(wait));
    }
    FILE *f = fopen(part.c_str(), have ? "ab" : "wb");
    if (!f) {
      snprintf(err, cap, "can't write %s", path.c_str());
      return false;
    }
    FileSink s{f};
    status = rm_http_get_from(url.c_str(), have, to_file, &s, err, cap);
    bool closed = fclose(f) == 0;
    if (status_out) *status_out = status;
    if (have && status == 200) {  // the server sent it all again, after what was there: start over
      have = 0;
      remove(part.c_str());
      snprintf(err, cap, "the server can't resume");
      continue;
    }
    if ((status == 200 || status == 206) && s.ok && closed) {
      remove(path.c_str());
      if (rename(part.c_str(), path.c_str()) == 0) return true;
      break;
    }
    if (status > 0 || !s.ok || !closed) break;  // 404 and the like, or the card: no use trying again
    have += s.n;                                  // broke off: the rest next time
    idle = s.n ? 0 : idle + 1;
  }
  remove(part.c_str());
  if (status > 0 && status != 200 && status != 206) snprintf(err, cap, "HTTP %d", status);
  return false;
}

// ---- CRC32 ----

uint32_t g_table[256];
void crc_init() {
  for (uint32_t i = 0; i < 256; i++) {
    uint32_t c = i;
    for (int k = 0; k < 8; k++) c = c & 1 ? 0xEDB88320u ^ (c >> 1) : c >> 1;
    g_table[i] = c;
  }
}
uint32_t crc_add(uint32_t crc, const uint8_t *p, size_t n) {
  crc = ~crc;
  while (n--) crc = g_table[(crc ^ *p++) & 0xFF] ^ (crc >> 8);
  return ~crc;
}

uint32_t le32(const uint8_t *p) { return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24; }
uint16_t le16(const uint8_t *p) { return (uint16_t)(p[0] | p[1] << 8); }

// A zip's first file's CRC, from its central directory.
bool zip_crc(FILE *f, uint32_t *crc) {
  if (fseek(f, 0, SEEK_END) != 0) return false;
  long size = ftell(f);
  long back = size < 66000 ? size : 66000;
  std::vector<uint8_t> tail((size_t)back);
  if (fseek(f, size - back, SEEK_SET) != 0 || fread(tail.data(), 1, tail.size(), f) != tail.size()) return false;
  for (long i = back - 22; i >= 0; i--) {
    if (le32(&tail[(size_t)i]) != 0x06054b50) continue;
    uint32_t cd = le32(&tail[(size_t)i + 16]);
    uint16_t count = le16(&tail[(size_t)i + 10]);
    if (fseek(f, (long)cd, SEEK_SET) != 0) return false;
    for (uint16_t k = 0; k < count; k++) {
      uint8_t h[46];
      if (fread(h, 1, 46, f) != 46 || le32(h) != 0x02014b50) return false;
      uint16_t nl = le16(h + 28), xl = le16(h + 30), cl = le16(h + 32);
      std::string name(nl, 0);
      if (fread(&name[0], 1, nl, f) != nl) return false;
      fseek(f, xl + cl, SEEK_CUR);
      if (!name.empty() && name.back() == '/') continue;  // a folder
      *crc = le32(h + 16);
      return true;
    }
    return false;
  }
  return false;
}

// The ROM's CRC32, and without a copier header if it has one: the databases
// list NES ROMs with their iNES header, SNES and PC Engine ones without.
void rom_crcs(const std::string &path, uint32_t out[2]) {
  out[0] = out[1] = 0;
  FILE *f = fopen(path.c_str(), "rb");
  if (!f) return;
  size_t n = path.size();
  if (n > 4 && !strcasecmp(path.c_str() + n - 4, ".zip")) {
    zip_crc(f, &out[0]);
    fclose(f);
    return;
  }
  fseek(f, 0, SEEK_END);
  long size = ftell(f);
  fseek(f, 0, SEEK_SET);
  std::vector<uint8_t> buf(16384);
  size_t got = fread(buf.data(), 1, buf.size(), f);
  long skip = 0;
  if (got >= 16 && !memcmp(buf.data(), "NES\x1a", 4)) skip = 16;
  else if (size % 1024 == 512) skip = 512;  // SNES / PC Engine copier header
  uint32_t all = 0, rest = 0;
  long off = 0;
  while (got > 0) {
    all = crc_add(all, buf.data(), got);
    if (skip && off + (long)got > skip) {
      long from = off < skip ? skip - off : 0;
      rest = crc_add(rest, buf.data() + from, got - (size_t)from);
    }
    off += (long)got;
    got = fread(buf.data(), 1, buf.size(), f);
  }
  fclose(f);
  out[0] = all;
  if (skip) out[1] = rest;
}

// ---- The database (libretro rdb: "RARCHDB\0", an offset, then MessagePack maps) ----

struct Rdb {
  FILE *f;
  std::vector<uint8_t> buf;
  size_t pos = 0, len = 0;
  explicit Rdb(FILE *file) : f(file), buf(32768) {}

  bool need(size_t n) {
    if (len - pos >= n) return true;
    memmove(buf.data(), buf.data() + pos, len - pos);
    len -= pos;
    pos = 0;
    if (n > buf.size()) buf.resize(n);
    len += fread(buf.data() + len, 1, buf.size() - len, f);
    return len - pos >= n;
  }
  bool byte(uint8_t *b) {
    if (!need(1)) return false;
    *b = buf[pos++];
    return true;
  }
  bool be(int bytes, uint64_t *v) {
    if (!need((size_t)bytes)) return false;
    *v = 0;
    for (int i = 0; i < bytes; i++) *v = *v << 8 | buf[pos++];
    return true;
  }
  bool bytes(size_t n, std::string *out) {
    if (!need(n)) return false;
    if (out) out->assign((const char *)buf.data() + pos, n);
    pos += n;
    return true;
  }

  enum Kind { NIL, UINT, STR, BIN, MAP, BAD };
  // One value's head: for STR/BIN its bytes are read into *s; for MAP *v = entries.
  Kind value(uint64_t *v, std::string *s) {
    uint8_t b;
    if (!byte(&b)) return BAD;
    if (b <= 0x7f) { *v = b; return UINT; }
    if ((b & 0xf0) == 0x80) { *v = b & 15; return MAP; }
    if ((b & 0xe0) == 0xa0) return bytes(b & 31, s) ? STR : BAD;
    switch (b) {
      case 0xc0: return NIL;
      case 0xc2: case 0xc3: *v = b == 0xc3; return UINT;
      case 0xcc: return be(1, v) ? UINT : BAD;
      case 0xcd: return be(2, v) ? UINT : BAD;
      case 0xce: return be(4, v) ? UINT : BAD;
      case 0xcf: return be(8, v) ? UINT : BAD;
      case 0xd9: case 0xc4: { uint64_t n; return be(1, &n) && bytes((size_t)n, s) ? (b == 0xd9 ? STR : BIN) : BAD; }
      case 0xda: case 0xc5: { uint64_t n; return be(2, &n) && bytes((size_t)n, s) ? (b == 0xda ? STR : BIN) : BAD; }
      case 0xdb: case 0xc6: { uint64_t n; return be(4, &n) && bytes((size_t)n, s) ? (b == 0xdb ? STR : BIN) : BAD; }
      case 0xde: return be(2, v) ? MAP : BAD;
      case 0xdf: return be(4, v) ? MAP : BAD;
    }
    return BAD;
  }
};

// One pass through the system's database, filling in the games whose CRC it knows.
void match_database(const std::string &path) {
  std::unordered_map<uint32_t, std::vector<size_t>> want;
  std::unordered_map<std::string, std::vector<size_t>> by_name;  // for games the CRC doesn't find
  std::unordered_map<std::string, std::vector<size_t>> by_file;  // arcade sets: by zip name
  for (size_t i = 0; i < g_games.size(); i++) {
    for (uint32_t c : g_games[i].crc)
      if (c) want[c].push_back(i);
    by_name[name_key(stem(g_games[i].rel))].push_back(i);
    by_file[lower(stem(g_games[i].rel))].push_back(i);
  }
  std::vector<Meta> named(g_games.size());
  std::vector<int> named_score(g_games.size(), -1000);
  FILE *f = fopen(path.c_str(), "rb");
  if (!f) return;
  Rdb r(f);
  std::string head;
  if (!r.bytes(16, &head) || head.compare(0, 7, "RARCHDB") != 0) {
    fclose(f);
    return;
  }
  for (;;) {
    uint64_t n;
    std::string s;
    Rdb::Kind k = r.value(&n, &s);
    if (k != Rdb::MAP) break;  // NIL ends the records
    Meta m;
    uint32_t crc = 0;
    std::string rom_name;
    for (uint64_t i = 0; i < n; i++) {
      std::string key, str;
      uint64_t num = 0;
      if (r.value(&num, &key) != Rdb::STR) { fclose(f); return; }
      Rdb::Kind vk = r.value(&num, &str);
      if (vk == Rdb::BAD || vk == Rdb::MAP) { fclose(f); return; }
      if (key == "crc" && vk == Rdb::BIN && str.size() == 4)
        crc = (uint32_t)(uint8_t)str[0] << 24 | (uint8_t)str[1] << 16 | (uint8_t)str[2] << 8 | (uint8_t)str[3];
      else if (key == "name" && vk == Rdb::STR) m.name = str;
      else if (key == "rom_name" && vk == Rdb::STR) rom_name = str;
      else if (key == "developer" && vk == Rdb::STR) m.developer = str;
      else if (key == "publisher" && vk == Rdb::STR) m.publisher = str;
      else if (key == "genre" && vk == Rdb::STR) m.genre = str;
      else if (key == "releaseyear" && vk == Rdb::UINT) m.year = (int)num;
      else if (key == "releasemonth" && vk == Rdb::UINT) m.month = (int)num;
      else if (key == "users" && vk == Rdb::UINT) m.users = (int)num;
    }
    if (m.name.empty()) continue;
    m.known = true;
    // A ROM can be in the database twice: a TOSEC entry ("Super Mario Bros. 3
    // Rev PRG1 (USA)", for the file with its header) and the No-Intro one
    // (for it without). The pictures are named by the No-Intro name, so
    // that one wins whichever comes first. No-Intro names its files as its
    // entries; TOSEC doesn't.
    // Among equals, the one with the most details (No-Intro lists the game
    // twice too, with its header and without, and only one has them all).
    // No-Intro's file is its name, or for homebrew its name and more tags
    // ("Foo (World) (v1.2) (Aftermarket) (Unl).unh").
    std::string file = stem(rom_name);
    bool no_intro = file == m.name || (file.size() > m.name.size() && file.compare(0, m.name.size(), m.name) == 0 &&
                                       file.compare(m.name.size(), 2, " (") == 0);
    if (no_intro && file != m.name) m.art_name = file;
    m.rank = (no_intro ? 100 : 0) + !m.developer.empty() + !m.publisher.empty() +
             !m.genre.empty() + (m.year > 0) + (m.users > 0);
    auto take = [&](size_t gi) {
      if (!g_games[gi].meta.known || m.rank > g_games[gi].meta.rank) g_games[gi].meta = m;
    };
    auto it = want.find(crc);
    if (it != want.end())
      for (size_t gi : it->second) take(gi);
    if (!rom_name.empty()) {  // the file's own name ("pacman.zip"): as good as the CRC
      auto ft = by_file.find(lower(stem(rom_name)));
      if (ft != by_file.end())
        for (size_t gi : ft->second) take(gi);
    }
    auto nt = by_name.find(name_key(m.name));
    if (nt != by_name.end()) {
      int sc = name_score(m.name);
      for (size_t gi : nt->second)
        if (sc > named_score[gi]) named_score[gi] = sc, named[gi] = m;
    }
  }
  fclose(f);
  for (size_t i = 0; i < g_games.size(); i++)
    if (!g_games[i].meta.known && named[i].known) g_games[i].meta = named[i];
}

// ---- Output ----

std::string xml_escape(const std::string &s) {
  std::string o;
  for (char c : s) {
    switch (c) {
      case '&': o += "&amp;"; break;
      case '<': o += "&lt;"; break;
      case '>': o += "&gt;"; break;
      case '"': o += "&quot;"; break;
      default: o += c;
    }
  }
  return o;
}

// "Legend of Zelda, The (USA) (Rev 1)" -> "Legend of Zelda, The"
std::string display_name(const std::string &n) {
  std::string s = n;
  for (;;) {
    while (!s.empty() && s.back() == ' ') s.pop_back();
    if (s.empty() || (s.back() != ')' && s.back() != ']')) break;
    char open = s.back() == ')' ? '(' : '[';
    size_t at = s.rfind(open);
    if (at == std::string::npos || at == 0) break;
    s.erase(at);
  }
  return s.empty() ? n : s;
}

std::string game_xml(const Game &g) {
  std::string x = "  <game>\n    <path>./" + xml_escape(g.rel) + "</path>\n";
  const Meta &m = g.meta;
  if (m.known) {
    if (!g_arcade)  // arcade sets keep Retro Metro's own titles (src/catalog/rm_systems.cpp)
      x += "    <name>" + xml_escape(display_name(m.name)) + "</name>\n";
    if (!m.developer.empty()) {  // MAME's "[Namco] (Midway license)": the brackets go
      std::string d;
      for (char c : m.developer)
        if (c != '[' && c != ']') d += c;
      x += "    <developer>" + xml_escape(d) + "</developer>\n";
    }
    if (!m.publisher.empty()) x += "    <publisher>" + xml_escape(m.publisher) + "</publisher>\n";
    if (!m.genre.empty()) x += "    <genre>" + xml_escape(m.genre) + "</genre>\n";
    if (m.users > 0) x += "    <players>" + (m.users > 1 ? "1-" + std::to_string(m.users) : std::string("1")) + "</players>\n";
    if (m.year > 1950) {
      char d[24];
      snprintf(d, sizeof(d), "%04d%02d01T000000", m.year, m.month >= 1 && m.month <= 12 ? m.month : 1);
      x += std::string("    <releasedate>") + d + "</releasedate>\n";
    }
  }
  return x + "  </game>\n";
}

bool on_existing(const rm_gamelist_entry_t *e, void *) {
  if (e->is_folder) return true;
  std::string p = e->path;
  if (p.compare(0, 2, "./") == 0) p = p.substr(2);
  // Kept as written: re-escaped from the parsed fields.
  std::string x = "  <game>\n    <path>./" + xml_escape(p) + "</path>\n";
  auto add = [&](const char *tag, const char *v) {
    if (*v) x += std::string("    <") + tag + ">" + xml_escape(v) + "</" + tag + ">\n";
  };
  add("name", e->name);
  add("developer", e->developer);
  add("publisher", e->publisher);
  add("genre", e->genre);
  add("players", e->players);
  add("releasedate", e->releasedate);
  g_xml[p] = x + "  </game>\n";
  return true;
}

bool write_xml() {
  std::string path = g_media + "/scraped.xml", part = path + ".part";
  FILE *f = fopen(part.c_str(), "w");
  if (!f) return false;
  fputs("<?xml version=\"1.0\"?>\n<!-- Written by Retro Metro's scraper (libretro-database). -->\n<gameList>\n", f);
  for (auto &kv : g_xml) fputs(kv.second.c_str(), f);
  fputs("</gameList>\n", f);
  bool ok = fclose(f) == 0;
  remove(path.c_str());
  return ok && rename(part.c_str(), path.c_str()) == 0;
}

// Thumbnails replace &*/:`<>?\| in the name with '_'.
std::string thumb_url(const char *system, const char *kind, const std::string &name) {
  std::string repo = system, file = name;
  for (char &c : repo)
    if (c == ' ') c = '_';
  for (char &c : file)
    if (strchr("&*/:`<>?\\|", c)) c = '_';
  std::vector<char> er(repo.size() * 3 + 1), ef(file.size() * 3 + 8);
  rm_http_escape(repo.c_str(), false, er.data(), er.size());
  rm_http_escape((file + ".png").c_str(), false, ef.data(), ef.size());
  return std::string(ART_URL) + er.data() + "/master/" + kind + "/" + ef.data();
}

// Whether a file is a picture (PNG or JPEG), not a link's text or an error page.
bool is_picture(const std::string &path) {
  FILE *f = fopen(path.c_str(), "rb");
  if (!f) return false;
  unsigned char m[4] = {0};
  size_t n = fread(m, 1, 4, f);
  fclose(f);
  return n == 4 && ((m[0] == 0x89 && m[1] == 'P' && m[2] == 'N' && m[3] == 'G') || (m[0] == 0xFF && m[1] == 0xD8));
}

// A picture into path. Some thumbnails are symlinks in the repo, which GitHub
// serves as the name of the real file ("Donkey Kong Country (USA).png"):
// that one is fetched instead, from beside it.
bool download_art(const std::string &url, const std::string &path, char *err, size_t cap) {
  std::string u = url;
  for (int hops = 0; hops < 3; hops++) {
    int status = 0;
    if (!download(u, path, &status, err, cap)) {
      if (status != 404) printf("scrape: %s: %s\n", u.c_str(), err);
      return false;
    }
    if (is_picture(path)) return true;
    std::string target;
    if (FILE *f = fopen(path.c_str(), "rb")) {
      char buf[256];
      size_t n = fread(buf, 1, sizeof(buf), f);
      fclose(f);
      if (n < sizeof(buf)) target.assign(buf, n);
    }
    remove(path.c_str());
    while (!target.empty() && (target.back() == '\n' || target.back() == '\r')) target.pop_back();
    if (target.empty() || target.find('/') != std::string::npos || target.find("..") != std::string::npos) break;
    std::vector<char> et(target.size() * 3 + 1);
    rm_http_escape(target.c_str(), false, et.data(), et.size());
    u = u.substr(0, u.rfind('/') + 1) + et.data();
  }
  snprintf(err, cap, "not a picture");
  return false;
}

// A picture by the game's name, or if there's none (404) by that name with
// its last tag dropped, one at a time, down to one tag (the region):
// libretro's database and its thumbnails don't always agree ("Space
// Invaders (Japan) (En)" in the one, "Space Invaders (Japan).png" in the other).
bool download_named(const char *system, const char *kind, const std::string &name, const std::string &path,
                    char *err, size_t cap) {
  std::string n = name;
  for (;;) {
    if (download_art(thumb_url(system, kind, n), path, err, cap)) return true;
    if (strncmp(err, "HTTP 404", 8) != 0) return false;
    size_t end = n.find_last_not_of(' ');
    if (end == std::string::npos || (n[end] != ')' && n[end] != ']')) return false;
    size_t at = n.rfind(n[end] == ')' ? '(' : '[', end);
    if (at == std::string::npos) return false;
    std::string shorter = n.substr(0, at);
    while (!shorter.empty() && shorter.back() == ' ') shorter.pop_back();
    if (shorter.find('(') == std::string::npos) return false;  // keep at least the region
    n = shorter;
  }
}

// ---- Box art by a looser name ----
// When nothing's found by name, the system's whole list of box art names
// (one request, GitHub's tree API) is searched with punctuation and case
// ignored ("Cyber-Core" = "Cyber Core", "You Are" = "You are"), and the
// thumbnails' combined names split ("Columns _ Shapes and Columns (USA...)"
// is Columns too).

// Letters and digits only, lower case; other UTF-8 bytes kept.
std::string title_key(const std::string &s) {
  std::string k;
  for (unsigned char c : s)
    if (isalnum(c)) k += (char)tolower(c);
    else if (c >= 0x80) k += (char)c;
  return k;
}

// "Foo (USA) (En) [!]" -> "Foo" and {"(USA)", "(En)", "[!]"}.
void split_name(const std::string &n, std::string &title, std::vector<std::string> &tags) {
  size_t p = n.find_first_of("([");
  title = n.substr(0, p);
  while (!title.empty() && title.back() == ' ') title.pop_back();
  tags.clear();
  while (p != std::string::npos) {
    size_t e = n.find(n[p] == '(' ? ')' : ']', p);
    if (e == std::string::npos) break;
    tags.push_back(n.substr(p, e - p + 1));
    p = n.find_first_of("([", e);
  }
}

bool load_boxarts(const char *system) {
  if (g_boxarts_tried) return !g_boxarts.empty();
  g_boxarts_tried = true;
  status("Reading the list of box art...");
  std::string repo = system;
  for (char &c : repo)
    if (c == ' ') c = '_';
  std::vector<char> er(repo.size() * 3 + 1);
  rm_http_escape(repo.c_str(), false, er.data(), er.size());
  std::string url = std::string(LIST_URL) + er.data() + "/git/trees/master:Named_Boxarts";
  std::string path = g_root + "/retro_metro/scraper/boxarts.json";
  char err[96] = "";
  if (!download(url, path, nullptr, err, sizeof(err))) {
    printf("scrape: %s: %s\n", url.c_str(), err);
    return false;
  }
  // A piece at a time: NES's list is 5 MB, and reading it whole (a string
  // doubling to 8 MB) ran the board out of memory.
  static const char KEY[] = "\"path\":\"";
  const size_t KEY_LEN = sizeof(KEY) - 1;
  if (FILE *f = fopen(path.c_str(), "rb")) {
    std::string text;
    char buf[4096];
    bool more = true;
    while (more) {
      size_t n = fread(buf, 1, sizeof(buf), f);
      more = n > 0;
      text.append(buf, n);
      size_t keep = std::string::npos;  // where the part still to read starts
      for (size_t p = text.find(KEY); p != std::string::npos; p = text.find(KEY, p)) {
        size_t at = p;
        p += KEY_LEN;
        std::string name;
        bool ok = true, closed = false;
        for (; p < text.size(); p++) {
          if (text[p] == '"') { closed = true; break; }
          if (text[p] != '\\') { name += text[p]; continue; }
          if (++p >= text.size()) break;
          if (text[p] == 'u') ok = false;  // rare; such a name is skipped
          else name += text[p];           // \" \\ \/
        }
        if (!closed && more) { keep = at; break; }  // cut off: finish it with the next piece
        keep = p;
        if (ok && name.size() > 4 && strcasecmp(name.c_str() + name.size() - 4, ".png") == 0)
          g_boxarts.push_back(name.substr(0, name.size() - 4));
      }
      // No name left unfinished: keep just enough to catch a key cut in two.
      if (keep == std::string::npos) keep = text.size() > KEY_LEN ? text.size() - KEY_LEN : 0;
      text.erase(0, keep);
    }
    fclose(f);
  }
  remove(path.c_str());
  printf("scrape: %u box art names for %s\n", (unsigned)g_boxarts.size(), system);
  return !g_boxarts.empty();
}

// The listed name nearest to any of names, or "": same title (or one of a
// combined name's), then the most tags in common, no betas, protos, hacks...
std::string closest_boxart(const std::vector<std::string> &names) {
  std::vector<std::pair<std::string, std::vector<std::string>>> want;
  for (const std::string &n : names) {
    std::string t;
    std::vector<std::string> tags;
    split_name(n, t, tags);
    std::string k = title_key(t);
    if (!k.empty()) want.push_back({k, tags});
  }
  static const char *BAD[] = {"Beta", "Proto", "Demo", "Sample", "Hack", "Pirate", "Unl", "Aftermarket", "Virtual Console"};
  std::string best;
  int best_score = -1000000;
  std::string title;
  std::vector<std::string> tags;
  for (const std::string &cand : g_boxarts) {
    split_name(cand, title, tags);
    std::vector<std::string> keys = {title_key(title)};
    if (title.find(" _ ") != std::string::npos) {
      size_t a = 0, b;
      do {
        b = title.find(" _ ", a);
        keys.push_back(title_key(title.substr(a, b == std::string::npos ? b : b - a)));
        a = b + 3;
      } while (b != std::string::npos);
    }
    for (const auto &w : want) {
      bool same = false;
      for (const std::string &k : keys) same = same || k == w.first;
      if (!same) continue;
      int score = keys[0] == w.first ? 1 : 0;
      for (const std::string &t : tags) {
        bool shared = false;
        for (const std::string &u : w.second) shared = shared || strcasecmp(t.c_str(), u.c_str()) == 0;
        score += shared ? 10 : -3;
        for (const char *bad : BAD) if (strstr(t.c_str(), bad)) score -= 50;
        if (t[0] == '[') score -= 50;
      }
      if (score > best_score) best_score = score, best = cand;
    }
  }
  return best;
}

// A picture already there (and not a link's text from before).
bool have_art(const std::string &base) {
  return is_picture(base + ".png") || is_picture(base + ".jpg");
}

// ---- Steps ----

void end_job(const char *why) {
  g_phase = IDLE;
  g_jobs.clear();
  g_games.clear();
  g_xml.clear();
  std::lock_guard<std::mutex> l(g_mu);
  g_st.running = false;
  snprintf(g_st.message, sizeof(g_st.message), "%s", why);
  g_st.game[0] = 0;
  g_st.seq++;
}

void next_system() {
  g_sys++;
  g_phase = g_sys < g_jobs.size() ? START_SYSTEM : IDLE;
  if (g_phase == IDLE) {
    char m[96];
    std::string what = g_jobs.size() == 1 ? g_run_name : std::to_string(g_jobs.size()) + " systems";
    if (g_run_done)
      snprintf(m, sizeof(m), "Last run, %s: found %u of %u games", what.c_str(), (unsigned)g_run_found, (unsigned)g_run_done);
    else snprintf(m, sizeof(m), "Last run, %s: nothing new to scrape", what.c_str());
    end_job(m);
  }
}

}  // namespace

void rm_scrape_begin(const char *root) {
  g_root = root ? root : "";
  crc_init();
}

bool rm_scrape_supported(const char *system_id) { return system_id && libretro_name(system_id); }

void rm_scrape_add_system(const char *system_id, const char *name, const char *dir) {
  std::lock_guard<std::mutex> l(g_mu);
  if (g_st.running || !rm_scrape_supported(system_id)) return;
  g_build.push_back(SysJob{system_id, name ? name : system_id, dir ? dir : "", {}});
}

void rm_scrape_add_game(const char *rel_path) {
  std::lock_guard<std::mutex> l(g_mu);
  if (g_st.running || g_build.empty() || !rel_path) return;
  g_build.back().games.push_back(rel_path);
}

void rm_scrape_start(bool redo) {
  std::lock_guard<std::mutex> l(g_mu);
  if (g_st.running || g_build.empty()) return;
  g_redo = redo;
  g_stop = false;
  g_st.running = true;
  g_st.message[0] = 0;
  g_st.seq++;
  g_start = true;
}

void rm_scrape_stop(void) { g_stop = true; }
void rm_scrape_pause(bool paused) { g_paused = paused; }
void rm_scrape_set_titles(bool titles) { g_titles = titles; }

void rm_scrape_get(rm_scrape_status_t *out) {
  std::lock_guard<std::mutex> l(g_mu);
  *out = g_st;
  out->paused = g_paused;
  out->update_waiting = g_finished;
}

bool rm_scrape_take_finished(void) { return g_finished.exchange(false); }

bool rm_scrape_step(void) {
  if (g_start.exchange(false)) {
    std::lock_guard<std::mutex> l(g_mu);
    g_jobs.swap(g_build);
    g_build.clear();
    g_sys = 0;
    g_run_done = g_run_found = 0;
    g_run_name = g_jobs.empty() ? "" : g_jobs[0].name;
    g_phase = START_SYSTEM;
  }
  if (g_phase == IDLE || g_paused) return false;
  if (g_stop && g_phase != FINISH_SYSTEM) {
    if (g_phase >= ART) g_phase = FINISH_SYSTEM;  // keep what's been found
    else return end_job("Stopped"), true;
  }
  SysJob &job = g_jobs[g_sys];
  const char *lib = libretro_name(job.id), *thumbs = thumbs_name(job.id);
  char err[96] = "";

  switch (g_phase) {
    case START_SYSTEM: {
      g_games.clear();
      g_xml.clear();
      g_media = job.dir + "/media";
      g_boxarts.clear();
      g_boxarts_tried = false;
      g_arcade = job.id == "arcade";
      std::string existing = g_media + "/scraped.xml";
      if (exists(existing)) rm_gamelist_parse(existing.c_str(), on_existing, nullptr);
      // Games deleted since (their ROM is gone): dropped from scraped.xml.
      bool dropped = false;
      for (auto it = g_xml.begin(); it != g_xml.end();) {
        if (exists(job.dir + "/" + it->first)) {
          ++it;
        } else {
          it = g_xml.erase(it);
          dropped = true;
        }
      }
      for (auto &rel : job.games) {
        // Done before, unless its box art is missing (or was a link's text): tried again.
        if (!g_redo && g_xml.count(rel) && have_art(g_media + "/covers/" + stem(rel))) continue;
        Game g;
        g.rel = rel;
        g_games.push_back(g);
      }
      {
        std::lock_guard<std::mutex> l(g_mu);
        snprintf(g_st.system, sizeof(g_st.system), "%s", job.name.c_str());
        g_st.done = g_st.found = 0;
        g_st.total = (uint32_t)g_games.size();
        g_st.systems_left = (uint32_t)(g_jobs.size() - g_sys - 1);
        g_st.seq++;
      }
      if (g_games.empty()) {
        if (dropped && !write_xml()) message("Couldn't write scraped.xml");
        return next_system(), true;
      }
      g_phase = DATABASE;
      return true;
    }
    case DATABASE: {
      std::string dir = g_root + "/retro_metro/scraper", db = dir + "/" + lib + ".rdb";
      if (!exists(db)) {
        status("Downloading the game database...");
        mkdirs(dir);
        std::vector<char> esc(strlen(lib) * 3 + 8);
        rm_http_escape((std::string(lib) + ".rdb").c_str(), false, esc.data(), esc.size());
        if (!download(std::string(DB_URL) + esc.data(), db, nullptr, err, sizeof(err))) {
          char m[96];
          snprintf(m, sizeof(m), "Couldn't get the database: %s", err);
          return end_job(m), true;
        }
      }
      g_i = 0;
      g_phase = CRCS;
      return true;
    }
    case CRCS: {
      Game &g = g_games[g_i];
      status(("Checking " + stem(g.rel)).c_str());
      rom_crcs(job.dir + "/" + g.rel, g.crc);
      if (++g_i >= g_games.size()) g_phase = MATCH;
      return true;
    }
    case MATCH:
      status("Looking the games up...");
      match_database(g_root + "/retro_metro/scraper/" + lib + ".rdb");
      mkdirs(g_media + "/covers");
      mkdirs(g_media + "/screenshots");
      g_i = 0;
      g_phase = ART;
      return true;
    case ART: {
      Game &g = g_games[g_i];
      std::string name = g.meta.known ? g.meta.name : stem(g.rel);
      status(display_name(name).c_str());
      // By the file's name first: dropping its tags one at a time comes to name.
      std::string look = g.meta.art_name.empty() ? name : g.meta.art_name;
      std::string base = g_media + "/covers/" + stem(g.rel);
      if (!g_redo && have_art(base)) g.art = true;
      else g.art = download_named(thumbs, "Named_Boxarts", look, base + ".png", err, sizeof(err));
      // MAME's list is too long to fetch; arcade names come straight from the set.
      if (!g.art && !g_arcade && strncmp(err, "HTTP 404", 8) == 0 && load_boxarts(thumbs)) {
        std::string alt = closest_boxart({look, name, stem(g.rel)});
        if (!alt.empty() && alt != look && alt != name && download_art(thumb_url(thumbs, "Named_Boxarts", alt), base + ".png", err, sizeof(err))) {
          g.art = true;
          g.thumb = alt;
        }
      }
      g_phase = SHOT;
      return true;
    }
    case SHOT: {
      Game &g = g_games[g_i];
      std::string name = !g.thumb.empty()               ? g.thumb
                         : !g.meta.art_name.empty()      ? g.meta.art_name
                         : g.meta.known                  ? g.meta.name
                                                         : stem(g.rel);
      std::string base = g_media + "/screenshots/" + stem(g.rel);
      if (!g_redo && have_art(base)) {
        g.shot = true;
      } else {
        const char *first = g_titles ? "Named_Titles" : "Named_Snaps", *second = g_titles ? "Named_Snaps" : "Named_Titles";
        g.shot = download_named(thumbs, first, name, base + ".png", err, sizeof(err)) ||
                 download_named(thumbs, second, name, base + ".png", err, sizeof(err));
      }
      g_xml[g.rel] = game_xml(g);
      bool found = g.meta.known || g.art || g.shot;
      g_run_done++;
      if (found) g_run_found++;
      status(nullptr, true, found);
      g_phase = ++g_i < g_games.size() ? ART : FINISH_SYSTEM;
      return true;
    }
    case FINISH_SYSTEM: {
      if (!write_xml()) message("Couldn't write scraped.xml");
      g_finished = true;
      if (g_stop) return end_job("Stopped"), true;
      next_system();
      return true;
    }
    case IDLE:
      break;
  }
  return false;
}
