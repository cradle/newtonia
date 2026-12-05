#include "web_fs.h"
#include "stats.h"
#include "atomic_file.h"
#include "cloud_sync.h"
#include <SDL.h>
#include <string>
#include <cstdio>
#include <vector>

#ifdef __EMSCRIPTEN__
#include <emscripten.h>
#endif

// stats.dat lives in the SDL pref path (the "Roaming" category) alongside
// highscore.dat and savegame.dat. Same forward-compatibility convention as
// savegame.dat: only ever APPEND fields, gated on version at read time, so a
// v1 file loads under any future version with the new fields defaulted.
// When a SaveStorage abstraction lands (xbox/PORT_PLAN.md), this module's
// file I/O moves behind it unchanged. On Steam this file IS in the depot's
// Auto-Cloud patterns (with savegame.dat and highscore.dat — the only three
// files that roam; ACHIEVEMENTS.md §4, CLAUDE.md "Steam Cloud"), so
// lifetime stats persist across installs and machines.

static const char *ST_ORG  = "cc.gfm";
static const char *ST_APP  = "newtonia";
static const char *ST_FILE = "stats.dat";

static const uint32_t ST_MAGIC   = 0x4E575354;  // "NWST"
// Newest layout this reader UNDERSTANDS (v2 appended shots_fired; v3 the
// ship-kills..novas block — stats.h). The DISK stamp stays 1 forever:
// shipped v1 readers reject any newer version and truncate-rewrite, so a
// bumped stamp meant one branch-switch (or Steam Auto-Cloud sync to an
// older install) zero-wiped the whole file, kills and specials_7 progress
// included. Stamping 1 keeps a downgrade reading — and preserving — the
// v1 fields; its rewrite drops only the appended counters. Appended
// fields are read by fread success (EOF just leaves defaults), which is
// why the format must stay strictly append-only.
static const uint16_t ST_VERSION      = 3;
static const uint16_t ST_DISK_VERSION = 1;

// Batch kill increments so heavy combat doesn't hit the disk (and, on web,
// IndexedDB) on every kill. The save/game-over paths call flush(), so at most
// a few seconds of kills are ever at risk. Shots batch coarser: an automatic
// discharges ~10/s, so the kill cadence would write every second.
static const uint32_t KILLS_PER_WRITE = 10;
static const uint32_t SHOTS_PER_WRITE = 50;

namespace {

bool     loaded = false;
bool     dirty = false;
uint32_t unsaved_kills = 0;
uint32_t unsaved_shots = 0;
uint32_t play_ms_accum = 0;       // sub-second remainder, memory only
uint32_t unsaved_play_seconds = 0;

uint32_t kills = 0;
uint32_t special_mask = 0;
uint32_t shots = 0;
uint32_t shipk = 0;
uint32_t death_count = 0;
uint32_t games = 0;
uint32_t best_level = 0;
uint32_t play_secs = 0;
uint32_t secondaries = 0;
uint32_t novas = 0;

// What the file held when it was last read or written, so the part of the
// counters above that is NOT on disk can be told apart from the part that
// is (Stats::storage_leaving parks exactly that part).
struct Counters {
  uint32_t kills, special_mask, shots, shipk, death_count, games, best_level,
           play_secs, secondaries, novas;
};
Counters on_disk = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0};

Counters current() {
  Counters c = {kills, special_mask, shots, shipk, death_count, games,
                best_level, play_secs, secondaries, novas};
  return c;
}

// Changes an owner's storage would not take, kept for that owner until the
// storage is theirs again (storage_leaving / storage_changed). The additive
// counters are differences; the mask and the best level are whole values.
struct Parked {
  std::string owner;
  Counters d;
};
std::vector<Parked> parked;

std::string stats_path() {
  char *dir = SDL_GetPrefPath(ST_ORG, ST_APP);
  if (!dir) return "";
  std::string path = std::string(dir) + ST_FILE;
  SDL_free(dir);
  return path;
}

