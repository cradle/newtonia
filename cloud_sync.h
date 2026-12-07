#pragma once
#include <string>
#include <cstdint>

// Cloud sync of the three files that roam — savegame.dat, stats.dat and
// highscore.dat, exactly the set Steam Auto-Cloud carries (CLAUDE.md
// "Steam Cloud"). Replays, preferences and the online/netplay files stay on
// the device: replays are megabytes, and the rest describe the device.
//
// Two backends: iOS (ios_cloud_sync.mm, the iCloud key-value store) and
// Android (android_cloud_sync.cpp, a Play Games saved game), sharing one
// merge driver (cloud_sync_core.h); cloud_sync.cpp is the no-op everywhere
// else, so the writers call these
// hooks unconditionally, like web_fs_sync. The game keeps reading and
// writing its plain files: the backend merges the cloud copy INTO those
// files (never the other way round mid-write), so no reader changes.
//
// Merge rules (cloud_sync_merge.h, unit-tested):
//   highscore.dat — the higher score wins.
//   stats.dat     — per counter the higher value, the special-kill mask
//                   OR'd. Counters only ever grow, so max never loses a
//                   device's progress to another's older copy (two devices
//                   played apart keep the larger total, not the sum).
//   savegame.dat  — one run in progress: the newest write wins, deletes
//                   included (a game over on one device must not resurrect
//                   the run on another), by a wall-clock stamp per write.
namespace CloudSync {

enum File { SAVEGAME = 0, STATS = 1, HIGHSCORE = 2 };

// Start the backend and merge the cloud copy into the local files. Call
// before anything reads them (before the first Menu is built).
void init();

// Once per frame: applies changes another device pushed since the last
// call. Returns true when a local file changed, so a screen that cached a
// value (the menu's CONTINUE row, the high score) can re-read it.
bool poll();

// A counter bumped every time poll()/init() changed a local file; screens
// compare it to the value they last saw.
uint32_t local_generation();

// True while the backend is still waiting on this launch's first cloud
// copy, so the local savegame may be stale. The menu holds the rows that
// start or load a solo run until it turns false: a NEW GAME picked before
// a restored device's copy landed was stamped newer than the cloud's run
// and replaced it everywhere. Only Android waits on the network at launch
// (iOS merges iCloud's local copy in init); it turns false for good when
// the first copy arrives, when the first attempt fails (offline, signed
// out, no Saved Games access), or CLOUD_HOLD_MS after init, so a sign-in
// that hangs never keeps the player out.
bool first_sync_pending();
const unsigned CLOUD_HOLD_MS = 5000;

// A port's own reason to hold those rows. A platform whose roaming files
// belong to a signed-in player knows a second window in which the files on
// screen are not yet that player's: after the player changes and until
// their storage has been found (or the search has given up). It installs
// `held`, and the menu holds the same rows with the same notice while it
// says yes, and with them the rows that start an online game (RESUME
// HOSTING, ONLINE): the launch hold is about a stale local copy, this one
// about whose files they are. The callback must turn false by itself: the
// menu sets no cap on it. save_hold_pending() is what the menu asks: the
// launch hold above or this one; port_save_hold() is this one alone.
// Shared by every backend; main thread only.
// `notice` (optional) words the line under the held rows while the port's
// hold is on, for a hold that is not about a cloud copy (looking for a
// signed-in player, say); NULL from it, or no callback, keeps the usual
// "checking cloud save". save_hold_notice() is the line to draw.
// `cancel` (optional) lets the player end the port's hold by hand, for a
// hold with nothing certain at its end (waiting for a sign-in that may
// never come): cancel(false) asks whether the hold can be given up right
// now, cancel(true) gives it up, and each returns whether it can or did.
// The menu draws how under the notice while save_hold_can_cancel(), and
// its Back on the top level calls save_hold_cancel() before anything else.
void set_save_hold(bool (*held)(), const char *(*notice)() = nullptr,
                   bool (*cancel)(bool commit) = nullptr);
bool port_save_hold();
bool save_hold_pending();
const char *save_hold_notice();
bool save_hold_can_cancel();
bool save_hold_cancel();

// After a successful local write (or, for SAVEGAME, a delete): push it.
void local_written(File f);

// App lifecycle: flush on the way out, re-check on the way back.
void app_background();
void app_foreground();

// Storage that moves while the game runs. On a console the roaming files
// live in a folder that belongs to the signed-in player, so a player who
// signs in after launch (or signs out) changes which files are "the" save,
// high score and stats. The platform installs two callbacks: pending()
// says a move is waiting, apply() makes it. The menu asks only while its
// top-level list is showing with nothing else open — the one point where
// no game holds the files and nothing read from them is half on screen —
// then flushes stats before the move and re-reads everything after it, so
// a game in progress always finishes on the files it started with. While
// a move is pending the menu starts nothing from what is on screen (it is
// the outgoing owner's): their replay list, stats screen and "New game?"
// question are closed, and a confirm is dropped until the move is made. With
// nothing installed (every build but the console port) both are no-ops.
// Shared by every backend; main thread only.
void set_storage_switch(bool (*pending)(), void (*apply)());
bool storage_switch_pending();
void switch_storage();
// Whose files the storage holds right now: the platform's stable name for
// that player ("" for the device's own, signed-out files, and on every
// build with nothing installed). Asked before and after switch_storage(),
// so a stats batch the outgoing owner's storage refused can wait for that
// owner instead of being lost or written to someone else's file
// (Stats::storage_leaving). Never shown and never sent anywhere.
void set_storage_owner(const char *(*owner)());
std::string storage_owner();

// The account switch, for a platform whose rules want the player able to
// change who is playing from inside the game. While `offered` says yes the
// menu shows a SWITCH PROFILE row, and picking it calls `request`: the
// platform shows its own account picker and, when another player is picked,
// moves the files through the storage switch above. Offered only on the
// menu, so no game is running when the player changes. With nothing
// installed the row never shows. Main thread only.
void set_account_switch(bool (*offered)(), void (*request)());
bool account_switch_offered();
void request_account_switch();

// Who is playing, for a platform that must show it before anything is
// saved for them: a short line the menu draws above the copyright on its
// top level (the attract screen included). "" or nothing installed draws
// nothing. The text is the platform's, in glyphs Typer has.
void set_account_label(const char *(*label)());
const char *account_label();

}  // namespace CloudSync
