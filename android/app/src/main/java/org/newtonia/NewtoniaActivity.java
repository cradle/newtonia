package org.newtonia;

// NewtoniaActivity extends SDL's SDLActivity.
// SDLActivity sets up the EGL surface, event loop bridge, and calls
// SDL_main() in the native library.

import android.content.Context;
import android.content.Intent;
import android.content.pm.ApplicationInfo;
import android.content.SharedPreferences;
import android.content.res.Configuration;
import android.media.AudioAttributes;
import android.media.AudioFocusRequest;
import android.media.AudioManager;
import android.net.Uri;
import android.net.wifi.WifiManager;
import android.os.Build;
import android.os.Bundle;
import android.os.VibrationEffect;
import android.os.Vibrator;
import android.os.VibratorManager;
import android.provider.Settings;
import android.system.Os;
import android.util.Log;
import android.view.Display;
import android.view.DisplayCutout;

import com.android.installreferrer.api.InstallReferrerClient;
import com.android.installreferrer.api.InstallReferrerStateListener;
import com.android.installreferrer.api.ReferrerDetails;

import org.libsdl.app.SDLActivity;
import org.libsdl.app.SDLAudioManager;
import org.libsdl.app.SDLSurface;

public class NewtoniaActivity extends SDLActivity {

    // Device's native audio output parameters, populated in onCreate() from
    // AudioManager so the native layer can open SDL2_mixer at the optimal
    // sample rate and buffer size for this hardware.
    static int sOptimalSampleRate      = 48000;
    static int sOptimalFramesPerBuffer = 512;

    // Display-cutout safe insets in physical px (the fullscreen surface
    // extends under the camera notch/punch-hole). Read by the native layer
    // like the audio params above; updated on rotation via
    // onConfigurationChanged, which android_main follows with a JNI re-read
    // on the SDL resize event.
    static int sSafeInsetTop = 0, sSafeInsetBottom = 0;
    static int sSafeInsetLeft = 0, sSafeInsetRight = 0;

    // Display.getCutout() (API 29+) already reflects the current rotation,
    // and is callable synchronously from any lifecycle point — unlike the
    // window insets, which need a listener and an attached window. Below
    // API 30 the insets stay 0: the window only extends under the cutout
    // from 30 up (LAYOUT_IN_DISPLAY_CUTOUT_MODE_ALWAYS, set by the patched
    // SDLActivity — android/app/build.gradle patchSdlJava), and on 28/29 a
    // fullscreen window is laid out beside the notch, so reporting its
    // depth there would inset the HUD twice.
    private void updateSafeInsets() {
        if (Build.VERSION.SDK_INT < 30) return;
        try {
            Display d = getWindowManager().getDefaultDisplay();
            DisplayCutout c = d != null ? d.getCutout() : null;
            sSafeInsetTop    = c != null ? c.getSafeInsetTop()    : 0;
            sSafeInsetBottom = c != null ? c.getSafeInsetBottom() : 0;
            sSafeInsetLeft   = c != null ? c.getSafeInsetLeft()   : 0;
            sSafeInsetRight  = c != null ? c.getSafeInsetRight()  : 0;
        } catch (Exception ignored) {
            // Best-effort: without the insets the HUD keeps its edge layout.
        }
    }

    // Haptics (haptics.cpp): one short buzz on the phone's own motor, called
    // from the game thread over JNI. amplitude is 1..255, used where the
    // motor can vary it. Never throws back into native code.
    private Vibrator mVibrator;

    @SuppressWarnings("deprecation")
    public void vibrate(int ms, int amplitude) {
        try {
            if (mVibrator == null) {
                if (Build.VERSION.SDK_INT >= 31) {
                    VibratorManager vm =
                        (VibratorManager) getSystemService(Context.VIBRATOR_MANAGER_SERVICE);
                    if (vm != null) mVibrator = vm.getDefaultVibrator();
                } else {
                    mVibrator = (Vibrator) getSystemService(Context.VIBRATOR_SERVICE);
                }
            }
            Vibrator v = mVibrator;
            if (v == null || !v.hasVibrator() || ms <= 0) return;
            if (Build.VERSION.SDK_INT >= 26) {
                int amp = v.hasAmplitudeControl()
                    ? Math.max(1, Math.min(255, amplitude))
                    : VibrationEffect.DEFAULT_AMPLITUDE;
                v.vibrate(VibrationEffect.createOneShot(ms, amp));
            } else {
                v.vibrate(ms);
            }
        } catch (Exception e) {
            Log.w("Newtonia", "vibrate failed: " + e);
        }
    }

