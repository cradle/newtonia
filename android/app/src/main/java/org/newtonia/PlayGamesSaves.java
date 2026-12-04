package org.newtonia;

// Java half of the Android cloud sync (cloud_sync.h): one Play Games saved
// game holds the bundle of savegame.dat, stats.dat and highscore.dat. The
// native half — android_cloud_sync.cpp — owns every merge decision; this
// class moves bytes, folding them with nativeMergeBundles (the same
// max/OR/newest-stamp rules as the local merge, pure and thread-safe):
//   pull: open the saved game, hand its bytes to nativeCloudData, close it.
//   push: open it, fold what it holds INTO the bundle native passed, commit
//         the fold — so a bundle built from an older read never overwrites
//         progress another device uploaded since, and a stale queued push
//         is harmless.
// Conflicts are resolved manually by folding both versions together
// (RESOLUTION_POLICY_MOST_RECENTLY_MODIFIED would discard one side whole).
// It pulls at startup (init) and on every resume, and pushes whenever the
// native side's merge produced something the cloud lacks.
//
// Everything runs on the UI thread through a main-looper handler, one
// operation at a time (a saved game can only be open once): a pull wanted
// runs before a push waiting, since the pull's merge supersedes it, and a
// newer push folds into one still waiting. A failed operation (sign-in
// still settling at launch, offline, Saved Games off) is retried on a
// backing-off timer for about seven minutes, then waits for the next resume
// or local write — a bounded handful of log lines, never a loop. Each
// successful read and write logs one line (tag NewtoniaCloudSync).
//
// Needs Saved Games switched on in the Play Console's Play Games Services
// configuration. PlayGamesSdk.initialize() is PlayGamesAchievements' job;
// that init is posted to the same handler earlier, so it has run by the
// time anything here does.

import android.app.Activity;
import android.os.Handler;
import android.os.Looper;
import android.util.Log;

import java.util.Arrays;

import com.google.android.gms.common.api.ApiException;
import com.google.android.gms.common.api.CommonStatusCodes;
import com.google.android.gms.games.AuthenticationResult;
import com.google.android.gms.games.PlayGames;
import com.google.android.gms.games.SnapshotsClient;
import com.google.android.gms.games.snapshot.Snapshot;
import com.google.android.gms.games.snapshot.SnapshotContents;
import com.google.android.gms.games.snapshot.SnapshotMetadata;
import com.google.android.gms.games.snapshot.SnapshotMetadataChange;
import com.google.android.gms.tasks.OnCompleteListener;
import com.google.android.gms.tasks.Task;

public final class PlayGamesSaves {

    private static final String TAG = "NewtoniaCloudSync";
    private static final String SNAPSHOT = "newtonia_progress";
    private static final int POLICY = SnapshotsClient.RESOLUTION_POLICY_MANUAL;
    // A resolution can itself meet a newer conflict; give up past this and
    // let the next resume or write try again.
    private static final int MAX_RESOLVE_ROUNDS = 4;

    private static final Handler sUiHandler = new Handler(Looper.getMainLooper());

    private static volatile Activity sActivity;
    // Which native launch the next operation answers. Android can run
    // SDL_main again in this same process after a quit; native counts its
    // launches and passes the number to init(). Every copy and failure is
    // tagged with the launch current when its operation STARTED, so a
    // result of the last launch (an open still in flight at the quit, or a
    // resume pull that began before native init) can't release the next
    // launch's hold (PR #652 review).
    private static volatile int sLaunch;
    // UI thread only: the launch of the operation in progress. Taken when
    // the saved game is actually opened (after the sign-in check), from the
    // pull request it serves, so a request a newer launch made while an
    // older operation was still checking sign-in is answered under the
    // newer launch's tag instead of being consumed under the old one.
    private static int sOpLaunch;

    // UI thread only.
    private static boolean sBusy;
    // The newest launch that wants a pull, -1 for none. A request and its
    // launch are reserved together: a newer launch's request overwrites an
    // older one still waiting (its pull serves both).
    private static int sPullLaunch = -1;
    private static byte[] sPush;
    // Retries after a failure: sign-in often completes a few seconds after
    // launch, and a lost startup pull would leave the whole run unsynced
    // (native pushes nothing until a copy has arrived).
    private static final long[] RETRY_MS = {2000, 5000, 15000, 30000, 60000, 60000, 60000, 60000, 60000, 60000};
    private static int sRetry;
    private static boolean sSignInAsked;
    private static boolean sRetryPosted;

