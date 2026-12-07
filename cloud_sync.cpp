#include "cloud_sync.h"

#include <SDL.h>
#include <cstdio>
#include <string>

// The storage switch (cloud_sync.h) is shared by every backend: only a
// console port installs one, so it lives outside the no-op guard below.
namespace CloudSync {
namespace {
bool (*g_switch_pending)() = nullptr;
void (*g_switch_apply)() = nullptr;
}  // namespace
void set_storage_switch(bool (*pending)(), void (*apply)()) {
  g_switch_pending = pending;
  g_switch_apply = apply;
}
namespace {
// Test hook (Linux, e2e): with NEWTONIA_TEST_ACCOUNT_DIR=<dir> beside
// NEWTONIA_TEST_ACCOUNT, picking SWITCH PROFILE queues a storage switch
// that swaps XDG_DATA_HOME (what SDL_GetPrefPath resolves through) between
// its launch value and <dir>, so one process can show two owners' files.
bool g_test_switch = false;
void test_switch_apply() {
  static std::string other;
  if (other.empty()) {
    const char *d = SDL_getenv("NEWTONIA_TEST_ACCOUNT_DIR");
    other = d ? d : "";
  }
  const char *cur = SDL_getenv("XDG_DATA_HOME");
  std::string was = cur ? cur : "";
  SDL_setenv("XDG_DATA_HOME", other.c_str(), 1);
  SDL_Log("storage switch (test hook): now %s", other.c_str());
  other = was;
  g_test_switch = false;
}
}  // namespace
bool storage_switch_pending() {
  if (g_switch_pending && g_switch_apply) return g_switch_pending();
  // Test hook: NEWTONIA_TEST_ACCOUNT_TRIGGER=<file> queues the same switch
  // when that file appears (and removes it) — a platform's player change
  // arrives on its own time, whatever screen the menu is on.
  static const char *trigger = SDL_getenv("NEWTONIA_TEST_ACCOUNT_TRIGGER");
  if (trigger && trigger[0] && !g_test_switch &&
      SDL_getenv("NEWTONIA_TEST_ACCOUNT_DIR") && remove(trigger) == 0)
    g_test_switch = true;
  return g_test_switch;
}
void switch_storage() {
  if (g_switch_apply) g_switch_apply();
  else if (g_test_switch) test_switch_apply();
}
namespace {
bool (*g_save_hold)() = nullptr;
const char *(*g_save_hold_notice)() = nullptr;
bool (*g_save_hold_cancel)(bool) = nullptr;
// Test hook: NEWTONIA_TEST_SAVE_HOLD=<file> holds while that file exists,
// and NEWTONIA_TEST_SAVE_HOLD_CANCEL=1 makes that hold one the player can
// give up (cancelling removes the file).
const char *test_hold_probe() {
  static const char *probe = SDL_getenv("NEWTONIA_TEST_SAVE_HOLD");
  return (probe && probe[0]) ? probe : nullptr;
}
bool test_hold_cancel(bool commit) {
  static const char *on = SDL_getenv("NEWTONIA_TEST_SAVE_HOLD_CANCEL");
  if (!on || on[0] != '1' || !test_hold_probe()) return false;
  if (commit) remove(test_hold_probe());
  return true;
}
}  // namespace
void set_save_hold(bool (*held)(), const char *(*notice)(),
                   bool (*cancel)(bool)) {
  g_save_hold = held;
  g_save_hold_notice = notice;
  g_save_hold_cancel = cancel;
}
bool save_hold_can_cancel() {
  if (!port_save_hold()) return false;
  if (g_save_hold) return g_save_hold_cancel && g_save_hold_cancel(false);
  return test_hold_cancel(false);
}
bool save_hold_cancel() {
  if (!save_hold_can_cancel()) return false;
  return g_save_hold ? g_save_hold_cancel(true) : test_hold_cancel(true);
}
const char *save_hold_notice() {
  if (g_save_hold_notice && port_save_hold()) {
    const char *text = g_save_hold_notice();
    if (text && text[0]) return text;
  }
  return "checking cloud save";
}
bool port_save_hold() {
  if (g_save_hold) return g_save_hold();
  const char *probe = test_hold_probe();
  if (!probe) return false;
  FILE *f = fopen(probe, "rb");
  if (f) fclose(f);
  return f != nullptr;
}
bool save_hold_pending() { return first_sync_pending() || port_save_hold(); }
namespace {
const char *(*g_storage_owner)() = nullptr;
}  // namespace
void set_storage_owner(const char *(*owner)()) { g_storage_owner = owner; }
std::string storage_owner() {
  const char *s = nullptr;
  if (g_storage_owner) s = g_storage_owner();
  // The test hook's two owners are its two directories.
  else if (SDL_getenv("NEWTONIA_TEST_ACCOUNT_DIR")) s = SDL_getenv("XDG_DATA_HOME");
  return s ? s : "";
}
namespace {
bool (*g_account_offered)() = nullptr;
void (*g_account_request)() = nullptr;
// Test hook: NEWTONIA_TEST_ACCOUNT="text" shows the SWITCH PROFILE row and
// the who-is-playing line with that text on a build with no platform
// behind them (screenshot, e2e); picking the row logs, and with
// NEWTONIA_TEST_ACCOUNT_DIR also moves the storage (above).
const char *test_account() {
  static const char *v = SDL_getenv("NEWTONIA_TEST_ACCOUNT");
  return v && v[0] ? v : nullptr;
}
}  // namespace
void set_account_switch(bool (*offered)(), void (*request)()) {
  g_account_offered = offered;
  g_account_request = request;
}
bool account_switch_offered() {
  if (g_account_offered && g_account_request) return g_account_offered();
  return test_account() != nullptr;
}
void request_account_switch() {
  if (g_account_offered && g_account_request) {
    if (g_account_offered()) g_account_request();
  } else if (test_account()) {
    SDL_Log("account switch requested (test hook)");
    const char *d = SDL_getenv("NEWTONIA_TEST_ACCOUNT_DIR");
    if (d && d[0]) g_test_switch = true;
  }
}
namespace {
const char *(*g_account_label)() = nullptr;
}  // namespace
void set_account_label(const char *(*label)()) { g_account_label = label; }
const char *account_label() {
  const char *s = g_account_label ? g_account_label() : test_account();
  return s ? s : "";
}
}  // namespace CloudSync

// No-op backend for every build without a cloud store. iOS supplies the
// real one in ios_cloud_sync.mm and Android in android_cloud_sync.cpp (both
// builds compile this file too, hence the guard).
#if !defined(__IOS__) && !(defined(__ANDROID__) && defined(PLAY_GAMES_BUILD))

#include <SDL.h>
#include <cstdlib>

namespace CloudSync {
void init() {}
// Test hook: NEWTONIA_TEST_CLOUD_HOLD_MS=N holds the menu's game rows for
// N ms after the first ask, as an Android launch waiting on Play Games
// would, so a desktop run can show it (screenshot, e2e).
bool first_sync_pending() {
  static int hold_ms = -1;
  static Uint32 start = 0;
  if (hold_ms < 0) {
    const char *v = SDL_getenv("NEWTONIA_TEST_CLOUD_HOLD_MS");
    hold_ms = v ? atoi(v) : 0;
    if (hold_ms < 0) hold_ms = 0;
    start = SDL_GetTicks();
  }
  return hold_ms > 0 && SDL_GetTicks() - start < (Uint32)hold_ms;
}
bool poll() { return false; }
uint32_t local_generation() { return 0; }
void local_written(File) {}
void app_background() {}
void app_foreground() {}
}  // namespace CloudSync

#endif