    // Audio focus. SDL plays through its own output stream and never asks
    // the system for focus, so the game sounded OVER whatever was playing
    // before it: a car's media source kept going under Newtonia (Visteon
    // review ALLGO31084-20001, 2026-12-03), and a phone's music app did
    // the same. Now the activity requests focus every time it comes to
    // the front and gives it back when it leaves (the previous app may
    // then resume), and tells the native mixer how loud it may be:
    //   2 full    focus held
    //   1 ducked  another app speaks over us for a moment (navigation,
    //             assistant) and the system asked us to duck: from API 26
    //             it usually ducks us itself without asking
    //   0 silent  another app took playback (a call, the user starting
    //             media), or the request was refused or delayed
    // android_main.cpp applies the level through AudioVolume's focus
    // scale. After a permanent loss the game stays silent until it is
    // next brought to the front, as Android's focus guidance asks: the
    // player chose the other app's audio.
    static final int FOCUS_SILENT = 0, FOCUS_DUCKED = 1, FOCUS_FULL = 2;

    private static native void nativeAudioFocus(int level);

    private AudioManager mAudioManager;
    private Object mFocusRequest;  // AudioFocusRequest on API 26+
    private boolean mFocusRequested;

    private final AudioManager.OnAudioFocusChangeListener mFocusListener =
        new AudioManager.OnAudioFocusChangeListener() {
            @Override
            public void onAudioFocusChange(int change) {
                switch (change) {
                case AudioManager.AUDIOFOCUS_GAIN:
                    reportAudioFocus(FOCUS_FULL);
                    break;
                case AudioManager.AUDIOFOCUS_LOSS_TRANSIENT_CAN_DUCK:
                    // On API 26+ the system usually ducks us without
                    // calling here; when it does call, the policy wants
                    // the app to duck itself. AUDIOFOCUS_GAIN restores.
                    reportAudioFocus(FOCUS_DUCKED);
                    break;
                case AudioManager.AUDIOFOCUS_LOSS:
                    // Permanent: the system will not hand focus back, so
                    // drop the request; the next onResume asks again.
                    abandonAudioFocus();
                    reportAudioFocus(FOCUS_SILENT);
                    break;
                case AudioManager.AUDIOFOCUS_LOSS_TRANSIENT:
                default:
                    reportAudioFocus(FOCUS_SILENT);
                    break;
                }
            }
        };

    private void reportAudioFocus(int level) {
        Log.i("Newtonia", "audio focus level " + level);
        // A retired instance's focus is not the running game's.
        if (mRetired || SDLActivity.mBrokenLibraries) return;
        try {
            nativeAudioFocus(level);
        } catch (UnsatisfiedLinkError ignored) {}
    }

    @SuppressWarnings("deprecation")
    private void requestAudioFocus() {
        try {
            if (mAudioManager == null)
                mAudioManager = (AudioManager) getSystemService(Context.AUDIO_SERVICE);
            if (mAudioManager == null) {
                // No audio service, no focus: stay muted like a refused
                // request. The next onResume asks again.
                reportAudioFocus(FOCUS_SILENT);
                return;
            }
            int result;
            if (Build.VERSION.SDK_INT >= 26) {
                if (mFocusRequest == null) {
                    AudioAttributes attrs = new AudioAttributes.Builder()
                        .setUsage(AudioAttributes.USAGE_GAME)
                        .setContentType(AudioAttributes.CONTENT_TYPE_MUSIC)
                        .build();
                    mFocusRequest = new AudioFocusRequest.Builder(AudioManager.AUDIOFOCUS_GAIN)
                        .setAudioAttributes(attrs)
                        .setAcceptsDelayedFocusGain(true)
                        .setOnAudioFocusChangeListener(mFocusListener)
                        .build();
                }
                result = mAudioManager.requestAudioFocus((AudioFocusRequest) mFocusRequest);
            } else {
                result = mAudioManager.requestAudioFocus(
                    mFocusListener, AudioManager.STREAM_MUSIC, AudioManager.AUDIOFOCUS_GAIN);
            }
            mFocusRequested = true;
            // DELAYED (a call in progress) and FAILED both start silent;
            // a delayed grant arrives later as AUDIOFOCUS_GAIN.
            reportAudioFocus(result == AudioManager.AUDIOFOCUS_REQUEST_GRANTED
                             ? FOCUS_FULL : FOCUS_SILENT);
        } catch (Exception e) {
            // Treated like AUDIOFOCUS_REQUEST_FAILED: another app may still
            // own focus, so playing over it is the bug this fixes. Stay
            // muted; the next onResume asks again.
            Log.w("Newtonia", "audio focus request failed: " + e);
            reportAudioFocus(FOCUS_SILENT);
        }
    }

    @SuppressWarnings("deprecation")
    private void abandonAudioFocus() {
        if (!mFocusRequested || mAudioManager == null) return;
        mFocusRequested = false;
        try {
            if (Build.VERSION.SDK_INT >= 26) {
                if (mFocusRequest != null)
                    mAudioManager.abandonAudioFocusRequest((AudioFocusRequest) mFocusRequest);
            } else {
                mAudioManager.abandonAudioFocus(mFocusListener);
            }
        } catch (Exception ignored) {}
    }

