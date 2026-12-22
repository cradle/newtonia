#ifndef NET_STALE_GATE_H
#define NET_STALE_GATE_H

// The client's stale-update gate (GLGame::net_client_poll): which of the
// host's deltas and keyframes to drop because they describe a past this
// machine has already extrapolated beyond. Pure logic, header-only, so
// test/unit/net_stale_gate_test.cpp can drive it without a game.
//
// `behind` is this machine's estimate of the host clock minus the item's
// own host clock stamp. A backlog after a network stall arrives in a burst,
// oldest first, and is dropped item by item until one is fresh: its
// staleness shrinks by about one send interval per item.
//
// The estimate itself can be wrong, though, and then nothing is ever fresh.
// It is the host clock of the last accepted item plus local running time
// since, so local time counted that the anchor already covered puts it
// ahead for good: every item after that reads the same amount stale, in
// step with real time, and the remote world is dead-reckoned until the
// player rejoins. The hatch below tells the two apart by whether the
// staleness is SHRINKING, not by its size. It used to answer only under
// 1000 ms, so a 2.2 s main-thread stall counted twice by the desktop entry
// point never recovered (field, 2026-12-22: 188 straight drops at "2300 ms
// behind" over 19 s; a 0.97 s one the night before recovered after 3 s).
struct NetStaleGate {
  enum {
    // An item this far behind the estimate still applies (arrival jitter).
    TOLERANCE_MS = 120,
    // Straight drops between looks at whether the staleness is shrinking.
    WINDOW = 30,
    // A backlog being drained closes at least this much per WINDOW (a burst
    // of 10 Hz items closes ~3000); less is a constant offset, which no
    // amount of waiting fixes.
    CONVERGE_MS = 250
  };

  enum Verdict {
    Fresh,   // apply it
    Stale,   // drop it
    Wedged   // the estimate is off: apply it, as the new anchor
  };

  int streak;  // straight drops so far
  int mark;    // staleness at the start of the current window

  NetStaleGate() : streak(0), mark(0) {}

  Verdict judge(int behind) {
    if (behind <= TOLERANCE_MS) {
      streak = 0;
      return Fresh;
    }
    if (streak == 0) {
      mark = behind;
    } else if (streak % WINDOW == 0) {
      if (behind > mark - CONVERGE_MS) return Wedged;  // caller reads streak
      mark = behind;
    }
    streak++;
    return Stale;
  }

  // The caller applied an item (Fresh or Wedged) and re-anchored on it.
  void accepted() { streak = 0; }
};

#endif
