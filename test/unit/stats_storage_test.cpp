// Stats across a change of owner (cloud_sync.h's storage switch): the menu
// flushes, the save location moves to another player's, and
// Stats::storage_changed() must start from THEIR file. A batch the flush
// could not write is reported, kept while the location stands, and never
// carried over to the next owner.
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

static void owner(const std::string &root) {
    CHECK(setenv("XDG_DATA_HOME", root.c_str(), 1) == 0);
}

int main() {
    char tmpl[] = "/tmp/newtonia-stats-test.XXXXXX";
    const char *base = mkdtemp(tmpl);
    CHECK(base);
    const std::string a = std::string(base) + "/a", b = std::string(base) + "/b";
    CHECK(mkdir(a.c_str(), 0755) == 0 && mkdir(b.c_str(), 0755) == 0);

    // Player A plays: a nova writes through, three kills wait in the batch.
    owner(a);
    Stats::storage_changed();
    CHECK(!Stats::any());
    Stats::add_nova();
    CHECK(Stats::flush());  // nothing pending is a success
    for (int i = 0; i < 3; i++) Stats::add_kill();
    CHECK(Stats::lifetime_kills() == 3);

    // A's file cannot be replaced: a directory sits where the atomic
    // writer's temporary sibling goes.
    char *pref = SDL_GetPrefPath("cc.gfm", "newtonia");
    CHECK(pref);
    const std::string a_file = std::string(pref) + "stats.dat";
    SDL_free(pref);
    const std::string blocker = a_file + "." + std::to_string((long)getpid()) + ".tmp";
    CHECK(mkdir(blocker.c_str(), 0755) == 0);
    CHECK(!Stats::flush());                  // reported...
    CHECK(Stats::lifetime_kills() == 3);     // ...and kept for a retry
    CHECK(!Stats::flush());

    // The location moves to player B anyway. B starts from B's file (none):
    // nothing of A's is in memory, and nothing of A's is written for B.
    owner(b);
    Stats::storage_changed();
    CHECK(!Stats::any());
    CHECK(Stats::lifetime_kills() == 0 && Stats::novas_detonated() == 0);
    CHECK(Stats::flush());
    pref = SDL_GetPrefPath("cc.gfm", "newtonia");
    CHECK(pref);
    const std::string b_file = std::string(pref) + "stats.dat";
    SDL_free(pref);
    CHECK(access(b_file.c_str(), F_OK) != 0);  // B has not played: no file
    Stats::add_ship_kill();
    CHECK(Stats::flush());
    CHECK(Stats::ship_kills() == 1 && Stats::lifetime_kills() == 0);

    // Back to A: the nova that was written is there, the lost batch is not,
    // and B's ship kill did not come along.
    CHECK(rmdir(blocker.c_str()) == 0);
    owner(a);
    Stats::storage_changed();
    CHECK(Stats::novas_detonated() == 1);
    CHECK(Stats::lifetime_kills() == 0 && Stats::ship_kills() == 0);

    // And B's file holds only B's.
    owner(b);
    Stats::storage_changed();
    CHECK(Stats::ship_kills() == 1 && Stats::novas_detonated() == 0);

    // A batch that does write before the move stays with its owner.
    owner(a);
    Stats::storage_changed();
    for (int i = 0; i < 4; i++) Stats::add_kill();
    CHECK(Stats::flush());
    owner(b);
    Stats::storage_changed();
    CHECK(Stats::lifetime_kills() == 0);
    owner(a);
    Stats::storage_changed();
    CHECK(Stats::lifetime_kills() == 4);

    printf("stats_storage_test: all checks passed\n");
    return 0;
}