    // Android Auto (parked games, PR #586) runs the activity on the car's
    // projected display, not the phone's own, and every frame we present
    // goes through Android Auto's video encoder before the car shows it.
    // android_main.cpp asks this on start and on every resize, and on a
    // non-default display presents without vsync (see car_display_sync
    // there): the projected display's buffer queue blocks the swap until
    // the encoder takes a frame, so with vsync every queued buffer is a
    // frame of input lag. Any failure answers false, the phone path.
    public boolean isOnExternalDisplay() {
        try {
            Display d = getWindowManager().getDefaultDisplay();
            if (d == null) return false;
            boolean ext = d.getDisplayId() != Display.DEFAULT_DISPLAY;
            Log.i("Newtonia", "display id=" + d.getDisplayId() + " name=" + d.getName()
                  + " refresh=" + d.getRefreshRate() + (ext ? " (external)" : ""));
            return ext;
        } catch (Exception e) {
            return false;
        }
    }

    // High refresh rate: a 90/120 Hz phone hands an app 60 Hz unless the
    // window asks for more, so ask for the display's fastest mode at the
    // current resolution. The game loop takes wall-clock deltas and draws
    // once per vsync, so the sim runs at the same speed and only the
    // picture gets smoother. Not on a car's display (car_display_sync in
    // android_main.cpp paces that one itself). The system can still hold
    // the rate down (battery saver, thermal limits, a user's 60 Hz
    // setting); this is a request, never a requirement.
    private void requestHighRefreshRate() {
        try {
            Display d = getWindowManager().getDefaultDisplay();
            if (d == null || d.getDisplayId() != Display.DEFAULT_DISPLAY) return;
            Display.Mode cur = d.getMode();
            Display.Mode best = cur;
            for (Display.Mode m : d.getSupportedModes()) {
                if (m.getPhysicalWidth() != cur.getPhysicalWidth()
                    || m.getPhysicalHeight() != cur.getPhysicalHeight()) continue;
                if (m.getRefreshRate() > best.getRefreshRate() + 0.5f) best = m;
            }
            android.view.WindowManager.LayoutParams lp = getWindow().getAttributes();
            if (lp.preferredDisplayModeId != best.getModeId()) {
                lp.preferredDisplayModeId = best.getModeId();
                getWindow().setAttributes(lp);
            }
            Log.i("Newtonia", "refresh: asked for " + best.getRefreshRate() + " Hz at "
                  + best.getPhysicalWidth() + "x" + best.getPhysicalHeight()
                  + " (display was " + cur.getRefreshRate() + " Hz)");
        } catch (Exception e) {
            Log.w("Newtonia", "refresh request failed: " + e);
        }
    }

    @Override
    public void onConfigurationChanged(final Configuration newConfig) {
        if (mRetired) { retiredCall(new Runnable() { public void run() { NewtoniaActivity.super.onConfigurationChanged(newConfig); } }); return; }
        super.onConfigurationChanged(newConfig);
        updateSafeInsets();
    }

    // Soft-keyboard coverage for the lobby's touch layout: fraction of the
    // window height the keyboard covers, 0 when hidden (android_main.cpp
    // stores it; net_lobby.cpp lifts the LAN tap bands clear of it).
    private static native void nativeKeyboardFraction(float fraction);

    // Hands a co-op join link's room code to the native invite layer
    // (android_main.cpp → Invites::note_accepted). Invite entry points first
    // check SDL's library-load/version status before calling native code.
    private static native void nativeAcceptInvite(String code);

    // Launcher shortcuts (res/xml/shortcuts.xml): hands the tapped one's id
    // to launch_shortcut.cpp, which Menu::tick acts on. Cold launch from
    // onCreate, warm from onNewIntent.
    private static native void nativeLaunchShortcut(String id);

    static final String SHORTCUT_ACTION = "org.newtonia.SHORTCUT";

    private void handleShortcutIntent(Intent intent) {
        if (intent == null || !SHORTCUT_ACTION.equals(intent.getAction())) return;
        String id = intent.getStringExtra("shortcut");
        if (id == null || id.isEmpty() || SDLActivity.mBrokenLibraries) return;
        try {
            nativeLaunchShortcut(id);
        } catch (UnsatisfiedLinkError error) {
            Log.w("Newtonia", "Shortcut handoff failed: native symbol unavailable", error);
        }
    }

    // TEST-SLICE-BEGIN: android_install_referrer.py
    // Pull ?code= out of a https://newtonia.metonymous.com/join?code=XXXX
    // App Link intent and forward it. Safe to call with any intent.
    private void handleInviteIntent(Intent intent) {
        if (intent == null) return;
        Uri data = intent.getData();
        if (data == null) return;
        String code = data.getQueryParameter("code");
        if (code != null && !code.isEmpty()) {
            acceptInviteSafely(code);
        }
    }

