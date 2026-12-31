// UI chrome for the Newtonia web port.
// Handles fullscreen, mute, and on-screen touch controls.
// Compiled to main.js via tsc and loaded after the Emscripten script.

declare const Module: {
  setStatus(text: string): void;
  onRuntimeInitialized?: () => void;
};

// Shared store routing (web/site/store_route.js — one file for the store
// ids, device sniff, and ANDROID_PUBLIC flag; shell.html loads it before
// this script, and `make web` copies it into /play so the off-domain
// itch.io deploy carries it). Declared possibly-undefined: if that script
// failed to load, the game-over banner simply offers no store link.
declare const NewtoniaStore: undefined | {
  ANDROID_PUBLIC: boolean;
  STEAM_APPID: string;
  APP_STORE_URL: string;
  isIOS: boolean;
  isAndroid: boolean;
  steamStoreUrl(utmSource: string, utmCampaign: string): string;
  playStoreUrl(referrer: string): string;
};

// Aggregate web control intent, never raw keys, pointer coordinates or pad IDs.
// No GA calls from input handlers: one small summary per 30 seconds, plus exit.
function createControlAnalytics(query: (key: number) => number, enabled = true) {
  const counts: Record<string, number> = Object.create(null);
  const held = new Set<string>();
  // Bit order shared with GLShip::control_analytics / GLGame::control_analytics.
  const actions = ['move', 'fire', 'secondary', 'boost', 'teleport', 'pause',
    'weapon_cycle', 'camera'];
  const specials: Record<string, number> = { ArrowLeft: 228, ArrowUp: 229,
    ArrowRight: 230, ArrowDown: 231, Enter: 13, Escape: 27, Tab: 9,
    Backspace: 8, F1: 129, F4: 132, F8: 136, F11: 139 };
  const punctuation: Record<number, number> = { 59: 59, 61: 61, 173: 45,
    186: 59, 187: 61, 188: 44, 189: 45, 190: 46, 191: 47, 192: 96,
    219: 91, 220: 92, 221: 93, 222: 39 };
  const keyCode = (e: KeyboardEvent): number => {
    // SDL 2.32.10 Emscripten_MapKeyCode uses the DOM legacy keyCode table,
    // not the physical code's US letter. Keep code only for held identity.
    // https://github.com/libsdl-org/SDL/blob/release-2.32.10/src/video/emscripten/SDL_emscriptenevents.c
    if (e.location === 3) return 0; // SDL keypad symbols are not forwarded by web_main.
    if (e.keyCode >= 65 && e.keyCode <= 90) return e.keyCode + 32;
    if (e.keyCode >= 48 && e.keyCode <= 57) return e.keyCode;
    if (punctuation[e.keyCode]) return punctuation[e.keyCode];
    // Mirror web_main.cpp's plain ASCII and SDLK -> GLUT special-key mapping.
    if (e.key.length === 1) {
      const key = e.key.toLowerCase().charCodeAt(0);
      return key < 128 ? key : 0;
    }
    return specials[e.key] || 0;
  };
  let joystick = false;
  let firstSent = false;
  let lastFlush = performance.now();
  const safeQuery = (key: number) => {
    try { return query(key); } catch { return -1; }
  };
  const focused = () => enabled && !document.hidden && document.hasFocus();
  const allowed = () => focused() && safeQuery(0) >= 0;
  const add = (name: string) => { counts[name] = Math.min(1000000, (counts[name] || 0) + 1); };
  const addMask = (mask: number, source?: string) => {
    if (mask <= 0) return;
    for (let i = 0; i < actions.length; i++) if (mask & (1 << i)) add(actions[i]);
    if (source) add(source);
  };
  const flush = () => {
    if (!Object.keys(counts).length) return;
    const w = window as any;
    // Retain the bounded counters until the tag loads; never queue at its stub.
    try {
      if (typeof w.gtag !== 'function' || !w.newtoniaAnalyticsReady) return;
      const data = { ...counts };
      for (const key of Object.keys(counts)) delete counts[key];
      if (!firstSent) {
        w.gtag('event', 'game_controls_used');
        firstSent = true;
      }
      w.gtag('event', 'game_controls_summary', data);
    } catch { /* Analytics failure must not interrupt controls or lifecycle. */ }
  };
  const reset = () => { held.clear(); joystick = false; };
  window.addEventListener('keydown', (e: KeyboardEvent) => {
    if (e.repeat || e.ctrlKey || e.metaKey || e.altKey ||
        (e as KeyboardEvent & { newtoniaControlContinuation?: boolean }).newtoniaControlContinuation) return;
    const key = keyCode(e);
    if (!key || !focused()) return;
    const mask = safeQuery(key);
    if (mask <= 0) return;
    const id = (e.isTrusted ? 'keyboard:' + (e.code || key) : 'touch:' + key);
    // Each synthetic down represents a touch action; deferred keyup must
    // not merge rapid taps. Physical keys still need held/repeat suppression.
    if (e.isTrusted) {
      if (held.has(id)) return;
      held.add(id);
    }
    addMask(mask, e.isTrusted ? 'keyboard_presses' : 'touch_presses');
  }, { passive: true });
  window.addEventListener('keyup', (e: KeyboardEvent) => {
    const key = keyCode(e);
    held.delete(e.isTrusted ? 'keyboard:' + (e.code || key) : 'touch:' + key);
  }, { passive: true });
  window.addEventListener('blur', reset);
  document.addEventListener('visibilitychange', () => {
    if (document.hidden) { reset(); flush(); lastFlush = performance.now(); }
  });
  window.addEventListener('pagehide', () => { reset(); flush(); });
  window.addEventListener('newtonia-analytics-ready', flush);
  // Sample controller activity at 4 Hz, not on every rendering frame. Short
  // taps may be missed: these are activity samples, NOT button-press counts.
  window.setInterval(() => {
    if (performance.now() - lastFlush >= 30000) {
      flush(); lastFlush = performance.now();
    }
    if (!allowed()) return;
    try {
      const pads = navigator.getGamepads?.();
      if (pads) for (let i = 0; i < Math.min(pads.length, 4); i++) {
        const pad = pads[i];
        if (pad?.connected && (pad.buttons.some(b => b.pressed) ||
            (pad.mapping === 'standard' && pad.axes.slice(0, 4).some(a => Math.abs(a) > 0.25)))) {
          add('gamepad_active_samples');
          break;
        }
      }
    } catch { /* Gamepad API can be restricted in embedded builds. */ }
  }, 250);
  return {
    joystick(nx: number, ny: number) {
      const active = Math.abs(nx) > 0.15 || Math.abs(ny) > 0.15;
      if (active && !joystick && allowed()) addMask(1, 'touch_presses');
      joystick = active;
    },
    direct(mask: number, touch = true) {
      // C++ has already checked the live game/action, including pause resume.
      // Keep the independent hostname/replay and document gates here.
      if (!focused()) return;
      // Semantic pause transitions have no inferred device/source counter.
      addMask(mask, touch ? 'touch_presses' : undefined);
    },
  };
}
// END control analytics