    // android_cloud_sync.cpp: the saved game's bytes (empty = just created).
    private static native void nativeCloudData(byte[] data, int launch);
    // android_cloud_sync.cpp: two bundles folded into one. Any thread.
    private static native byte[] nativeMergeBundles(byte[] a, byte[] b);
    // android_cloud_sync.cpp: an attempt ended without a copy, so the
    // menu's launch hold (CloudSync::first_sync_pending) stops waiting.
    private static native void nativeSyncFailed(int launch);

    // UI thread only. Never throws: it runs inside listeners.
    private static void syncFailed() {
        try {
            nativeSyncFailed(sOpLaunch);
        } catch (Throwable t) {
            Log.w(TAG, "reporting the failed sync failed", t);
        }
    }

    private PlayGamesSaves() {}

    // Native entry point (game thread), from CloudSync::init(), which arms
    // the launch hold first. Runs on every launch, re-entries included: the
    // pull it asks for is the one that answers this launch.
    public static void init(Activity activity, int launch) {
        sActivity = activity;
        sLaunch = launch;
        requestPull();
    }

    // NewtoniaActivity.onResume(): another device may have pushed while the
    // game was away.
    public static void onResume(Activity activity) {
        sActivity = activity;
        requestPull();
    }

    // Native entry point (game thread): the bundle to store.
    public static void push(final byte[] data) {
        sUiHandler.post(new Runnable() {
            @Override public void run() {
                sPush = sPush == null ? data : merge(sPush, data);
                sRetry = 0;
                pump();
            }
        });
    }

    private static void requestPull() {
        final int launch = sLaunch;
        sUiHandler.post(new Runnable() {
            @Override public void run() {
                if (launch > sPullLaunch) sPullLaunch = launch;
                sRetry = 0;
                pump();
            }
        });
    }

    // UI thread only: start the next operation if none is running.
    private static void pump() {
        if (sBusy || (sPullLaunch < 0 && sPush == null)) return;
        final Activity activity = sActivity;
        if (activity == null) return;
        sBusy = true;
        sOpLaunch = sPullLaunch >= 0 ? sPullLaunch : sLaunch;
        try {
            // Executor-less listener on purpose, as in PlayGamesAchievements:
            // the activity-scoped overload detaches at onStop and would wedge
            // sBusy for a check that completes in the background.
            PlayGames.getGamesSignInClient(activity).isAuthenticated()
                    .addOnCompleteListener(new OnCompleteListener<AuthenticationResult>() {
                @Override public void onComplete(Task<AuthenticationResult> task) {
                    boolean ok = task.isSuccessful()
                            && task.getResult().isAuthenticated();
                    if (!ok && task.isSuccessful() && askSignIn(activity)) return;
                    if (!ok) {
                        // One line per attempt: the retries are bounded,
                        // and a field report needs to see whether sign-in
                        // ever settled or the check itself failed.
                        Log.i(TAG, "not signed in to Play Games (attempt "
                                + (sRetry + 1) + (sRetry < RETRY_MS.length
                                        ? ", will retry)" : ", waiting for the next resume)")
                                + (task.isSuccessful() ? "" : ": " + task.getException()));
                        done(false);
                        return;
                    }
                    if (sRetry > 0) Log.i(TAG, "signed in to Play Games after "
                            + (sRetry + 1) + " attempts");
                    SnapshotsClient client = PlayGames.getSnapshotsClient(activity);
                    if (sPullLaunch >= 0) {
                        sOpLaunch = sPullLaunch;
                        sPullLaunch = -1;
                        open(client, null);
                    } else {
                        sOpLaunch = sLaunch;
                        byte[] data = sPush;
                        sPush = null;
                        open(client, data);
                    }
                }
            });
        } catch (Throwable t) {
            Log.w(TAG, "sign-in check failed", t);
            done(false);
        }
    }