    private void acceptInviteSafely(String code) {
        if (SDLActivity.mBrokenLibraries) return;
        try {
            nativeAcceptInvite(code);
        } catch (UnsatisfiedLinkError error) {
            // Last resort if JNI is unavailable despite SDL's readiness
            // flag. Known load/version failures are skipped above.
            Log.w("Newtonia", "Invite handoff failed: native symbol unavailable", error);
        }
    }

    // Deferred deep link (task #145): a join link tapped on a phone WITHOUT
    // the game routes to the Play Store with the room code riding the
    // install referrer (&referrer=code%3DXXXX on the store URL — the /join
    // page builds it). The Play Store preserves that string across the
    // install; on first launch we read it back and hand the code to the
    // same native invite path a tapped App Link uses. One-shot: a stored
    // flag stops every later launch from re-consuming a stale code, but a
    // TRANSIENT service failure leaves the flag unset so the next launch
    // retries (the referrer itself persists ~90 days server-side). That
    // retry has no natural end, so a code first read weeks after install
    // would arrive too — referrerFresh() below drops one whose store click
    // is older than a room can live, instead of jumping the player into a
    // dead-room card on a launch where they tapped nothing (#559).
    private void checkInstallReferrer() {
        if (SDLActivity.mBrokenLibraries) return;
        final SharedPreferences prefs =
            getSharedPreferences("newtonia", Context.MODE_PRIVATE);
        if (prefs.getBoolean("install_referrer_checked", false)) return;
        final InstallReferrerClient client =
            InstallReferrerClient.newBuilder(this).build();
        client.startConnection(new InstallReferrerStateListener() {
            @Override
            public void onInstallReferrerSetupFinished(int responseCode) {
                try {
                    // SDL may have been recreated since the bind started.
                    if (SDLActivity.mBrokenLibraries) return;
                    String code = null;
                    if (responseCode ==
                        InstallReferrerClient.InstallReferrerResponse.OK) {
                        ReferrerDetails details = client.getInstallReferrer();
                        code = referrerCode(details.getInstallReferrer());
                        if (code != null &&
                            !referrerFresh(details.getReferrerClickTimestampSeconds(),
                                           details.getInstallBeginTimestampSeconds(),
                                           System.currentTimeMillis() / 1000)) {
                            // The room is certainly gone: take the no-invite
                            // path below (checked with apply(), no jump).
                            // Logged without the code so a field report of
                            // "install-to-join did nothing" has a trace.
                            Log.i("Newtonia",
                                  "Install referrer invite is older than a room's lifetime; not joining");
                            code = null;
                        }
                    } else if (responseCode ==
                               InstallReferrerClient.InstallReferrerResponse
                                   .SERVICE_UNAVAILABLE ||
                               responseCode ==
                               InstallReferrerClient.InstallReferrerResponse
                                   .SERVICE_DISCONNECTED) {
                        return;  // transient: retry next launch
                    }

                    // Lifecycle entry points and Play setup callbacks run on
                    // the main thread. Recheck for a prior completed callback,
                    // but never lock prefs across commit(): on API 21-25 the
                    // framework's disk writer needs that same monitor.
                    if (prefs.getBoolean("install_referrer_checked", false)) return;
                    if (code == null) {
                        // Organic installs and permanent setup failures have
                        // no invite to replay. Avoid blocking the UI on disk;
                        // re-reading after a crash before flush is harmless.
                        prefs.edit().putBoolean("install_referrer_checked", true).apply();
                        return;
                    }
                    // One small synchronous write, before native handoff:
                    // process death after delivery must not replay it.
                    // A crash between commit and handoff can lose auto-join;
                    // the player can still re-tap the original App Link.
                    if (!prefs.edit()
                        .putBoolean("install_referrer_checked", true)
                        .commit()) {
                        // A failed commit still updates Android's memory
                        // cache. Restore it so a later attempt can retry;
                        // never deliver without a confirmed durable flag.
                        prefs.edit().putBoolean("install_referrer_checked", false).apply();
                        return;
                    }
                    acceptInviteSafely(code);
                } catch (Exception ignored) {
                    // Best-effort: read failures leave the flag unset, while
                    // handoff failures leave the durable flag consumed.
                } finally {
                    try { client.endConnection(); } catch (Exception ignored) {}
                }
            }
            @Override
            public void onInstallReferrerServiceDisconnected() {
                // Retry happens naturally on the next launch (flag unset).
            }
        });
    }

