// The client's stale-update gate (net_stale_gate.h): a backlog is dropped
// until it is fresh, and an estimate that is itself wrong is given up on,
// whatever its size.
//
// Build and run: see TESTING.md (one g++ line, no game objects).

#include "net_stale_gate.h"

#include <cstdio>

static int failures = 0;
#define CHECK(cond)                                                    \
  do {                                                                 \
    if (!(cond)) {                                                     \
      std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);      \
      failures++;                                                      \
    }                                                                  \
  } while (0)

// Feed `n` items a constant `behind` stale. Returns how many were dropped
// before one was taken as the new anchor, or -1 if none ever was.
static int drops_until_reanchor(NetStaleGate &g, int behind, int n) {
  for (int i = 0; i < n; i++) {
    NetStaleGate::Verdict v = g.judge(behind);
    if (v == NetStaleGate::Wedged) { g.accepted(); return i; }
    CHECK(v == NetStaleGate::Stale);
  }
  return -1;
}

int main() {
  // Fresh items apply and never start a streak, at the tolerance too.
  {
    NetStaleGate g;
    CHECK(g.judge(0) == NetStaleGate::Fresh);
    CHECK(g.judge(-500) == NetStaleGate::Fresh);
    CHECK(g.judge(NetStaleGate::TOLERANCE_MS) == NetStaleGate::Fresh);
    CHECK(g.streak == 0);
    CHECK(g.judge(NetStaleGate::TOLERANCE_MS + 1) == NetStaleGate::Stale);
    CHECK(g.streak == 1);
    CHECK(g.judge(0) == NetStaleGate::Fresh);
    CHECK(g.streak == 0);
  }

  // The field case: a 2.2 s stall counted twice left every item ~2300 ms
  // behind, in step with real time. The old hatch answered only under
  // 1000 ms and this never recovered.
  {
    NetStaleGate g;
    CHECK(drops_until_reanchor(g, 2300, 1000) == NetStaleGate::WINDOW);
    CHECK(g.judge(0) == NetStaleGate::Fresh);  // anchored: back to normal
  }
  // Any size, and with the arrival jitter a real link adds.
  {
    NetStaleGate g;
    CHECK(drops_until_reanchor(g, 60000, 1000) == NetStaleGate::WINDOW);
    NetStaleGate j;
    int taken = -1;
    for (int i = 0; i < 200 && taken < 0; i++) {
      int behind = 2300 + ((i * 37) % 81) - 40;  // +-40 ms
      if (j.judge(behind) == NetStaleGate::Wedged) taken = i;
    }
    CHECK(taken == NetStaleGate::WINDOW);
  }
  // A mild constant offset still recovers after one window, as before.
  {
    NetStaleGate g;
    CHECK(drops_until_reanchor(g, 200, 1000) == NetStaleGate::WINDOW);
  }

  // A real backlog: 5 s of 10 Hz deltas in a burst. Every stale one is
  // dropped and the first fresh one applies; no mid-backlog item is ever
  // taken as an anchor (that would paint the world 2 s in the past).
  {
    NetStaleGate g;
    int dropped = 0;
    bool wedged = false, fresh = false;
    for (int behind = 4900; behind >= 0 && !fresh; behind -= 100) {
      NetStaleGate::Verdict v = g.judge(behind);
      if (v == NetStaleGate::Wedged) wedged = true;
      else if (v == NetStaleGate::Stale) dropped++;
      else fresh = true;
    }
    CHECK(!wedged);
    CHECK(fresh);
    CHECK(dropped == 48);  // 4900 .. 200; 100 is inside the tolerance
  }
  // The old hatch took the first item under 1000 ms once 30 had dropped,
  // i.e. the middle of a long backlog. A draining one is left to drain.
  {
    NetStaleGate g;
    bool wedged = false;
    for (int behind = 3900; behind > NetStaleGate::TOLERANCE_MS; behind -= 100)
      if (g.judge(behind) == NetStaleGate::Wedged) wedged = true;
    CHECK(!wedged);
  }

  // A backlog on top of a wrong estimate: it drains down to the offset and
  // sits there. The hatch looks at the last window, not the whole streak,
  // so the earlier shrinking does not hide the wedge.
  {
    NetStaleGate g;
    int taken = -1, i = 0;
    for (int behind = 5200; behind > 2200; behind -= 100, i++)
      CHECK(g.judge(behind) == NetStaleGate::Stale);
    for (int k = 0; k < 200 && taken < 0; k++, i++)
      if (g.judge(2200) == NetStaleGate::Wedged) taken = k;
    CHECK(taken >= 0);
    CHECK(taken <= 2 * NetStaleGate::WINDOW);
  }

  // A drain slower than the convergence bar is a wedge too: the link is
  // delivering in step with real time, and waiting will not catch it up.
  {
    NetStaleGate g;
    int taken = -1;
    for (int i = 0; i < 200 && taken < 0; i++)
      if (g.judge(3000 - i * 2) == NetStaleGate::Wedged) taken = i;
    CHECK(taken == NetStaleGate::WINDOW);
  }

  if (failures) {
    std::printf("net_stale_gate_test: %d FAILED\n", failures);
    return 1;
  }
  std::printf("net_stale_gate_test: ok\n");
  return 0;
}
