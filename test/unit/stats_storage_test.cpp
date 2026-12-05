// Stats across a change of owner (cloud_sync.h's storage switch): the menu
// calls Stats::storage_leaving(owner), the save location moves to another
// player's, and Stats::storage_changed(owner) must start from THEIR file.
// A batch the outgoing owner's storage refused is kept under that owner's
// name, never written to anyone else's file, and added back and written
// when the storage is theirs again.
//
// Linux only: the pref path is steered with XDG_DATA_HOME, which
// SDL_GetPrefPath reads on every call.
#include "../../stats.h"
#include <SDL.h>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <sys/stat.h>
#include <unistd.h>

void web_fs_sync(const char *) {}

#define CHECK(c) do { if (!(c)) { fprintf(stderr, "FAILED %s:%d: %s\n", __FILE__, __LINE__, #c); exit(1); } } while (0)

// Move from one owner's files to another's, the way the menu does.
// Returns what storage_leaving said (false = the outgoing write failed).
static std::string g_owner;
static bool move_to(const std::string &root) {
    bool written = Stats::storage_leaving(g_owner);
    CHECK(setenv("XDG_DATA_HOME", root.c_str(), 1) == 0);
    g_owner = root;
    Stats::storage_changed(g_owner);
    return written;
}

static std::string stats_file() {
    char *pref = SDL_GetPrefPath("cc.gfm", "newtonia");
    CHECK(pref);
    std::string f = std::string(pref) + "stats.dat";
    SDL_free(pref);
    return f;
}

int main() {
    char tmpl[] = "/tmp/newtonia-stats-test.XXXXXX";
    const char *base = mkdtemp(tmpl);
    CHECK(base);
    const std::string a = std::string(base) + "/a", b = std::string(base) + "/b";
    CHECK(mkdir(a.c_str(), 0755) == 0 && mkdir(b.c_str(), 0755) == 0);

    // Player A plays: a nova writes through, three kills wait in the batch.
    CHECK(move_to(a));
    CHECK(!Stats::any());
    Stats::add_nova();
    CHECK(Stats::flush());  // nothing pending is a success
    for (int i = 0; i < 3; i++) Stats::add_kill();
    CHECK(Stats::lifetime_kills() == 3);

    // A's file cannot be replaced: a directory sits where the atomic
    // writer's temporary sibling goes. A death is a write-through counter:
    // its failed write has to stay pending too.
    const std::string a_file = stats_file();
    const std::string blocker = a_file + "." + std::to_string((long)getpid()) + ".tmp";
    CHECK(mkdir(blocker.c_str(), 0755) == 0);
    CHECK(!Stats::flush());                  // reported...
    CHECK(Stats::lifetime_kills() == 3);     // ...and kept for a retry
    Stats::add_death();
    CHECK(!Stats::flush());

    // The location moves to player B at once. B starts from B's file
    // (none): nothing of A's is in memory, and nothing of A's is written
    // for B.
    CHECK(!move_to(b));                      // A's batch did not land
    CHECK(!Stats::any());
    CHECK(Stats::lifetime_kills() == 0 && Stats::novas_detonated() == 0);
    CHECK(Stats::flush());
    const std::string b_file = stats_file();
    CHECK(access(b_file.c_str(), F_OK) != 0);  // B has not played: no file
    Stats::add_ship_kill();
    CHECK(Stats::flush());
    CHECK(Stats::ship_kills() == 1 && Stats::lifetime_kills() == 0);

    // A comes back while the storage is STILL refusing writes: the kept
    // batch is A's again in memory, and stays pending.
    CHECK(move_to(a));
    CHECK(Stats::novas_detonated() == 1);
    CHECK(Stats::lifetime_kills() == 3 && Stats::deaths() == 1);
    CHECK(Stats::ship_kills() == 0);         // B's did not come along
    CHECK(!Stats::flush());
    Stats::add_kill();                       // and A plays on

    // Away and back once more, the storage writable this time: everything
    // A earned lands in A's file, once.
    CHECK(!move_to(b));
    CHECK(Stats::ship_kills() == 1 && Stats::lifetime_kills() == 0);
    CHECK(rmdir(blocker.c_str()) == 0);
    CHECK(move_to(a));
    CHECK(Stats::lifetime_kills() == 4 && Stats::deaths() == 1);
    CHECK(Stats::novas_detonated() == 1);
    CHECK(Stats::flush());                   // nothing left pending
    CHECK(access(a_file.c_str(), F_OK) == 0);

    // Re-read from disk alone (nothing is kept for anyone now): A's file
    // holds all of it, B's only B's, and a second visit adds nothing twice.
    CHECK(move_to(b));
    CHECK(Stats::ship_kills() == 1 && Stats::lifetime_kills() == 0 &&
          Stats::deaths() == 0 && Stats::novas_detonated() == 0);
    CHECK(move_to(a));
    CHECK(Stats::lifetime_kills() == 4 && Stats::deaths() == 1 &&
          Stats::novas_detonated() == 1 && Stats::ship_kills() == 0);

    // A batch that does write before the move stays with its owner.
    for (int i = 0; i < 4; i++) Stats::add_kill();
    CHECK(move_to(b));
    CHECK(Stats::lifetime_kills() == 0);
    CHECK(move_to(a));
    CHECK(Stats::lifetime_kills() == 8);

    printf("stats_storage_test: all checks passed\n");
    return 0;
}