    // Extract a room code from a referrer string like "code=XXXX" (the Play
    // Store URL-decodes the %3D once) or "utm_source=...&code=XXXX". Codes
    // are short upper-alnum; anything else is not ours.
    private static String referrerCode(String referrer) {
        if (referrer == null) return null;
        for (String kv : referrer.split("&")) {
            int eq = kv.indexOf('=');
            if (eq <= 0) continue;
            if (!kv.substring(0, eq).equals("code")) continue;
            String v = kv.substring(eq + 1).trim().toUpperCase();
            if (v.matches("[A-Z0-9]{1,8}")) return v;
        }
        return null;
    }

    // How old a deferred invite's store click may be and still be worth a
    // join. The signalling worker's ROOM_TTL_MS (signal/src/worker.js) is
    // 24 h from room CREATION, a hard cap that holds even while the host's
    // socket stays live — and the click that carried the code happened
    // AFTER the room was created, so a click older than this names a room
    // that no longer exists. Exact on purpose, no multiple: a longer window
    // admits only certainly-dead codes, a shorter one could drop a live
    // invite. Keep in step with the worker if its TTL moves.
    static final long INVITE_MAX_AGE_SECONDS = 24 * 60 * 60;

    // Click time is the honest "did the player mean this recently" signal;
    // install-begin time is the fallback when Play reports the click as 0
    // (unknown). Both unknown, or a device clock that ran backwards, count
    // as FRESH: the gate exists to drop codes that are certainly dead,
    // never to lose a live one. Pure, so the harness can pin the boundary.
    static boolean referrerFresh(long clickSeconds, long installSeconds,
                                 long nowSeconds) {
        long stamp = clickSeconds > 0 ? clickSeconds : installSeconds;
        if (stamp <= 0) return true;
        return nowSeconds - stamp <= INVITE_MAX_AGE_SECONDS;
    }
    // TEST-SLICE-END: android_install_referrer.py

    // Debug bridge: Android processes fork from zygote, so `adb shell` env
    // vars never reach the app. Intent extras named NEWTONIA_* are copied
    // into this process's environment instead, making every desktop debug
    // knob (NEWTONIA_BETA, NEWTONIA_START_GENERATION, NEWTONIA_ALL_WEAPONS,
    // ...) reachable on device:
    //   adb shell am start -S -n org.newtonia/.NewtoniaActivity \
    //       --es NEWTONIA_BETA 1 --es NEWTONIA_START_GENERATION 9
    // (-S force-stops first so a FRESH process reads the extras; a warm
    // resume keeps its old environment.) Runs before super.onCreate so the
    // env is set before any native code can read it. getenv is what the
    // native layer uses, so no JNI is needed.
    //
    // DEBUG BUILDS ONLY. This activity is exported (launcher + App Links
    // filters), so any app on the device can start it with extras — and
    // the knobs include NEWTONIA_SIGNAL_URL / NEWTONIA_BOARD_URL /
    // NEWTONIA_NET_TLS_INSECURE, which point the credential-carrying
    // sockets at an attacker or strip their verification. The store build
    // therefore ignores the bridge entirely (BuildConfig.DEBUG_EXTRAS is
    // false there; true for debug and the -PdebugSign tester APK), and a
    // debuggable install accepts it regardless (security review
    // 2026-09-08, F1). Invite links (handleInviteIntent) are unaffected.
    private boolean debugExtrasAllowed() {
        if (BuildConfig.DEBUG_EXTRAS) return true;
        ApplicationInfo info = getApplicationInfo();
        return info != null && (info.flags & ApplicationInfo.FLAG_DEBUGGABLE) != 0;
    }

    private void applyEnvExtras(Intent intent) {
        if (!debugExtrasAllowed()) return;
        if (intent == null || intent.getExtras() == null) return;
        Bundle extras = intent.getExtras();
        for (String key : extras.keySet()) {
            if (!key.startsWith("NEWTONIA_")) continue;
            Object v = extras.get(key);
            if (v == null) continue;
            try {
                Os.setenv(key, String.valueOf(v), true);
            } catch (Exception ignored) {}  // ErrnoException: skip, don't crash
        }
    }

    // LAN discovery beacons (net_lan.cpp) carry a host name for the
    // joiner's row/band; native gethostname() is a bare "localhost" on
    // Android, so export the user-visible device name over the same env
    // bridge the adb debug extras use (native reads NEWTONIA_DEVICE_NAME
    // and sanitizes it into the game font). Skipped if the var is
    // already set — an adb --es NEWTONIA_DEVICE_NAME override wins.
    private void exportDeviceName() {
        try {
            if (Os.getenv("NEWTONIA_DEVICE_NAME") != null) return;
            String name = Settings.Global.getString(
                getContentResolver(), Settings.Global.DEVICE_NAME);
            if (name == null || name.isEmpty())
                name = Settings.Secure.getString(getContentResolver(),
                                                 "bluetooth_name");
            if (name == null || name.isEmpty()) name = Build.MODEL;
            if (name != null && !name.isEmpty())
                Os.setenv("NEWTONIA_DEVICE_NAME", name, true);
        } catch (Exception ignored) {
            // Best-effort: native falls back to its NEWTONIA default.
        }
    }