    // UI thread only. Automatic sign-in can fail with no error at all — in
    // the field (2026-09-29) it did on most launches, for achievements too.
    // Ask through Google's own prompt, once per launch. Nothing persists:
    // the SDK reports a transient service failure and a declined prompt as
    // the same unauthenticated result, so a "declined" latch could silence
    // the prompt for good after a network blip. True when a prompt was
    // started (it finishes the operation itself).
    private static boolean askSignIn(final Activity activity) {
        if (sSignInAsked) return false;
        sSignInAsked = true;
        try {
            Log.i(TAG, "automatic sign-in failed, asking to sign in to Play Games");
            PlayGames.getGamesSignInClient(activity).signIn()
                    .addOnCompleteListener(new OnCompleteListener<AuthenticationResult>() {
                @Override public void onComplete(Task<AuthenticationResult> task) {
                    boolean ok = task.isSuccessful()
                            && task.getResult().isAuthenticated();
                    if (ok) {
                        Log.i(TAG, "signed in to Play Games");
                        // Achievements check on their own clock: tell them.
                        PlayGamesAchievements.onResume(activity);
                        sBusy = false;
                        sRetry = 0;
                        pump();
                        return;
                    }
                    Log.i(TAG, "Play Games sign-in declined or failed"
                            + (task.isSuccessful() ? "" : ": " + task.getException()));
                    done(false);
                }
            });
            return true;
        } catch (Throwable t) {
            Log.w(TAG, "Play Games sign-in prompt failed", t);
            return false;
        }
    }

    // A Play Games profile made before Saved Games was switched on signs in
    // without Saved Games access: the open fails with "Cannot use snapshots
    // without enabling the 'Saved Game' feature", then SIGN_IN_REQUIRED
    // (field, 2026-09-29 — deleting the game's Play Games profile fixed it).
    // signIn() can't repair it: on an authenticated session the SDK returns
    // the existing result without a new flow (PR #583 review). Nothing else
    // fixes it either: on a real old profile (2026-10-05) Google granted the
    // drive.appdata scope through its authorization API and the opens still
    // failed, so it is Play Games' own record of the profile, not consent
    // (PR #585); clearing Play services data didn't help either. Sync stays off
    // for the profile for now; the server-save fallback is planned in TODO.md.
    private static boolean noSavedGamesAccess(Exception e) {
        if (e instanceof IllegalStateException) return true;
        return e instanceof ApiException
                && ((ApiException) e).getStatusCode() == CommonStatusCodes.SIGN_IN_REQUIRED;
    }

    // UI thread only. Retrying an open that can't succeed is only noise:
    // keep the work queued and wait for the next resume to try once more.
    private static void parked(byte[] push) {
        if (push != null) sPush = sPush == null ? push : merge(sPush, push);
        Log.i(TAG, "this Play Games profile has no Saved Games access; sync waits for the next resume");
        syncFailed();
        sBusy = false;
        // This launch's retry stays parked, but a newer launch's pull that
        // queued behind the open gets its own attempt now, so its hold sees
        // a failure (or a copy) at once instead of waiting out the cap.
        if (newerPullWaiting()) pump();
    }

    // UI thread only: a pull is waiting for a launch newer than the
    // operation that just ended.
    private static boolean newerPullWaiting() {
        return sPullLaunch > sOpLaunch;
    }

    // UI thread only. ok: move on to whatever else is waiting now. After a
    // failure, retry on a backing-off timer; once that runs out, the next
    // resume or local write tries again.
    private static void done(boolean ok) {
        sBusy = false;
        if (ok) {
            sRetry = 0;
            pump();
            return;
        }
        syncFailed();
        // A newer launch's pull is waiting behind the attempt that just
        // failed: it doesn't inherit this launch's backoff.
        if (newerPullWaiting()) {
            sRetry = 0;
            pump();
            return;
        }
        if (sRetryPosted || sRetry >= RETRY_MS.length) return;
        if (sPullLaunch < 0 && sPush == null) return;
        sRetryPosted = true;
        sUiHandler.postDelayed(new Runnable() {
            @Override public void run() {
                sRetryPosted = false;
                pump();
            }
        }, RETRY_MS[sRetry++]);
    }

    private static byte[] contents(Snapshot s) throws java.io.IOException {
        byte[] data = s.getSnapshotContents().readFully();
        return data != null ? data : new byte[0];
    }

    // Never throws: the push path runs it in bare Runnables. If the fold
    // can't run, b (the newer side at every call) stands alone.
    private static byte[] merge(byte[] a, byte[] b) {
        try {
            byte[] m = nativeMergeBundles(a, b);
            if (m != null) return m;
        } catch (Throwable t) {
            Log.w(TAG, "bundle merge failed", t);
        }
        return b;
    }

    private static SnapshotMetadataChange meta() {
        return new SnapshotMetadataChange.Builder()
                .setDescription("Newtonia progress").build();
    }