void load() {
  if (loaded) return;
  loaded = true;
  std::string path = stats_path();
  if (path.empty()) return;
  FILE *f = fopen(path.c_str(), "rb");
  if (!f) return;
  uint32_t magic = 0;
  uint16_t version = 0;
  if (fread(&magic, sizeof(magic), 1, f) == 1 && magic == ST_MAGIC &&
      fread(&version, sizeof(version), 1, f) == 1 &&
      version >= 1 && version <= ST_VERSION) {
    uint32_t v = 0;
    if (fread(&v, sizeof(v), 1, f) == 1) kills = v;
    if (fread(&v, sizeof(v), 1, f) == 1) special_mask = v;
    // Appended fields, by fread success rather than the version stamp
    // (the stamp stays 1 on disk — see ST_DISK_VERSION): a shorter file
    // just stops early and the later defaults stand.
    if (fread(&v, sizeof(v), 1, f) == 1) shots = v;        // v2
    if (fread(&v, sizeof(v), 1, f) == 1) shipk = v;        // v3...
    if (fread(&v, sizeof(v), 1, f) == 1) death_count = v;
    if (fread(&v, sizeof(v), 1, f) == 1) games = v;
    if (fread(&v, sizeof(v), 1, f) == 1) best_level = v;
    if (fread(&v, sizeof(v), 1, f) == 1) play_secs = v;
    if (fread(&v, sizeof(v), 1, f) == 1) secondaries = v;
    if (fread(&v, sizeof(v), 1, f) == 1) novas = v;
  }
  fclose(f);
  on_disk = current();
}

bool save() {
  std::string path = stats_path();
  if (path.empty()) return false;
  // AtomicFile: the reader takes the trailing fields by fread success, so
  // a truncated stats.dat is indistinguishable from an older one — every
  // counter past the cut silently reads as zero, and Auto-Cloud roams that
  // to every install. The write therefore lands complete or not at all,
  // and a failure (a full disk surfaces at close) keeps `dirty` and the
  // pending counters for the next flush instead of dropping them.
  bool ok = AtomicFile::write(path, [](FILE *f) {
    return fwrite(&ST_MAGIC, sizeof(ST_MAGIC), 1, f) == 1
        && fwrite(&ST_DISK_VERSION, sizeof(ST_DISK_VERSION), 1, f) == 1
        && fwrite(&kills, sizeof(kills), 1, f) == 1
        && fwrite(&special_mask, sizeof(special_mask), 1, f) == 1
        && fwrite(&shots, sizeof(shots), 1, f) == 1
        && fwrite(&shipk, sizeof(shipk), 1, f) == 1
        && fwrite(&death_count, sizeof(death_count), 1, f) == 1
        && fwrite(&games, sizeof(games), 1, f) == 1
        && fwrite(&best_level, sizeof(best_level), 1, f) == 1
        && fwrite(&play_secs, sizeof(play_secs), 1, f) == 1
        && fwrite(&secondaries, sizeof(secondaries), 1, f) == 1
        && fwrite(&novas, sizeof(novas), 1, f) == 1;
  }, "stats");
  if (!ok) return false;
  on_disk = current();
  dirty = false;
  unsaved_kills = 0;
  unsaved_shots = 0;
  unsaved_play_seconds = 0;
  // Persist to IndexedDB so the stats survive a page refresh.
  web_fs_sync("stats");
  CloudSync::local_written(CloudSync::STATS);
  return true;
}

} // namespace