    // Google Play Games on PC (the Windows client): export NEWTONIA_PC_MODE=1
    // so the native side plays like the desktop build — keyboard and mouse,
    // no touch OSD (android_pc.h). HPE_EXPERIENCE is Google's documented
    // system feature for that client. Skipped if already set, so a debug
    // APK's adb --es NEWTONIA_PC_MODE 1 (or 0) forces either layout.
    private void exportPcMode() {
        try {
            if (Os.getenv("NEWTONIA_PC_MODE") != null) return;
            if (getPackageManager().hasSystemFeature(
                    "com.google.android.play.feature.HPE_EXPERIENCE"))
                Os.setenv("NEWTONIA_PC_MODE", "1", true);
        } catch (Exception ignored) {
            // Best-effort: native falls back to the touch build.
        }
    }


    // One game per process. SDL2 keeps its whole native app in statics: one
    // SDL_main thread, one window, one audio device, one pause/resume
    // semaphore pair. Android can still create a SECOND NewtoniaActivity
    // while the first one lives (singleTask notwithstanding): Android Auto
    // did exactly that on a car launch (2026-12-04 ANR record: the first
    // instance's SDL_main paused in the background, a second SDL_main
    // started, quit at once and hung in SDL_AudioQuit on the first one's
    // paused audio thread, and the first instance's onDestroy then joined
    // that thread on the UI thread forever: a black screen, then "isn't
    // responding"). SDL.initialize() in the new instance's onCreate also
    // forgets the old SDL_main thread, so nothing would ever stop it.
    //
    // So the newcomer retires the earlier instance before SDL sets itself
    // up: it ends the old SDL_main the way SDL's own onDestroy would (send
    // quit, wait for the thread), which also finishes the old activity
    // (SDLMain.run calls finish() on it), and marks it retired so its later
    // lifecycle and surface callbacks stay out of the native layer the new
    // instance now owns.
    private static final String TAG = "Newtonia";
    private static final long RETIRE_WAIT_MS = 3000;
    private volatile boolean mRetired;
    // Set once SDLActivity.onCreate has run SDL's JNI setup (the
    // pause/resume semaphores and activity mutex), cleared when they are
    // freed: by SDL's own onDestroy, or by the handoff below.
    private boolean mOwnsJni;

    private void retireEarlierInstance() {
        SDLActivity earlier = mSingleton;
        Thread thread = mSDLThread;
        if (earlier == null || earlier == this || mBrokenLibraries) return;
        if (earlier instanceof NewtoniaActivity)
            ((NewtoniaActivity) earlier).mRetired = true;
        // SDL's audio-device callback is one static object, and this
        // instance's SDL setup replaces it: unregister the earlier one now,
        // while SDL still holds it (the earlier onDestroy could only reach
        // the replacement).
        try {
            SDLAudioManager.release(earlier);
        } catch (Exception e) {
            Log.w(TAG, "releasing the earlier audio device callback failed: " + e);
        }
        if (thread != null && thread.isAlive()) {
            Log.w(TAG, "an earlier game screen is still running; ending it first");
            try {
                nativeSendQuit();
                thread.join(RETIRE_WAIT_MS);
            } catch (Throwable t) {
                Log.w(TAG, "ending the earlier game screen failed: " + t);
            }
            if (thread.isAlive()) {
                // Starting a second SDL_main beside it is the deadlock above.
                // Closing the app is better than a frozen screen: the next
                // tap starts clean.
                Log.e(TAG, "the earlier game screen did not end; closing the app");
                android.os.Process.killProcess(android.os.Process.myPid());
            }
            Log.i(TAG, "earlier game screen ended");
        }
        // The rest of SDL's own onDestroy, which the retired instance skips:
        // free the pause/resume semaphores and activity mutex before this
        // instance's JNI setup makes new ones. SDLActivity.onCreate sets
        // them up before any surface exists, so an earlier screen owns them
        // even when its SDL thread never started.
        if (earlier instanceof NewtoniaActivity && ((NewtoniaActivity) earlier).mOwnsJni) {
            ((NewtoniaActivity) earlier).mOwnsJni = false;
            try {
                nativeQuit();
            } catch (Throwable t) {
                Log.w(TAG, "native teardown of the earlier game screen failed: " + t);
            }
        }
        // SDL's HID manager is one static, reference-counted per activity:
        // drop the earlier screen's reference now, before this instance
        // acquires its own, and keep the retired screen's callbacks away
        // from the replacement's (withoutHid below).
        if (mHIDDeviceManager != null) {
            try {
                org.libsdl.app.HIDDeviceManager.release(mHIDDeviceManager);
            } catch (Exception e) {
                Log.w(TAG, "releasing the earlier HID manager failed: " + e);
            }
            mHIDDeviceManager = null;
        }
        // SDLMain.run finishes it when its thread ends; one whose thread
        // never started (a second launch before its surface was ready)
        // must be finished here, or returning to it would show a screen
        // whose callbacks are all switched off.
        if (!earlier.isFinishing()) earlier.finish();
    }