(function () {
  const canvas = document.getElementById("canvas") as HTMLCanvasElement;
  const fsBtn = document.getElementById("fullscreen-btn") as HTMLButtonElement;
  const muteBtn = document.getElementById("mute-btn") as HTMLButtonElement;

  // ---- Universal join link (?code=) ----
  // A shared https://newtonia.metonymous.com/join?code=XXXX link that fell
  // through to the web game (no native app installed, or a desktop browser)
  // lands here with the room code in the query string. Hand it to the wasm
  // module once its runtime is up (Module._web_accept_invite is exported),
  // then scrub ?code= from the URL so a refresh doesn't rejoin. Menu::tick
  // polls Invites::poll_accepted_invite and jumps into the lobby as a joiner.
  (function handleJoinCode() {
    const code = new URLSearchParams(window.location.search).get("code");
    if (!code) return;
    const m = Module as any;
    let tries = 0;
    const deliver = () => {
      if (m.ccall && m._web_accept_invite) {
        m.ccall("web_accept_invite", null, ["string"], [code]);
        const clean = window.location.pathname + window.location.hash;
        window.history.replaceState({}, "", clean);
        return;
      }
      if (tries++ < 200) setTimeout(deliver, 50);  // ~10 s of runtime warmup
    };
    deliver();
  })();

  // ---- Leaderboard watch link (?replay=<season>/<run_id>) ----
  // A WATCH link on the site's /leaderboard/ page opens the game with
  // ?replay=. Download the blob from the board worker's public /replay/
  // endpoint, then hand the bytes to the wasm module once its runtime and
  // IDBFS are up (web_watch_replay stages download.nrp and Menu::tick
  // starts the ordinary downloaded-replay playback). The param is kept in
  // the URL — the link is a shareable, refresh-to-rewatch view.
  (function handleReplayLink() {
    const q = new URLSearchParams(window.location.search);
    const spec = q.get("replay");
    if (!spec) return;
    // <season>/<run_id>: season is the header's stamp (printable ASCII, no
    // space/slash/backslash, <= 23 chars — the worker re-validates), run_id
    // decimal. Split first, then validate each part — a class-based test on
    // the whole spec would let a stray extra slash through.
    const parts = spec.split("/");
    if (parts.length !== 2) return;
    const [season, run] = parts;
    // Dot segments are printable ASCII, so the class test alone lets `..`
    // through, and encodeURIComponent does not escape `.` — the fetch URL
    // then normalises to a different path on the worker (same origin, so
    // never an SSRF, but it should not be attempted at all).
    if (!/^[!-~]{1,23}$/.test(season) || season.indexOf("\\") !== -1 ||
        season === "." || season === ".." ||
        !/^[0-9]{1,20}$/.test(run)) return;
    const host = q.get("board") === "beta"
        ? "https://newtonia-board-beta.gfmcc.workers.dev"
        : "https://newtonia-board.gfmcc.workers.dev";
    // The reader's own web ceiling (REPLAY.md). Bounding the download
    // matters for more than politeness: the body is materialised three
    // times over (JS ArrayBuffer, the wasm heap copy, then the MEMFS file),
    // wasm memory never shrinks once grown, and an unbounded body is what
    // makes a failed _malloc reachable at all.
    const MAX_REPLAY_BYTES = 48 * 1024 * 1024;
    const tooBig = () => {
      alert("That replay is too large for the web build to play.");
    };
    fetch(`${host}/replay/${encodeURIComponent(season)}/${run}.nrp`)
      .then((r) => {
        if (!r.ok) throw new Error(`HTTP ${r.status}`);
        // Content-Length can lie or be absent (and says nothing about the
        // DECOMPRESSED size), so this is only an early out — the real
        // check is on the decoded bytes below.
        const declared = Number(r.headers.get("content-length"));
        if (declared > MAX_REPLAY_BYTES) {
          tooBig();
          return null;
        }
        return r.arrayBuffer();
      })
      .then((buf) => {
        if (!buf) return;               // already refused above
        const bytes = new Uint8Array(buf);
        if (!bytes.length || bytes.length > MAX_REPLAY_BYTES) {
          tooBig();
          return;
        }
        const m = Module as any;
        let tries = 0;
        const retry = () => {
          if (tries++ < 600) setTimeout(deliver, 100); // ~60 s of warmup
        };
        const deliver = () => {
          if (!(m._web_watch_replay && m._malloc && m._free && m.HEAPU8))
            return retry();
          // Readiness probe that costs no allocation. web_watch_replay
          // answers 0 for "IDBFS still mounting" BEFORE it validates its
          // arguments, and -1 for "ready, bad arguments" after — so a null
          // call distinguishes the two. Retrying the real call instead
          // re-malloc'd and re-copied the whole blob every 100 ms (~9.6 GB
          // of memcpy across a full retry budget).
          if (m._web_watch_replay(0, 0) === 0) return retry();
          let ptr = 0;
          try {
            ptr = m._malloc(bytes.length);
            // A failed allocation returns 0 in this build (ABORTING_MALLOC
            // is off), and set(bytes, 0) would write the blob over wasm
            // address 0 — smashing the static data segments and trapping
            // the game loop every frame thereafter.
            if (!ptr) {
              tooBig();
              return;
            }
            // Read HEAPU8 *after* the malloc, never before: a growth
            // detaches the old buffer and emscripten installs a fresh view
            // on Module. Hoisting this into a variable above the malloc is
            // the obvious refactor and it silently breaks the copy.
            m.HEAPU8.set(bytes, ptr);
            if (m._web_watch_replay(ptr, bytes.length) < 0)
              alert("This replay can't be played by the current web build " +
                    "(it was recorded by a different game version).");
          } catch (e) {
            // Past the first setTimeout this runs outside the promise
            // chain, so without catching here the failure would surface as
            // an uncaught page error and the user would see nothing.
            console.warn("[newtonia] replay hand-off failed:", e);
            alert("This replay could not be loaded.");
          } finally {
            if (ptr) m._free(ptr);
          }
        };
        deliver();
      })
      .catch((e) => {
        console.warn("[newtonia] replay download failed:", e);
        alert("Replay download failed — it may have dropped off the leaderboard.");
      });
  })();

  // ---- Fullscreen ----
  function toggleFullscreen() {
    if (!document.fullscreenElement) {
      const container = document.getElementById("game-container")!;
      container.requestFullscreen().catch(() => {
        // Fallback: fullscreen just the canvas
        canvas.requestFullscreen?.();
      });
      fsBtn.textContent = "⛶";
    } else {
      document.exitFullscreen();
      fsBtn.textContent = "⛶";
    }
  }

  fsBtn.addEventListener("click", toggleFullscreen);

  // The "F" key toggles fullscreen, matching the desktop builds. This must be
  // handled here in a real DOM key event (a valid user gesture) rather than
  // forwarded through the SDL event queue, which the browser rejects for
  // requestFullscreen(). The game has no action bound to "f", so letting the
  // event continue on to the canvas/SDL is harmless.
  window.addEventListener("keydown", (e) => {
    if ((e.key === "f" || e.key === "F") && !e.repeat &&
        !e.ctrlKey && !e.metaKey && !e.altKey) {
      toggleFullscreen();
    }
  });

  document.addEventListener("fullscreenchange", () => {
    fsBtn.title = document.fullscreenElement ? "Exit fullscreen" : "Fullscreen";
    canvas.style.cursor = document.fullscreenElement ? "none" : "";
  });

  // ---- Mute ----
  // We use AudioContext.suspend/resume to silence all SDL2_mixer output.
  // Emscripten's SDL2 port calls ctx.resume() on every user gesture to comply
  // with browser autoplay policy, which would immediately undo a suspend-based
  // mute. To prevent that, we replace ctx.resume with a no-op while muted and
  // restore it when the user unmutes.
  let muted = false;
  let audioCtx: AudioContext | null = null;

  function getAudioContext(): AudioContext | null {
    // SDL2/Emscripten exposes its AudioContext at window.SDL.audioContext.
    // We also check window._newtAudioCtx, which is set by the AudioContext
    // constructor intercept in shell.html (covers the case where the context
    // was created before SDL exports it, or on alternate Emscripten builds).
    const w = window as Window & {
      SDL?: { audioContext?: AudioContext };
      _newtAudioCtx?: AudioContext;
    };
    return w.SDL?.audioContext ?? w._newtAudioCtx ?? null;
  }

  muteBtn.addEventListener("click", () => {
    muted = !muted;
    muteBtn.textContent = muted ? "🔇" : "🔊";
    muteBtn.title = muted ? "Unmute" : "Mute";

    // Lazily capture context; covers clicking mute before audio has started.
    if (!audioCtx) audioCtx = getAudioContext();

    if (audioCtx) {
      if (muted) {
        audioCtx.suspend();
        // Block SDL2/browser from resuming while muted.
        if (!(audioCtx as any)._origResume) {
          (audioCtx as any)._origResume = audioCtx.resume.bind(audioCtx);
          audioCtx.resume = () => Promise.resolve();
        }
      } else {
        const orig = (audioCtx as any)._origResume as (() => Promise<void>) | undefined;
        if (orig) {
          audioCtx.resume = orig;
          delete (audioCtx as any)._origResume;
        }
        audioCtx.resume();
      }
    }
  });

  // ---- On-screen touch controls ----
  // Left half: floating analog joystick that calls Module._web_touch_joystick(nx, ny).
  // Right half: large circular action buttons with press-state visual feedback.
  // Multi-touch is supported — joystick and action buttons track independent fingers.

  const TOUCH_MEDIA = window.matchMedia("(pointer: coarse)");

  // Extend Module type to include our exported C functions.
  type ModuleEx = typeof Module & {
    _web_touch_joystick?(nx: number, ny: number): void;
    _web_menu_tap?(nx: number, ny: number): void;
  };

  function callTouchJoystick(nx: number, ny: number): void {
    controlAnalytics.joystick(nx, ny);
    (Module as ModuleEx)._web_touch_joystick?.(nx, ny);
  }

  // Module-level refs so setMenuMode can show/hide them.
  let _circleButtonEls: HTMLElement[] = [];
  let _menuOverlay: HTMLElement | null = null;
  let _joyPlaceholderEls: HTMLElement[] = [];
  let _positionJoyPlaceholder: (() => void) | null = null;
  let _inMenuMode = true;
  // Do not mix local testing or leaderboard replay controls into live play.
  const trackControls = window.location.hostname === "newtonia.metonymous.com" &&
      !new URLSearchParams(window.location.search).has("replay");
  const controlAnalytics = createControlAnalytics((key) => {
    if (!trackControls) return -1;
    return (Module as any)._web_control_analytics?.(key) ?? -1;
  }, trackControls);
  (window as any).newtoniaRecordTouchControl = (mask: number, touch = true) => controlAnalytics.direct(mask, touch);
  // The mine button only exists while the local ship has a secondary
  // equipped — C++ pushes changes via EM_ASM (glgame.cpp GLGame::tick),
  // the same bridge setMenuMode rides. Starts false: a fresh ship has no
  // secondary until a pickup grants one.
  let _mineAvailable = false;
  // One-handed input (Preferences::touch_one_hand, pushed at startup from
  // web_main.cpp and on options close from Menu::close_options): the whole
  // screen is one joystick resting centred just below the ship, taps fire
  // the primary and a long press the secondary; the shoot circle never
  // shows, while the secondary/boost/teleport circles ride an arc on the
  // far side of the latest joystick base. Mirrors the native gesture layer in
  // touch_controls.cpp.
  let _oneHand = false;
  // Handedness (Preferences::touch_handedness as -1/0/+1). One-hand:
  // LEFT/RIGHT rest the ring where that thumb sits (CENTRE keeps it
  // centred), and LEFT mirrors the pause button + zoom column to the
  // playing thumb's side. Two-hand: LEFT mirrors the WHOLE layout —
  // joystick zone right, circle buttons left, pause and the canvas
  // fallback zones (web_main.cpp) crossing with them; CENTRE/RIGHT are
  // the classic arrangement.
  let _hand = 0;
  // The one-hand tap-fire gate: true only in LIVE play (GLGame::tick
  // mirrors touch_zoom_active over setTapFire), so pause/game-over/replay
  // taps never synthesize fire keys. Deliberately left stale-true under
  // the Intro state, where a tap IS the fire input that dismisses it.
  let _tapFire = false;
  // A tutorial prompt (INPUT / HAND / CAMERA) owns the screen: its rows
  // are centred full-width tap bands, so every finger — on the joystick
  // zone or a circle button — becomes a plain canvas tap (touch_tap), as
  // native's finger-up does. Pushed by GLGame::tick on change.
  let _promptOpen = false;
  (window as any).setPromptOpen = (v: number | boolean): void => {
    _promptOpen = !!v;
  };
  // A full-screen card of tap bands is up over a stopped game (the
  // TOUCH CONTROLS help card, the manage-players roster, the pause
  // screen). The joystick zone has nothing to steer there, so its
  // fingers become plain canvas taps — otherwise, in the two-hand
  // layout, the half of the screen under the zone swallowed every tap
  // and the help card's INPUT METHOD band (the left half) never
  // answered. The stick and the action circles are hidden there, as the
  // native OSD hides them: they answer nothing and lie over the card's
  // rows. The pause button stays (it must still resume) and swaps its
  // bars for the play triangle (Overlay::touch_controls). Pushed by
  // GLGame::tick: 1 = the pause screen, 2 = a card the pause button does
  // nothing on (the help card, the roster, a finished game), where it
  // goes too and its corner taps the card like the rest of the screen.
  let _cardOpen = false;
  let _pauseHidden = false;
  // Counts the cards opened, so a finger already down when one opens (a
  // thumb still steering) can be told from a tap on the card: lifting it
  // is no answer to a row that came up under it (forwardTap below; the
  // native twin is touch_finger_tap in touch_controls.cpp).
  let _cardSeq = 0;
  (window as any).setCardOpen = (v: number | boolean): void => {
    const open = !!v;
    if (open && !_cardOpen) _cardSeq++;
    _cardOpen = open;
    _pauseHidden = Number(v) === 2;
    document.querySelector(".touch-pause")?.classList.toggle("paused", _cardOpen);
    applyCircleButtonVisibility();
    if (_inMenuMode) return;
    for (const el of _joyPlaceholderEls) el.style.display = _cardOpen ? "none" : "";
    if (!_cardOpen) _positionJoyPlaceholder?.();
  };
  // The selected secondary's kind (Save::WeaponEntry::Kind, -1 = none;
  // kept by setWeaponKinds) and — when it is the SHIELD (5) — its own
  // trigger truth, mirrored by C++ over setShieldEngaged. The one-hand
  // long press toggles the shield against this instead of pulsing it:
  // the shield is hold-to-run, and a pulse would blink it on for a beat
  // (mirrors oh_long_press_secondary in touch_controls.cpp).
  let _secondaryKind = -1;
  let _shieldEngaged = false;
  let _shieldEmpty = false;

  // One hand hides only the SHOOT circle (tap-fire is the trigger); the
  // SECONDARY / BOOST / TELEPORT circles move onto the action arc around
  // the latest joystick base (oneHandArc below), the native OSD's arrangement.
  function applyCircleButtonVisibility(): void {
    for (const el of _circleButtonEls) {
      const hide = _inMenuMode || _pauseHidden ||
          (_cardOpen && !el.classList.contains("touch-pause")) ||
          (_oneHand && el.classList.contains("touch-shoot")) ||
          (!_mineAvailable && el.classList.contains("touch-mine"));
      el.style.display = hide ? "none" : "";
    }
  }

  // Called from C++ via EM_ASM when game state changes.
  function setMenuMode(isMenu: boolean): void {
    _inMenuMode = isMenu;
    if (isMenu) _resetTouchGestures?.();
    applyCircleButtonVisibility();
    for (const el of _joyPlaceholderEls) {
      el.style.display = isMenu || _cardOpen ? "none" : "";
    }
    if (!isMenu) {
      _resizeFn?.(); // Ensure buttons are correctly sized when they become visible
      _positionJoyPlaceholder?.();
      hideGameOverBanner(); // a new run started — last run's promo is stale
    }
    if (_menuOverlay) _menuOverlay.style.display = isMenu ? "block" : "none";
  }
  (window as any).setMenuMode = setMenuMode;

  // Called from C++ via EM_ASM when the local ship gains its first
  // secondary or fires off its last one.
  function setMineAvailable(available: number | boolean): void {
    _mineAvailable = !!available;
    applyCircleButtonVisibility();
  }
  (window as any).setMineAvailable = setMineAvailable;

  // Called from C++ (web_main.cpp startup, touch_layout_prefs_changed —
  // the Options rows on close and the in-game TOUCH CONTROLS card's
  // option bands) with the stored touch input method and handedness side
  // (-1/0/+1); a change to either rebuilds the whole touch layout. The
  // rebuild (applyTouchVisibility) lands in menu mode, which is right
  // from the Options screen but not from the card — the game is paused
  // under it, its OSD up — so the mode in force is put back afterwards.
  function setOneHandMode(on: number | boolean, side?: number): void {
    const v = !!on;
    const s = typeof side === "number"
        ? Math.max(-1, Math.min(1, Math.trunc(side))) : _hand;
    if (v === _oneHand && s === _hand) return;
    _oneHand = v;
    _hand = s;
    const inMenu = _inMenuMode;
    applyTouchVisibility();
    if (!inMenu) setMenuMode(false);
  }
  (window as any).setOneHandMode = setOneHandMode;

  // The one-hand held deflection's off-gate release (assigned by
  // buildTouchControls): a remembered manoeuvre must not outlive live
  // play — the native layer clears it with the gate in
  // touch_one_hand_tick.
  let _holdRelease: (() => void) | null = null;
  let _resetTouchGestures: (() => void) | null = null;

  // Called from C++ via EM_ASM on change (glgame.cpp GLGame::tick).
  function setTapFire(active: number | boolean): void {
    _tapFire = !!active;
    if (!_tapFire) _holdRelease?.();
  }
  (window as any).setTapFire = setTapFire;

  // Called from C++ via EM_ASM while Ship::boost's cooldown runs — the
  // button dims but stays pressable (presses no-op in Ship::boost()).
  function setBoostReady(ready: number | boolean): void {
    const el = document.querySelector<HTMLElement>(".touch-boost");
    if (el) el.classList.toggle("cooldown", !ready);
  }
  (window as any).setBoostReady = setBoostReady;

  let _teleportReady = false;
  function setTeleportReady(ready: number | boolean): void {
    _teleportReady = !!ready;
    const el = document.querySelector<HTMLElement>(".touch-teleport");
    if (el) {
      el.classList.toggle("cooldown", !_teleportReady);
      el.setAttribute("aria-disabled", String(!_teleportReady));
      if (!_teleportReady) el.classList.remove("pressed");
    }
  }
  (window as any).setTeleportReady = setTeleportReady;

  // Active-weapon icons on the shoot/mine circles: C++ pushes the selected
  // primary/secondary kinds (Save::WeaponEntry::Kind values; secondary -1 =
  // none) via EM_ASM whenever they change, and the buttons carry a small
  // inline-SVG glyph — the same vocabulary as the native OSD (crosshair
  // gun, violet/amber pickup stars, teal turret ring, ...).
  function weaponIconSvg(kind: number): string | null {
    const S = (color: string, body: string) =>
      `<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 24 24" fill="none" stroke="${color}" stroke-width="1.6">${body}</svg>`;
    const star = (color: string) => S(color,
      '<path d="M12 2 L13.8 10.2 L22 12 L13.8 13.8 L12 22 L10.2 13.8 L2 12 L10.2 10.2 Z"/>');
    const rays = (n: number, r0: number, r1: number, altR1?: number) => {
      let d = "";
      for (let i = 0; i < n; i++) {
        const a = (2 * Math.PI * i) / n;
        const rr = altR1 !== undefined && i % 2 ? altR1 : r1;
        d += `M${12 + r0 * Math.cos(a)} ${12 + r0 * Math.sin(a)} L${12 + rr * Math.cos(a)} ${12 + rr * Math.sin(a)} `;
      }
      return `<path d="${d}"/>`;
    };
    switch (kind) {
      case 0:  // Default gun: crosshair
        return S("#ffffff", '<circle cx="12" cy="12" r="5"/>' + rays(4, 5, 9));
      case 1:  // GodMode: sun
        return S("#ffd94d", '<circle cx="12" cy="12" r="4"/>' + rays(8, 5.5, 9));
      case 2:  // Mine
        return S("#ffffff", '<circle cx="12" cy="12" r="4.5"/>' + rays(6, 4.5, 8.5));
      case 3:  // GigaMine
        return S("#ffffff", '<circle cx="12" cy="12" r="3"/><circle cx="12" cy="12" r="5.5"/>' + rays(6, 5.5, 9));
      case 4:  // Missile: dart with fins
        return S("#f2f2f2", '<path d="M12 3 L15 9 L15 16 L18 20 M12 3 L9 9 L9 16 L6 20 M9 16 L15 16"/>');
      case 5:  // Shield
        return S("#66e5ff", '<path d="M5 5 L19 5 L19 12 L12 20 L5 12 Z"/>');
      case 6:  // Nova: starburst
        return S("#ff9933", rays(8, 2, 9.5, 5.5));
      case 7:  // Beam: violet star (the pickup)
        return star("#b366ff");
      case 8:  // Lance: amber star (the pickup)
        return star("#ffd966");
      case 9:  // Shock: lightning
        return S("#99e5ff", '<path d="M15 3 L9 13 L14 14 L9 21"/>');
      case 10: // Turret: ring with barrel
        return S("#4de5cc", '<circle cx="12" cy="12" r="5"/><path d="M12 7 L12 2"/>');
    }
    return null;
  }
  function applyWeaponIcon(sel: string, kind: number): void {
    const el = document.querySelector<HTMLElement>(sel);
    if (!el) return;
    const svg = kind >= 0 ? weaponIconSvg(kind) : null;
    if (svg) {
      el.style.backgroundImage = `url("data:image/svg+xml,${encodeURIComponent(svg)}")`;
      el.style.backgroundRepeat = "no-repeat";
      el.style.backgroundPosition = "center";
      el.style.backgroundSize = "55% 55%";
    } else {
      el.style.backgroundImage = "";
    }
  }
  function setWeaponKinds(primary: number, secondary: number): void {
    _secondaryKind = secondary;
    applyWeaponIcon(".touch-shoot", primary);
    applyWeaponIcon(".touch-mine", secondary);
  }
  (window as any).setWeaponKinds = setWeaponKinds;

  // Called from C++ via EM_ASM on change (glgame.cpp GLGame::tick).
  function setShieldEngaged(on: number | boolean, empty: number | boolean = _shieldEmpty): void {
    _shieldEngaged = !!on;
    _shieldEmpty = !!empty;
    document.getElementById("touch-controls")?.querySelector(".touch-mine")
      ?.classList.toggle("engaged", _oneHand && _shieldEngaged);
  }
  (window as any).setShieldEngaged = setShieldEngaged;

  // ---- Game-over promo banner ----------------------------------------
  // The web build deliberately has no netplay or leaderboard (LEADERBOARD.md:
  // NetBoard::create() is null on web) — this banner is where the free
  // version finally says so, at the moment the run ends. glgame.cpp's
  // game-over latches call window.newtGameOver(score, players); the banner
  // offers the site leaderboard with ?score= (the page shows where the run
  // WOULD have placed) and the store THIS device can buy the game on —
  // store_route.js's one routing, shared with /join and the leaderboard
  // page's CTA: iOS the App Store, Android Google Play only once its
  // ANDROID_PUBLIC flips (task #145), everything else the UTM-tagged
  // Steam store. Absolute URLs on both links: the itch.io deploy serves
  // this same bundle off-domain.
  let _goBanner: HTMLElement | null = null;
  let _goRank: HTMLAnchorElement | null = null;

  // Resolved once at load — the device doesn't change. An empty href
  // means no store link for this device (Android while the listing is
  // closed testing, or store_route.js missing).
  const _goStore = (() => {
    const S = typeof NewtoniaStore !== "undefined" ? NewtoniaStore : null;
    if (!S) return { href: "", text: "" };
    if (S.isIOS)
      return { href: S.APP_STORE_URL,
               text: "ONLINE CO-OP + LEADERBOARDS — GET IT ON THE APP STORE" };
    if (S.isAndroid)
      return S.ANDROID_PUBLIC
          ? { href: S.playStoreUrl("utm_source=newtonia_webgame" +
                        "&utm_medium=referral&utm_campaign=gameover"),
              text: "ONLINE CO-OP + LEADERBOARDS — GET IT ON GOOGLE PLAY" }
          : { href: "", text: "" };
    return { href: S.steamStoreUrl("newtonia_webgame", "gameover"),
             text: "ONLINE CO-OP + LEADERBOARDS — GET IT ON STEAM" };
  })();

  function hideGameOverBanner(): void {
    if (_goBanner) _goBanner.style.display = "none";
  }

  function showGameOverBanner(score: number, playerCount: number): void {
    score = Math.max(0, Math.floor(Number(score) || 0));
    // A scoreless run gets no rank link: the leaderboard page's ?score=
    // gate is digits > 0, so the link would promise an answer the page
    // (correctly) refuses to give. With no store link for this device
    // either, there is nothing to offer — show no banner at all.
    if (score <= 0 && !_goStore.href) return;
    if (!_goBanner) {
      const el = document.createElement("div");
      el.id = "go-banner";
      const rank = document.createElement("a");
      rank.target = "_blank";
      rank.rel = "noopener";
      const store = document.createElement("a");
      store.className = "go-store";
      store.target = "_blank";
      store.rel = "noopener";
      store.href = _goStore.href;
      store.textContent = _goStore.text;
      const close = document.createElement("button");
      close.textContent = "✕";
      close.setAttribute("aria-label", "Dismiss");
      close.addEventListener("click", () => {
        hideGameOverBanner();
        canvas.focus(); // hand the keys back to the game
      });
      el.appendChild(rank);
      if (_goStore.href) el.appendChild(store);
      el.appendChild(close);
      document.getElementById("game-container")!.appendChild(el);
      _goBanner = el;
      _goRank = rank;
    }
    // Inline display, not [hidden]: an author display rule silently beats
    // the UA's [hidden] (the .you-banner lesson, 2026-08-27).
    if (score > 0) {
      // The board keeps one co-op slot: every run with >= 2 players
      // competes on the players=2 board (FOURPLAYER.md D10).
      const boardPlayers = playerCount >= 2 ? 2 : 1;
      _goRank!.style.display = "";
      _goRank!.href =
          "https://newtonia.metonymous.com/leaderboard/" +
          `?score=${score}&players=${boardPlayers}` +
          "&utm_source=newtonia_webgame&utm_medium=referral&utm_campaign=gameover";
      _goRank!.textContent =
          `SCORE ${score.toLocaleString("en-US")} — SEE WHERE YOU'D RANK`;
    } else {
      _goRank!.style.display = "none";
    }
    _goBanner.style.display = "flex";
  }
  (window as any).newtGameOver = showGameOverBanner;

  // Builds the touch UI and returns a resize handler.
  // The caller is responsible for adding/removing the resize listener.
  function buildTouchControls(): () => void {
    const container = document.getElementById("touch-controls")!;
    container.innerHTML = "";

    // ------------------------------------------------------------------
    // Left half — floating analog joystick
    // ------------------------------------------------------------------
    const joyZone = document.createElement("div");
    joyZone.className = "joy-zone";
    // One-hand mode: the whole screen is the stick. The pause button and
    // menu overlay are appended after this zone, so they stay on top and
    // keep answering their own taps. Two-hand with HANDEDNESS LEFT: the
    // zone crosses to the right half (the buttons mirror to the left).
    if (_oneHand) joyZone.style.width = "100%";
    else if (_hand < 0) joyZone.style.left = "50%";
    // Joystick radius as a fraction of the short canvas edge. One-hand
    // deliberately sits just under the web two-hand ring: the throw area
    // is the whole screen, and the resting ring must fit below the ship
    // (see positionJoyPlaceholder) with its bottom still near-on-screen
    // in landscape — the original 1.5x scale-up was field-rejected as
    // too big (mirrors touch_controls.cpp's 0.22).
    const JOY_FRAC = _oneHand ? 0.24 : 0.26;

    const joyBase = document.createElement("div");
    joyBase.className = "joy-base";
    joyBase.style.display = "none";

    const joyNub = document.createElement("div");
    joyNub.className = "joy-nub";
    joyNub.style.display = "none";

    container.appendChild(joyZone);
    container.appendChild(joyBase);
    container.appendChild(joyNub);

    let joyFinger: number | null = null;
    let joyCX = 0, joyCY = 0, joyRad = 0;
    let actionAnchor: { x: number; y: number } | null = null;
    let positionActionButtons: (() => void) | null = null;
    let layoutWidth = 0, layoutHeight = 0;
    const activeActionFingers = new Set<number>();
    const resetButtons: (() => void)[] = [];
    let shieldHeld = false; // key ownership for reset, never the toggle decision

    // ---- One-hand gesture bookkeeping (mirrors touch_controls.cpp) ----
    // The joystick finger doubles as the first fire candidate: a press
    // that never wanders past the tap slop is a FIRE gesture — released
    // inside the long-press window it taps the primary, held past it the
    // secondary fires. A second finger while the first steers is a pure
    // fire candidate that never steals the stick.
    const OH_LONG_PRESS_MS = 400;
    // A press landing this close behind a tap-fire becomes a FIRE-HOLD:
    // the primary goes down at the press edge and stays down until the
    // finger lifts (automatics stream; the joystick finger still steers),
    // and releasing refreshes the window so tap-hold-tap-hold stays in
    // the stream. The secondary keeps needing a COLD long press (mirrors
    // OH_DOUBLE_TAP_MS in touch_controls.cpp).
    const OH_DOUBLE_TAP_MS = 250;
    let joyDownX = 0, joyDownY = 0, joyDownMs = 0;
    let joySteered = false, joyFired = false, joyPressSeq = 0;
    let joyFireHold = false;
    let tapFinger: number | null = null;
    let tapDownX = 0, tapDownY = 0, tapDownMs = 0;
    let tapSteered = false, tapFired = false, tapPressSeq = 0;
    let tapFireHold = false;
    let lastTapMs = 0;
    let spaceUpTimer: number | null = null;
    let secondaryUpTimer: number | null = null;
    // ---- Held deflection (mirrors touch_controls.h / OH_HOLD_MS) ----
    // Every release stops input and remembers both axes for 500 ms.
    // A quick rehold selects direction from its location at the saved base;
    // releasing again renews the window, never an unattended input latch.
    const OH_HOLD_MS = 500;
    const OH_ACTION_RETURN_MS = 1000;
    let holdValid = false, holdEngaged = false;
    let holdNx = 0, holdNy = 0;
    let holdTimer: number | null = null;   // the window; null = held by a finger or no memory
    let liveNx = 0, liveNy = 0;            // the stick's last applied deflection
    // Fingers deliberately left to the canvas-tap path (the zoom zones).
    const passFingers = new Set<number>();

    function keyEvt(key: string, type: string, continuation = false): void {
      const event = new KeyboardEvent(type, {
        key,
        code: key === " " ? "Space" : `Key${key.toUpperCase()}`,
        bubbles: true,
        cancelable: true,
      });
      // Taking over a tap's held key is not an additional analytics press.
      Object.assign(event, { newtoniaControlContinuation: continuation });
      canvas.dispatchEvent(event);
    }

    // Synthesized fire press. The weapons only sample the trigger in
    // their sim step, so the keyup is deferred a beat — a down+up in the
    // same frame would fire nothing (OH_KEY_HOLD_MS's web twin).
    function fireKey(key: string): void {
      keyEvt(key, "keydown");
      if (secondaryUpTimer !== null) window.clearTimeout(secondaryUpTimer);
      secondaryUpTimer = window.setTimeout(() => {
        secondaryUpTimer = null;
        keyEvt(key, "keyup");
      }, 70);
    }

    // The primary's tap pulse tracks its own deferred keyup so a
    // fire-hold can take the key over cleanly, and opens the double-tap
    // window.
    function tapFirePrimary(): void {
      keyEvt(" ", "keydown");
      if (spaceUpTimer !== null) window.clearTimeout(spaceUpTimer);
      spaceUpTimer = window.setTimeout(() => {
        spaceUpTimer = null;
        keyEvt(" ", "keyup");
      }, 70);
      lastTapMs = Date.now();
    }

    // True (and the primary pressed AND HELD) when this press lands
    // inside the double-tap window — the fire-hold's start.
    function startFireHold(): boolean {
      if (!_tapFire || !lastTapMs ||
          Date.now() - lastTapMs > OH_DOUBLE_TAP_MS) return false;
      // The hold owns the key: a tap's pending deferred release must not
      // cut the stream short a beat after it starts.
      if (spaceUpTimer !== null) {
        window.clearTimeout(spaceUpTimer);
        spaceUpTimer = null;
      }
      keyEvt(" ", "keydown", true);
      return true;
    }

    // The long-press action: a pulse for edge-fired secondaries; the
    // hold-to-run SHIELD toggles instead — engage holds 'x' down with no
    // deferred release, disengage releases it, decided against the
    // mirrored trigger truth (mirrors oh_long_press_secondary in
    // touch_controls.cpp).
    function longPressSecondary(): void {
      if (_secondaryKind === 5) {  // Save::WeaponEntry::Kind::Shield
        if (secondaryUpTimer !== null) window.clearTimeout(secondaryUpTimer);
        secondaryUpTimer = null;
        if (_shieldEmpty) {
          // Clear the engine's held-key latch before the disposal press,
          // then leave it released for the next secondary's first tap.
          shieldHeld = false;
          keyEvt("x", "keyup");
          keyEvt("x", "keydown");
          keyEvt("x", "keyup");
          return;
        }
        shieldHeld = !_shieldEngaged;
        keyEvt("x", shieldHeld ? "keydown" : "keyup");
      } else {
        fireKey("x");
      }
    }

    // Every one-hand release forwards the tap position to touch_tap —
    // the native entry points do this on every finger-up, and it is what
    // keeps the zoom zones and the game-over/pause EXIT band reachable
    // when the joystick zone covers the whole screen. Except a finger
    // that went down before the card now on screen opened (_cardSeq).
    const downSeq = new Map<number, number>();
    function forwardTap(t: Touch): void {
      const seq = downSeq.get(t.identifier);
      downSeq.delete(t.identifier);
      if (_cardOpen && seq !== undefined && seq !== _cardSeq) return;
      const r = canvas.getBoundingClientRect();
      (Module as ModuleEx)._web_menu_tap?.(
        (t.clientX - r.left) / r.width, (t.clientY - r.top) / r.height);
    }

    // TouchZone::zoom_in_placed / zoom_out_placed (view/tap_band.cpp) in
    // the normalized coords touch_tap speaks — keep in sync: LEFT-handed
    // play mirrors the column to the left edge. Only carved out in live
    // play, exactly like the native layer's one_hand_ingame gate.
    function inZoomZone(t: Touch): boolean {
      if (!_tapFire) return false;
      const r = canvas.getBoundingClientRect();
      let nx = (t.clientX - r.left) / r.width;
      const ny = (t.clientY - r.top) / r.height;
      if (_hand < 0) nx = 1 - nx;
      return nx >= 0.88 && ny >= 0.40 && ny < 0.60;
    }

    // Long-press watchdog: fingers that stop moving stop sending events,
    // so the secondary must fire from a timer, while the press is still
    // held. The seq token voids a timer whose press already ended.
    function armLongPress(which: "joy" | "tap", seq: number): void {
      window.setTimeout(() => {
        if (!_oneHand || !_tapFire || !_mineAvailable) return;
        if (which === "joy") {
          if (joyFinger === null || seq !== joyPressSeq ||
              joySteered || joyFired || joyFireHold) return;
          joyFired = true;
        } else {
          if (tapFinger === null || seq !== tapPressSeq ||
              tapSteered || tapFired || tapFireHold) return;
          tapFired = true;
        }
        longPressSecondary();
      }, OH_LONG_PRESS_MS);
    }

    function holdClear(): void {
      holdValid = false; holdEngaged = false;
      holdNx = 0; holdNy = 0;
      if (holdTimer !== null) { window.clearTimeout(holdTimer); holdTimer = null; }
    }
    function holdArmed(): boolean { return holdValid && (holdEngaged || holdTimer !== null || activeActionFingers.size > 0); }
    // Forget a release that was not followed by a quick rehold.
    function holdArmWindow(ms = OH_HOLD_MS): void {
      if (holdTimer !== null) window.clearTimeout(holdTimer);
      holdTimer = window.setTimeout(() => {
        holdTimer = null;
        if (joyFinger === null && !holdEngaged && activeActionFingers.size === 0) {
          holdClear();
          positionJoyPlaceholder();
        }
      }, ms);
    }
    // Buttons preserve the visible base while held and give the thumb a
    // fresh return window on release. A late release cannot undo a reset.
    function actionReturnWindow(arm: boolean): void {
      if (!_oneHand || !_tapFire || actionAnchor === null || joyFinger !== null ||
          (!arm && !holdValid)) return;
      holdValid = true;
      holdEngaged = false;
      holdArmWindow(OH_ACTION_RETURN_MS);
    }
    // Off the live-play gate (setTapFire false): stop a ship still flying
    // the memory and forget it, exactly like the native layer's tick.
    _holdRelease = () => {
      const wasEngaged = holdEngaged;
      holdClear();
      actionAnchor = null;
      positionActionButtons?.();
      if (wasEngaged) {
        liveNx = 0; liveNy = 0;
        callTouchJoystick(0, 0);
        if (joyFinger !== null) {
          joyNub.style.left = `${joyCX}px`;
          joyNub.style.top = `${joyCY}px`;
        }
      }
      if (joyFinger === null) positionJoyPlaceholder();
    };
    // Dim preview of the saved direction during the release-to-rehold
    // window; the preview does not apply input to the ship.
    function showHeldStick(): void {
      if (_inMenuMode || _cardOpen) return;
      const r = canvas.getBoundingClientRect();
      if (r.width === 0) return;
      const { px, py, rad } = ringHome(r);
      const baseSize = rad * 2, nubSize = rad * 0.62;
      joyBase.style.cssText = `display:block;width:${baseSize}px;height:${baseSize}px;left:${px}px;top:${py}px;opacity:0.55;`;
      joyNub.style.cssText  = `display:block;width:${nubSize}px;height:${nubSize}px;left:${px + holdNx * rad}px;top:${py + holdNy * rad}px;opacity:${holdEngaged ? 0.7 : 0.4};`;
    }

    // Radius is captured at touchstart and reused for the whole drag — avoids
    // a getBoundingClientRect() call on every touchmove.
    function showJoystick(x: number, y: number, rad: number): void {
      const baseSize = rad * 2, nubSize = rad * 0.62;
      joyBase.style.cssText = `display:block;width:${baseSize}px;height:${baseSize}px;left:${x}px;top:${y}px;opacity:1;`;
      joyNub.style.cssText  = `display:block;width:${nubSize}px;height:${nubSize}px;left:${x}px;top:${y}px;opacity:1;`;
      joyCX = x; joyCY = y; joyRad = rad;
    }

    function moveJoystick(x: number, y: number): void {
      const dx = x - joyCX, dy = y - joyCY;
      const dist = Math.sqrt(dx * dx + dy * dy);
      const clamped = Math.min(dist, joyRad);
      const nx = dist > 0.5 ? (dx / dist) * (clamped / joyRad) : 0;
      const ny = dist > 0.5 ? (dy / dist) * (clamped / joyRad) : 0;
      joyNub.style.left = `${joyCX + nx * joyRad}px`;
      joyNub.style.top  = `${joyCY + ny * joyRad}px`;
      // C++ touch_joystick_input: ny < 0 = thrust, ny > 0 = reverse.
      // Screen dy is already negative when pushing up, so pass ny directly.
      liveNx = nx; liveNy = ny;
      callTouchJoystick(nx, ny);
    }

    function hideJoystick(): void {
      joyFinger = null;
      liveNx = 0; liveNy = 0;
      callTouchJoystick(0, 0);
      positionJoyPlaceholder();
    }

    // A hidden page need not deliver touchcancel (and a released stick has
    // no finger to cancel). Online play keeps its gate open in the
    // background, so clear gesture ownership directly, before any resume.
    _resetTouchGestures = () => {
      actionAnchor = null;
      resetButtons.forEach(reset => reset());
      activeActionFingers.clear();
      positionActionButtons?.();
      holdClear();
      hideJoystick();
      tapFinger = null;
      passFingers.clear();
      ++joyPressSeq; ++tapPressSeq;
      if (joyFireHold || tapFireHold || spaceUpTimer !== null)
        keyEvt(" ", "keyup");
      joyFireHold = false; tapFireHold = false;
      lastTapMs = 0;
      if (spaceUpTimer !== null) window.clearTimeout(spaceUpTimer);
      spaceUpTimer = null;
      if (secondaryUpTimer !== null) keyEvt("x", "keyup");
      if (secondaryUpTimer !== null) window.clearTimeout(secondaryUpTimer);
      secondaryUpTimer = null;
    };

    // Last live base, or the resting home before play/reset, in viewport pixels.
    // The default one-hand home follows handedness horizontally
    // per handedness — CENTRE stays centred, LEFT/RIGHT rest the ring
    // where that thumb sits, its near edge a small margin off its bezel.
    // Vertically the LOWER of the midpoint between canvas centre and
    // bottom (0.75h — the portrait thumb rest) and the below-the-ship
    // anchor — the camera pins the ship to the canvas centre, so the
    // ring's TOP edge must clear h/2 by a margin, and in landscape that
    // anchor is the one that binds (mirrors touch_controls.cpp). Shared
    // by the placeholder and the one-hand action arc, so the two can't
    // drift apart.
    function ringHome(r: DOMRect): { px: number; py: number; rad: number } {
      const rad = Math.min(r.width, r.height) * JOY_FRAC;
      if (_oneHand && actionAnchor)
        return { px: actionAnchor.x, py: actionAnchor.y, rad };
      const sideCx = Math.min(r.width, r.height) * 0.05 + rad;
      const px = r.left + (!_oneHand
          ? r.width * (_hand < 0 ? 0.82 : 0.18) // two-hand home, mirrored LEFT
          : _hand < 0 ? sideCx
          : _hand > 0 ? r.width - sideCx
          : r.width * 0.50);
      const py = _oneHand
          ? r.top + Math.max(
                r.height * 0.5 + Math.min(r.width, r.height) * 0.05 + rad,
                r.height * 0.75)
          : r.top + r.height * 0.75;
      return { px, py, rad };
    }

    // SECONDARY / BOOST / TELEPORT follow the latest live joystick base
    // and stay there after lift. Prefer the far side of the thumb pivot,
    // but search the full orbit near screen edges, zoom and pause. Tight
    // arcs reduce hit radii so neighbouring regions remain disjoint.
    // Mirrors oh_layout_actions in touch_controls.cpp; this OSD has its
    // own pause keep-out and joystick radius.
    function oneHandArc(r: DOMRect, btnR: number):
        { pts: { x: number; y: number }[]; hit: number } | null {
      const { px: cx, py: cy, rad: R } = ringHome(r);
      const minDim = Math.min(r.width, r.height), DEG = Math.PI / 180;
      const pivotX = _hand === 0 ? cx : _hand < 0 ? r.left : r.left + r.width;
      const away = Math.atan2(r.top + r.height - cy, cx - pivotX);
      const zx0 = r.left + r.width * (_hand < 0 ? 0 : 0.88);
      const zx1 = r.left + r.width * (_hand < 0 ? 0.12 : 1);
      const zy0 = r.top + r.height * 0.40, zy1 = r.top + r.height * 0.60;
      const pauseX = r.left + r.width * (_hand < 0 ? 0.125 : 0.875);
      const pauseY = r.top + r.height * 0.12;
      const pauseR = minDim * 0.19 * 0.62 * 0.5;
      // Match native: scan the full orbit so even a stick near a top
      // corner can have its buttons below/inward, clear of all keep-outs.
      for (let reach = 0; reach <= 6; ++reach) {
        const orbit = R + (0.045 + 0.05 * reach) * minDim + btnR;
        let best = Infinity;
        let result: { pts: { x: number; y: number }[]; hit: number } | null = null;
        for (let spread = 60; spread >= 25; spread -= 5) {
          const hit = Math.min(1.4 * btnR, orbit - R,
                               orbit * Math.sin(spread * DEG * 0.5) * 0.99);
          if (hit < btnR) continue;
          const margin = Math.max(btnR + 0.02 * minDim, hit);
          const legal = (px: number, py: number): boolean => {
            if (px < r.left + margin || px > r.left + r.width - margin ||
                py < r.top + margin || py > r.top + r.height - margin) return false;
            const dx = Math.max(zx0 - px, px - zx1, 0);
            const dy = Math.max(zy0 - py, py - zy1, 0);
            if (dx * dx + dy * dy < hit * hit) return false;
            const pdx = px - pauseX, pdy = py - pauseY, gap = hit + pauseR;
            return pdx * pdx + pdy * pdy >= gap * gap;
          };
          for (let turn = -180; turn <= 180; ++turn) {
            const score = Math.abs(turn) + 1.5 * (60 - spread);
            if (score >= best) continue;
            const apex = away + turn * DEG, offset = (_hand < 0 ? -spread : spread) * DEG;
            const pts = [apex + offset, apex, apex - offset].map(th => ({
              x: cx + orbit * Math.cos(th), y: cy - orbit * Math.sin(th),
            }));
            if (!pts.every(p => legal(p.x, p.y))) continue;
            best = score; result = { pts, hit };
          }
        }
        if (result) return result;
      }
      return null;
    }

    // Show a faint placeholder at the default position so the user knows
    // where the joystick zone is before touching.
    function positionJoyPlaceholder(): void {
      if (_inMenuMode || _cardOpen) return;
      if (_oneHand && holdValid && joyFinger === null) {
        showHeldStick();
        return;
      }
      const r = canvas.getBoundingClientRect();
      if (r.width === 0) return; // layout not ready yet
      const { px, py, rad } = ringHome(r);
      const baseSize = rad * 2, nubSize = rad * 0.62;
      joyBase.style.cssText = `display:block;width:${baseSize}px;height:${baseSize}px;left:${px}px;top:${py}px;opacity:0.4;`;
      joyNub.style.cssText  = `display:block;width:${nubSize}px;height:${nubSize}px;left:${px}px;top:${py}px;opacity:0.4;`;
    }
    _joyPlaceholderEls = [joyBase, joyNub];
    _positionJoyPlaceholder = positionJoyPlaceholder;
    requestAnimationFrame(positionJoyPlaceholder);

    joyZone.addEventListener("touchstart", (e) => {
      e.preventDefault();
      for (let i = 0; i < e.changedTouches.length; i++) {
        const t = e.changedTouches[i];
        downSeq.set(t.identifier, _cardSeq);
        if (_promptOpen || _cardOpen || (_oneHand && inZoomZone(t))) {
          // Live-play zoom zones keep their tap semantics, and so does
          // every finger under a tutorial prompt or a full-screen card:
          // the release forwards to touch_tap (the zoom step, or the
          // prompt's or card's band) instead of the stick.
          passFingers.add(t.identifier);
          continue;
        }
        if (joyFinger === null) {
          joyFinger = t.identifier;
          const r = canvas.getBoundingClientRect();
          // clientX/Y are viewport-relative; touch-controls is position:fixed so no offset needed.
          const resume = _oneHand && _tapFire && holdArmed();
          const anchor = resume && actionAnchor ? actionAnchor : { x: t.clientX, y: t.clientY };
          showJoystick(anchor.x, anchor.y, Math.min(r.width, r.height) * JOY_FRAC);
          if (_oneHand) {
            if (_tapFire) {
              actionAnchor = anchor;
              positionActionButtons?.();
            }
            joyDownX = t.clientX; joyDownY = t.clientY;
            joyDownMs = Date.now();
            joySteered = false; joyFired = false;
            liveNx = 0; liveNy = 0;
            // Keep the saved base, but let the new tap position select
            // the direction. A still tap can fire without counting as a drag.
            if (resume) {
              holdEngaged = true;
              window.clearTimeout(holdTimer!);
              holdTimer = null;  // this finger holds it now
              moveJoystick(t.clientX, t.clientY);
              holdNx = liveNx; holdNy = liveNy;
            }
            joyFireHold = startFireHold();
            armLongPress("joy", ++joyPressSeq);
          } else {
            break;
          }
        } else if (_oneHand && tapFinger === null) {
          // Second finger while the first steers: a pure fire candidate.
          tapFinger = t.identifier;
          tapDownX = t.clientX; tapDownY = t.clientY;
          tapDownMs = Date.now();
          tapSteered = false; tapFired = false;
          tapFireHold = startFireHold();
          armLongPress("tap", ++tapPressSeq);
        }
      }
    }, { passive: false });

    joyZone.addEventListener("touchmove", (e) => {
      e.preventDefault();
      for (let i = 0; i < e.changedTouches.length; i++) {
        const t = e.changedTouches[i];
        if (t.identifier === joyFinger) {
          // The steered latch is one-way: once a press has been a dodge
          // it can never late-fire by drifting back over its start.
          if (_oneHand && !joySteered &&
              Math.hypot(t.clientX - joyDownX, t.clientY - joyDownY) >
                  joyRad * 0.12)
            joySteered = true;
          // Tap slop classifies the gesture; dragging keeps measuring
          // against the same base, without relocating it on motion.
          if (_oneHand && !joySteered) continue;
          holdEngaged = false;
          moveJoystick(t.clientX, t.clientY);
          if (!_oneHand) break;
        } else if (_oneHand && t.identifier === tapFinger && !tapSteered) {
          if (Math.hypot(t.clientX - tapDownX, t.clientY - tapDownY) >
                  joyRad * 0.12)
            tapSteered = true;  // wandered — no shot on release
        }
      }
    }, { passive: false });

    // `cancelled`: a touchcancel — the browser took the finger (a system
    // gesture, a tab switch), so the press is over with no intent behind
    // its end. The stick stops at once and NOTHING is remembered: the
    // held deflection is a bridge the pilot builds with a lift-and-tap,
    // and a cancelled press is neither.
    const onJoyEnd = (e: TouchEvent, cancelled = false) => {
      e.preventDefault();
      for (let i = 0; i < e.changedTouches.length; i++) {
        const t = e.changedTouches[i];
        const id = t.identifier;
        if (id === joyFinger) {
          const wasTap = _oneHand && !joyFireHold && !joySteered &&
                         !joyFired && Date.now() - joyDownMs < OH_LONG_PRESS_MS;
          // Every lift releases input, including a firing tap/fire-hold.
          // Retain the base even at neutral so quick reholds cannot relocate it.
          const releaseNx = liveNx, releaseNy = liveNy;
          holdClear();
          hideJoystick();
          if (_oneHand && _tapFire && !cancelled) {
            holdValid = true;
            holdNx = releaseNx; holdNy = releaseNy;
            holdArmWindow();
            showHeldStick();
          }
          if (_oneHand) {
            if (!cancelled) forwardTap(t);
            if (joyFireHold) {
              joyFireHold = false;
              keyEvt(" ", "keyup");
              lastTapMs = cancelled ? 0 : Date.now();  // cancellation breaks the chain
            } else if (wasTap && _tapFire && !cancelled) {
              tapFirePrimary();
            }
          }
        } else if (_oneHand && id === tapFinger) {
          const wasTap = !tapFireHold && !tapSteered && !tapFired &&
                         Date.now() - tapDownMs < OH_LONG_PRESS_MS;
          tapFinger = null;
          if (!cancelled) forwardTap(t);
          if (tapFireHold) {
            tapFireHold = false;
            keyEvt(" ", "keyup");
            lastTapMs = cancelled ? 0 : Date.now();
          } else if (wasTap && _tapFire && !cancelled) {
            tapFirePrimary();
          }
        } else if (passFingers.delete(id)) {
          if (!cancelled) forwardTap(t);  // zoom-zone finger: the plain canvas-tap path
        }
      }
    };
    joyZone.addEventListener("touchend",    onJoyEnd, { passive: false });
    joyZone.addEventListener("touchcancel", (e) => onJoyEnd(e, true),
                             { passive: false });

    // ------------------------------------------------------------------
    // Right half — action buttons with visual press feedback
    // ------------------------------------------------------------------
    interface BtnCfg { label: string; key: string; cls: string }

    const BUTTONS: BtnCfg[] = [
      { label: "",  key: " ", cls: "touch-btn touch-shoot" },
      { label: "",  key: "x", cls: "touch-btn touch-mine"  },
      { label: "",  key: "e", cls: "touch-btn touch-boost" },
      { label: "", key: "t", cls: "touch-btn touch-teleport" },
      // Pause: the top-right tap zone (web_main.cpp finger_down) existed
      // with NO visual — the comment there called it "the visible
      // top-right button" but nothing ever drew it on web (the native
      // OSD's pause circle only draws where touch_osd_enabled()). The
      // bars are CSS pseudo-elements; 'p' is the pause toggle.
      { label: "",  key: "p", cls: "touch-btn touch-pause" },
    ];

    BUTTONS.forEach(({ label, key, cls }) => {
      const btn = document.createElement("div");
      btn.className = cls;
      btn.textContent = label;
      if (key === "p") btn.classList.toggle("paused", _cardOpen);

      const dispatchKey = (type: string) => keyEvt(key, type);

      // Track active fingers so multi-finger presses keep the button held.
      const activeFingers = new Set<number>();
      // Remember the press's semantics even if the equipped weapon changes.
      let shieldTogglePress = false;
      resetButtons.push(() => {
        const wasPressed = activeFingers.size > 0;
        activeFingers.clear();
        btn.classList.remove("pressed");
        if (wasPressed || (key === "x" && (shieldHeld || _shieldEngaged))) dispatchKey("keyup");
        shieldTogglePress = false;
        if (key === "x") {
          shieldHeld = false;
          setShieldEngaged(false);
        }
      });

      // Fingers that landed while a tutorial prompt was up: taps on the
      // prompt (forwarded on release), never this button's key.
      const promptFingers = new Set<number>();
      btn.addEventListener("touchstart", (e) => {
        e.preventDefault();
        if (_promptOpen) {
          for (let i = 0; i < e.changedTouches.length; i++)
            promptFingers.add(e.changedTouches[i].identifier);
          return;
        }
        if (key === "t" && !_teleportReady) return;
        for (let i = 0; i < e.changedTouches.length; i++) {
          const id = e.changedTouches[i].identifier;
          if (!activeFingers.has(id)) {
            if (activeFingers.size === 0) {
              shieldTogglePress = _oneHand && _tapFire && key === "x" && _secondaryKind === 5;
              if (shieldTogglePress) longPressSecondary();
              else dispatchKey("keydown");
            }
            activeFingers.add(id);
            if (_oneHand && (key === "x" || key === "e" || key === "t")) {
              activeActionFingers.add(id);
              actionReturnWindow(true);
            }
          }
        }
        btn.classList.add("pressed");
      }, { passive: false });

      const onBtnEnd = (e: TouchEvent, cancelled = false) => {
        e.preventDefault();
        for (let i = 0; i < e.changedTouches.length; i++) {
          const t = e.changedTouches[i];
          if (promptFingers.delete(t.identifier) && !cancelled) forwardTap(t);
        }
        let released = false;
        for (let i = 0; i < e.changedTouches.length; i++) {
          if (activeFingers.delete(e.changedTouches[i].identifier)) released = true;
          activeActionFingers.delete(e.changedTouches[i].identifier);
        }
        // A late release after reset owns nothing. In particular, do not
        // synthesize a second pause key-up into the resumed screen.
        if (released && activeFingers.size === 0) {
          if (!shieldTogglePress || cancelled) dispatchKey("keyup");
          if (shieldTogglePress && cancelled) {
            shieldHeld = false;
            setShieldEngaged(false);
          }
          shieldTogglePress = false;
          btn.classList.remove("pressed");
          if (!cancelled && (key === "x" || key === "e" || key === "t"))
            actionReturnWindow(false);
        }
        if (cancelled && released && activeActionFingers.size === 0 && joyFinger === null) {
          holdClear();
          positionJoyPlaceholder();
        }
        if (_oneHand && activeActionFingers.size === 0) positionActionButtons?.();
      };
      btn.addEventListener("touchend",    onBtnEnd, { passive: false });
      btn.addEventListener("touchcancel", e => onBtnEnd(e, true), { passive: false });

      container.appendChild(btn);
    });

    // Capture button elements once; reused by the resize handler to avoid
    // repeated querySelector calls.
    // Match native action geometry in touch_controls_resize, including
    // portrait spacing and left-handed mirroring. Pause retains its own zone.
    const bcx = (cx: number) => (_hand < 0 ? 1 - cx : cx);
    const circleButtons = [
      { el: container.querySelector<HTMLElement>(".touch-shoot")!, cx: bcx(0.70), cy: 0.75, d: 1.0 },
      { el: container.querySelector<HTMLElement>(".touch-mine")!,  cx: bcx(0.90), cy: 0.75, d: 1.0 },
      // Boost: above and between the pair (the top of the diamond), matching
      // the native OSD layout in touch_controls.cpp.
      { el: container.querySelector<HTMLElement>(".touch-boost")!, cx: bcx(0.80), cy: 0.63, d: 1.0 },
      { el: container.querySelector<HTMLElement>(".touch-teleport")!, cx: bcx(0.80), cy: 0.87, d: 1.0 },
      // Pause: centred in the top-right tap zone (x >= 0.75, y < 0.25),
      // crossing to the top-left under HANDEDNESS LEFT.
      { el: container.querySelector<HTMLElement>(".touch-pause")!, cx: bcx(0.875), cy: 0.12, d: 0.62 },
    ];
    _circleButtonEls = circleButtons.map(b => b.el);
    setTeleportReady(_teleportReady);

    // Full-screen overlay active during menu: any tap dispatches Enter to start the game.
    const menuOverlay = document.createElement("div");
    menuOverlay.className = "menu-overlay";
    menuOverlay.addEventListener("touchend", (e) => {
      e.preventDefault();
      const t = e.changedTouches[0];
      const r = canvas.getBoundingClientRect();
      const nx = t ? (t.clientX - r.left) / r.width  : 0.5;
      const ny = t ? (t.clientY - r.top)  / r.height : 0.5;
      (Module as ModuleEx)._web_menu_tap?.(nx, ny);
    }, { passive: false });
    container.appendChild(menuOverlay);
    _menuOverlay = menuOverlay;

    // Size and centre circular buttons. transform is handled by CSS so that
    // the .pressed scale animation works without fighting inline styles.
    function sizeCircleButtons(): void {
      const r = canvas.getBoundingClientRect();
      if (r.width === 0) return; // layout not ready yet
      const resized = layoutWidth > 0 && (r.width !== layoutWidth || r.height !== layoutHeight);
      layoutWidth = r.width; layoutHeight = r.height;
      if (_oneHand && resized) _resetTouchGestures?.();
      const diam = Math.min(r.width, r.height) * 0.14;
      const radius = diam / 2;
      const mineX = Math.min(r.width * 0.90, r.width - 2 * radius);
      const shootX = Math.min(r.width * 0.75, mineX - 2.5 * radius);
      const rowY = Math.min(r.height * 0.80, r.height - 3.6 * radius);
      // One hand: the three action circles sit on the arc around the
      // latest joystick base (viewport pixels, no handedness re-mirror).
      const arc = _oneHand && activeActionFingers.size === 0
          ? oneHandArc(r, radius)?.pts : null;
      for (const button of circleButtons) {
        const { el, d } = button;
        let { cx, cy } = button;
        // The joystick may move under another finger, but held buttons
        // remain at the locations their fingers actually pressed.
        if (_oneHand && !el.classList.contains("touch-pause") && !arc) continue;
        if (arc && !el.classList.contains("touch-pause")) {
          const i = el.classList.contains("touch-mine") ? 0
                  : el.classList.contains("touch-boost") ? 1
                  : el.classList.contains("touch-teleport") ? 2 : -1;
          if (i >= 0) {
            cx = (arc[i].x - r.left) / r.width;
            cy = (arc[i].y - r.top) / r.height;
          }
        } else if (!el.classList.contains("touch-pause")) {
          let x = (shootX + mineX) / 2;
          let y = rowY;
          if (el.classList.contains("touch-shoot")) x = shootX;
          if (el.classList.contains("touch-mine")) x = mineX;
          if (el.classList.contains("touch-boost")) y -= 2.2 * radius;
          if (el.classList.contains("touch-teleport")) y += 2.2 * radius;
          cx = bcx(x / r.width);
          cy = y / r.height;
        }
        const buttonDiam = el.classList.contains("touch-pause")
            ? Math.min(r.width, r.height) * 0.19 : diam;
        el.style.width  = `${buttonDiam * d}px`;
        el.style.height = `${buttonDiam * d}px`;
        el.style.left   = `${r.left + r.width * cx}px`;
        el.style.top    = `${r.top + r.height * cy}px`;
      }
      if (joyFinger === null) positionJoyPlaceholder();
    }

    // Use ResizeObserver so buttons are sized correctly on initial layout
    // (requestAnimationFrame fires too early, before the canvas has its final size).
    positionActionButtons = sizeCircleButtons;
    _resizeObserver?.disconnect();
    _resizeObserver = new ResizeObserver(sizeCircleButtons);
    _resizeObserver.observe(canvas);
    return sizeCircleButtons;
  }

  // TEST-SLICE-END: touch_one_hand_web.cjs
  // Tracks the active resize listener so it can be removed on rebuild.
  let _resizeFn: (() => void) | null = null;
  let _resizeObserver: ResizeObserver | null = null;

  function applyTouchVisibility(): void {
    _resetTouchGestures?.();
    const tc = document.getElementById("touch-controls")!;
    if (_resizeFn) { window.removeEventListener("resize", _resizeFn); _resizeFn = null; }
    _resizeObserver?.disconnect(); _resizeObserver = null;
    if (TOUCH_MEDIA.matches) {
      tc.style.display = "block";
      _resizeFn = buildTouchControls();
      window.addEventListener("resize", _resizeFn);
      setMenuMode(true); // Start in menu: hide action buttons, show tap overlay
    } else {
      tc.style.display = "none";
    }
  }

  // Registered once: callbacks always reset the current UI after a rebuild.
  document.addEventListener("visibilitychange", () => {
    if (document.hidden) _resetTouchGestures?.();
  });
  window.addEventListener("pagehide", () => _resetTouchGestures?.());

  TOUCH_MEDIA.addEventListener("change", applyTouchVisibility);
  applyTouchVisibility();

  // ---- Focus canvas on first interaction so keyboard works ----
  document.addEventListener(
    "pointerdown",
    () => canvas.focus(),
    { once: false }
  );
})();