namespace Stats {

uint32_t lifetime_kills()    { load(); return kills; }
uint32_t special_kill_mask() { load(); return special_mask; }
uint32_t shots_fired()       { load(); return shots; }
uint32_t ship_kills()        { load(); return shipk; }
uint32_t deaths()            { load(); return death_count; }
uint32_t games_played()      { load(); return games; }
uint32_t highest_level()     { load(); return best_level; }
uint32_t play_seconds()      { load(); return play_secs; }
uint32_t secondaries_used()  { load(); return secondaries; }
uint32_t novas_detonated()   { load(); return novas; }
bool any() {
  load();
  return kills || shots || shipk || death_count || games || best_level ||
         play_secs || secondaries || novas || special_mask;
}

void add_kill() {
  load();
  kills++;
  unsaved_kills++;
  dirty = true;
  if (unsaved_kills >= KILLS_PER_WRITE) save();
}

void add_shot() {
  load();
  shots++;
  unsaved_shots++;
  dirty = true;
  if (unsaved_shots >= SHOTS_PER_WRITE) save();
}

void note_special_kill(Special s) {
  load();
  uint32_t bit = 1u << (int)s;
  if (special_mask & bit) return;
  special_mask |= bit;
  dirty = true;
  save();  // first kill of a type is rare — write through immediately
}

// Bursty counters mark dirty and ride the next batched save or flush()
// (station waves land ship kills in clusters; secondaries follow combat).
void add_ship_kill()      { load(); shipk++;       dirty = true; }
void add_secondary_used() { load(); secondaries++; dirty = true; }

// Rare events write through, like note_special_kill.
// (dirty first: a write that fails must still be pending for flush().)
void add_death()       { load(); death_count++; dirty = true; save(); }
void add_game_played() { load(); games++;       dirty = true; save(); }
void add_nova()        { load(); novas++;       dirty = true; save(); }

void note_level_reached(uint32_t displayed_level) {
  load();
  if (displayed_level <= best_level) return;
  best_level = displayed_level;
  dirty = true;
  save();  // a new personal best is rare — write through
}

void add_play_time(int ms) {
  if (ms <= 0) return;
  load();
  play_ms_accum += (uint32_t)ms;
  if (play_ms_accum < 1000) return;
  play_secs += play_ms_accum / 1000;
  unsaved_play_seconds += play_ms_accum / 1000;
  play_ms_accum %= 1000;
  dirty = true;
  // A quiet cruise can go minutes without a kill- or shot-triggered save;
  // don't let more than a minute of time ride on the next flush.
  if (unsaved_play_seconds >= 60) save();
}

bool flush() {
  return !dirty || save();
}

void reload() {
  // Bank anything pending first: the file must be at least as far along as
  // memory before memory is replaced by it. The cloud merge only ever
  // raises counters, so a field the file lacks keeps its in-memory value.
  flush();
  loaded = false;
  load();
}

bool storage_leaving(const std::string &owner) {
  if (!loaded) return true;
  if (flush()) return true;
  // The write did not land. What the file lacks stays with this owner, in
  // memory, until their storage is back; the counters it does hold are
  // read again from it then, so only the difference is kept.
  Counters c = current();
  Parked *p = nullptr;
  for (size_t i = 0; i < parked.size(); i++)
    if (parked[i].owner == owner) p = &parked[i];
  if (!p) {
    Parked fresh = {owner, {0, 0, 0, 0, 0, 0, 0, 0, 0, 0}};
    parked.push_back(fresh);
    p = &parked.back();
  }
  p->d.kills        += c.kills - on_disk.kills;
  p->d.shots        += c.shots - on_disk.shots;
  p->d.shipk        += c.shipk - on_disk.shipk;
  p->d.death_count  += c.death_count - on_disk.death_count;
  p->d.games        += c.games - on_disk.games;
  p->d.play_secs    += c.play_secs - on_disk.play_secs;
  p->d.secondaries  += c.secondaries - on_disk.secondaries;
  p->d.novas        += c.novas - on_disk.novas;
  p->d.special_mask |= c.special_mask;
  if (c.best_level > p->d.best_level) p->d.best_level = c.best_level;
  SDL_Log("stats: not written before the storage moved; kept for their "
          "owner (%u kills, %u shots)", (unsigned)p->d.kills,
          (unsigned)p->d.shots);
  // Nothing is pending against the storage that comes next.
  dirty = false;
  unsaved_kills = unsaved_shots = unsaved_play_seconds = 0;
  return false;
}

void storage_changed(const std::string &owner) {
  // Unlike reload(), nothing in memory survives: these were the previous
  // owner's counters, and a field the new file lacks is zero for them.
  dirty = false;
  unsaved_kills = unsaved_shots = unsaved_play_seconds = 0;
  play_ms_accum = 0;
  kills = special_mask = shots = shipk = death_count = games = 0;
  best_level = play_secs = secondaries = novas = 0;
  on_disk = current();
  loaded = false;
  load();
  // Changes this owner's storage refused earlier come back on top of
  // whatever the file holds now, and are written at once; a write that
  // fails again leaves them pending like any other batch.
  for (size_t i = 0; i < parked.size(); i++) {
    if (parked[i].owner != owner) continue;
    const Counters d = parked[i].d;
    parked.erase(parked.begin() + i);
    kills += d.kills;             shots += d.shots;
    shipk += d.shipk;             death_count += d.death_count;
    games += d.games;             play_secs += d.play_secs;
    secondaries += d.secondaries; novas += d.novas;
    special_mask |= d.special_mask;
    if (d.best_level > best_level) best_level = d.best_level;
    dirty = true;
    bool ok = save();
    SDL_Log("stats: changes kept for this owner are back%s",
            ok ? " and written" : "; the write is still pending");
    break;
  }
}

} // namespace Stats