    // UI thread only. push null = a pull: read, deliver, close.
    private static void open(final SnapshotsClient client, final byte[] push) {
        try {
            client.open(SNAPSHOT, true, POLICY).addOnCompleteListener(
                    new OnCompleteListener<SnapshotsClient.DataOrConflict<Snapshot>>() {
                @Override public void onComplete(
                        Task<SnapshotsClient.DataOrConflict<Snapshot>> task) {
                    if (!task.isSuccessful()) {
                        Exception e = task.getException();
                        Log.w(TAG, "opening the saved game failed (is Saved Games on in the Play Console?)", e);
                        if (noSavedGamesAccess(e)) { parked(push); return; }
                        failed(push);
                        return;
                    }
                    opened(client, task.getResult(), push, 0);
                }
            });
        } catch (Throwable t) {
            Log.w(TAG, "opening the saved game failed", t);
            failed(push);
        }
    }

    // An open (or a resolution) came back: fold and settle it.
    private static void opened(final SnapshotsClient client,
                               SnapshotsClient.DataOrConflict<Snapshot> r,
                               final byte[] push, final int round) {
        try {
            if (r.isConflict()) {
                resolve(client, r.getConflict(), push, round);
                return;
            }
            Snapshot s = r.getData();
            final byte[] current = contents(s);
            final byte[] merged = push == null ? current : merge(current, push);
            if (Arrays.equals(merged, current)) {
                // The cloud already holds everything: nothing to write.
                Log.i(TAG, (push == null ? "read the saved game, " : "saved game already current, ")
                        + current.length + " bytes");
                deliver(current);
                client.discardAndClose(s);
                done(true);
                return;
            }
            s.getSnapshotContents().writeBytes(merged);
            client.commitAndClose(s, meta()).addOnCompleteListener(
                    new OnCompleteListener<SnapshotMetadata>() {
                @Override public void onComplete(Task<SnapshotMetadata> t) {
                    if (!t.isSuccessful()) {
                        Log.w(TAG, "saving the saved game failed", t.getException());
                        failed(push);
                        return;
                    }
                    Log.i(TAG, "saved the saved game, " + merged.length + " bytes");
                    deliver(merged);
                    done(true);
                }
            });
        } catch (Throwable t) {
            Log.w(TAG, "reading or writing the saved game failed", t);
            failed(push);
        }
    }

    // Two devices wrote the saved game apart: keep both — fold the two
    // versions (and any bundle waiting to go) and resolve with the fold.
    private static void resolve(final SnapshotsClient client,
                                SnapshotsClient.SnapshotConflict c,
                                final byte[] push, final int round)
            throws java.io.IOException {
        if (round >= MAX_RESOLVE_ROUNDS) {
            Log.w(TAG, "saved game still conflicted after " + round + " resolutions");
            failed(push);
            return;
        }
        byte[] merged = merge(contents(c.getSnapshot()), contents(c.getConflictingSnapshot()));
        if (push != null) merged = merge(merged, push);
        SnapshotContents out = c.getResolutionSnapshotContents();
        out.writeBytes(merged);
        final byte[] folded = merged;
        client.resolveConflict(c.getConflictId(),
                c.getSnapshot().getMetadata().getSnapshotId(), meta(), out)
                .addOnCompleteListener(
                new OnCompleteListener<SnapshotsClient.DataOrConflict<Snapshot>>() {
            @Override public void onComplete(
                    Task<SnapshotsClient.DataOrConflict<Snapshot>> task) {
                if (!task.isSuccessful()) {
                    Log.w(TAG, "resolving the saved game conflict failed", task.getException());
                    failed(push);
                    return;
                }
                // The resolved copy (or a newer conflict) goes round again;
                // the fold is already in it, so re-folding is a no-op.
                opened(client, task.getResult(), folded, round + 1);
            }
        });
    }

    private static void deliver(byte[] data) {
        nativeCloudData(data, sOpLaunch);
    }

    // A push that failed waits for the next resume or write; folding makes
    // a late retry safe even after newer progress lands.
    private static void failed(byte[] push) {
        // pump() cleared the want before opening: put a failed pull back,
        // or the startup read is lost and this run never syncs.
        if (push == null && sPullLaunch < sOpLaunch) sPullLaunch = sOpLaunch;
        if (push != null) {
            // Merge into whatever newer push arrived meanwhile.
            sPush = sPush == null ? push : merge(sPush, push);
        }
        done(false);
    }
}