    // SDLActivity.onStart/onStop/onPause/onResume write SDL's static
    // native state (next state, "resume called") before they look at the
    // libraries switch, so a retired instance's late call would stop the
    // replacement's SDL thread from starting. Retired instances skip them.
    @Override
    protected void pauseNativeThread() {
        if (!mRetired) super.pauseNativeThread();
    }

    @Override
    protected void resumeNativeThread() {
        if (!mRetired) super.resumeNativeThread();
    }

    // Runs a retired instance's SDLActivity callback with SDL's "libraries
    // broken" switch on, which makes every one of them skip the native
    // calls (pause/resume of the SDL thread, focus, the onDestroy join and
    // nativeQuit). UI thread only, like every caller and like the new
    // instance's own SDL calls, so the switch can't be seen by anyone else.
    private void retiredCall(final Runnable r) {
        withoutHid(new Runnable() {
            public void run() {
                boolean was = mBrokenLibraries;
                mBrokenLibraries = true;
                try {
                    r.run();
                } finally {
                    mBrokenLibraries = was;
                }
            }
        });
    }

    // SDLActivity's onPause/onResume freeze and thaw the static HID
    // manager, and its onDestroy releases and clears it, all before any
    // libraries check. For a retired screen that manager is the
    // replacement's: hide it for the call. UI thread only, like the rest.
    private static void withoutHid(Runnable r) {
        org.libsdl.app.HIDDeviceManager held = mHIDDeviceManager;
        mHIDDeviceManager = null;
        try {
            r.run();
        } finally {
            mHIDDeviceManager = held;
        }
    }

    // The retired instance's own surface tears down after the new one has
    // made its window; SDL's callbacks would pause the new game and destroy
    // its EGL surface.
    @Override
    protected SDLSurface createSDLSurface(Context context) {
        return new SDLSurface(context) {
            @Override
            public void surfaceCreated(android.view.SurfaceHolder holder) {
                if (!mRetired) super.surfaceCreated(holder);
            }
            @Override
            public void surfaceChanged(android.view.SurfaceHolder holder,
                                       int format, int width, int height) {
                if (!mRetired) super.surfaceChanged(holder, format, width, height);
            }
            @Override
            public void surfaceDestroyed(android.view.SurfaceHolder holder) {
                if (!mRetired) super.surfaceDestroyed(holder);
            }
        };
    }

    @Override
    public void onWindowFocusChanged(final boolean hasFocus) {
        if (mRetired) { retiredCall(new Runnable() { public void run() { NewtoniaActivity.super.onWindowFocusChanged(hasFocus); } }); return; }
        super.onWindowFocusChanged(hasFocus);
    }

    @Override
    public void onLowMemory() {
        if (mRetired) { retiredCall(new Runnable() { public void run() { NewtoniaActivity.super.onLowMemory(); } }); return; }
        super.onLowMemory();
    }

    @Override
    protected void onDestroy() {
        if (!mRetired) {
            // SDL's onDestroy frees the JNI resources (nativeQuit).
            mOwnsJni = false;
            super.onDestroy();
            return;
        }
        retiredCall(new Runnable() { public void run() { NewtoniaActivity.super.onDestroy(); } });
        // SDLActivity.onDestroy unregisters SDL's audio-device callback,
        // which is static and now the replacement's (the earlier one was
        // released at the handoff): put the replacement's back.
        SDLActivity current = mSingleton;
        if (current != null && current != this) {
            try {
                SDLAudioManager.setContext(current);
            } catch (Exception e) {
                Log.w(TAG, "restoring the audio device callback failed: " + e);
            }
        }
    }

    @Override
    protected void onCreate(Bundle savedInstanceState) {
        retireEarlierInstance();
        applyEnvExtras(getIntent());
        exportDeviceName();
        exportPcMode();
        super.onCreate(savedInstanceState);
        mOwnsJni = !mBrokenLibraries;

        AudioManager am = (AudioManager) getSystemService(Context.AUDIO_SERVICE);
        if (am != null) {
            String sr  = am.getProperty(AudioManager.PROPERTY_OUTPUT_SAMPLE_RATE);
            String fpb = am.getProperty(AudioManager.PROPERTY_OUTPUT_FRAMES_PER_BUFFER);
            // OEM audio HALs supply these strings; a malformed value must
            // fall back to the defaults, not crash onCreate.
            try {
                if (sr  != null) sOptimalSampleRate      = Integer.parseInt(sr);
                if (fpb != null) sOptimalFramesPerBuffer = Integer.parseInt(fpb);
            } catch (NumberFormatException ignored) {}
        }

        updateSafeInsets();
        requestHighRefreshRate();

        // Report soft-keyboard coverage on every layout pass: the visible
        // display frame shrinks by the keyboard's height while it is up
        // (immersive mode keeps the frame full-height otherwise), and the
        // lobby lifts its LAN tap bands clear of the reported fraction.
        // Registered after super.onCreate so the native lib is loaded.
        final android.view.View decor = getWindow().getDecorView();
        decor.getViewTreeObserver().addOnGlobalLayoutListener(
            new android.view.ViewTreeObserver.OnGlobalLayoutListener() {
                @Override
                public void onGlobalLayout() {
                    android.graphics.Rect visible = new android.graphics.Rect();
                    decor.getWindowVisibleDisplayFrame(visible);
                    int h = decor.getHeight();
                    float f = h > 0
                        ? Math.max(0f, (h - visible.bottom) / (float) h)
                        : 0f;
                    try {
                        nativeKeyboardFraction(f);
                    } catch (UnsatisfiedLinkError ignored) {}
                }
            });

        // Cold launch from a tapped join link.
        handleInviteIntent(getIntent());
        handleShortcutIntent(getIntent());

        // First launch after a Play Store install: recover a join code that
        // rode the install referrer (async; no-op on every later launch).
        // If this launch ALSO carried an App Link intent, both feed the
        // same pending-code slot and the menu poll drains one — the codes
        // are identical in that scenario, so order doesn't matter.
        checkInstallReferrer();
    }

    // Warm launch: singleTask (AndroidManifest) delivers a join link tapped
    // while the game is already running here instead of spawning a new task.
    @Override
    protected void onNewIntent(Intent intent) {
        super.onNewIntent(intent);
        setIntent(intent);
        handleInviteIntent(intent);
        handleShortcutIntent(intent);
    }

    // LAN co-op discovery (net_lan.cpp): Android wifi drivers filter
    // broadcast/multicast UDP unless a MulticastLock is held, so the
    // native beacon browse would hear nothing. Held only while the app
    // is foreground (acquire in onResume, release in onPause) — the
    // lobby is the only consumer and it never runs backgrounded. Needs
    // CHANGE_WIFI_MULTICAST_STATE (AndroidManifest, install-time grant).
    private WifiManager.MulticastLock multicastLock;

    @Override
    protected void onResume() {
        if (mRetired) {
            withoutHid(new Runnable() { public void run() { NewtoniaActivity.super.onResume(); } });
            return;
        }
        super.onResume();
        // Refresh the Play Games backend's activity reference (a recreated
        // activity resumes before the native side re-runs its init) and
        // retry sign-in / flush queued earns after backgrounding.
        PlayGamesAchievements.onResume(this);
        // Cloud sync (cloud_sync.h): re-read the Play Games saved game, in
        // case another device pushed while the game was away.
        PlayGamesSaves.onResume(this);
        // The display may have changed while away (a foldable's other
        // screen, a mode the system switched); ask again.
        requestHighRefreshRate();
        // Take audio focus back from whatever played while we were away.
        requestAudioFocus();
        try {
            if (multicastLock == null) {
                WifiManager wm = (WifiManager)
                    getApplicationContext().getSystemService(Context.WIFI_SERVICE);
                if (wm != null) {
                    multicastLock = wm.createMulticastLock("newtonia-lan");
                    multicastLock.setReferenceCounted(false);
                }
            }
            if (multicastLock != null) multicastLock.acquire();
        } catch (Exception ignored) {
            // Best-effort: without the lock LAN discovery may miss beacons
            // on some devices, but nothing else is affected.
        }
    }

    @Override
    protected void onPause() {
        if (mRetired) {
            // Its own focus request goes; the level belongs to the new game.
            abandonAudioFocus();
            try {
                if (multicastLock != null && multicastLock.isHeld())
                    multicastLock.release();
            } catch (Exception ignored) {}
            withoutHid(new Runnable() { public void run() { NewtoniaActivity.super.onPause(); } });
            return;
        }
        // Hand audio focus back so the app the player switches to (or the
        // one we interrupted) plays alone; SDL pauses our output anyway.
        abandonAudioFocus();
        reportAudioFocus(FOCUS_SILENT);
        try {
            if (multicastLock != null && multicastLock.isHeld())
                multicastLock.release();
        } catch (Exception ignored) {}
        super.onPause();
    }

    @Override
    protected String[] getLibraries() {
        // SDL2 and SDL2_mixer must be listed before the game library so they
        // are loaded first by the class loader.
        return new String[]{
            "SDL2",
            "SDL2_mixer",
            "newtonia"      // our CMake target
        };
    }

    @Override
    protected String getMainSharedObject() {
        return "libnewtonia.so";
    }

    @Override
    protected String getMainFunction() {
        return "SDL_main";
    }
}
