package org.newtonia;

import android.app.Activity;
import android.os.Handler;
import com.google.android.gms.common.api.ApiException;
import com.google.android.gms.common.api.CommonStatusCodes;
import com.google.android.gms.games.AuthenticationResult;
import com.google.android.gms.games.SnapshotsClient;
import com.google.android.gms.games.snapshot.Snapshot;
import com.google.android.gms.tasks.Task;

// Drives the real PlayGamesSaves scheduler through a relaunch in one process
// (SDL_main runs again; this class's statics survive), with the Play Games
// tasks completed by hand in the orderings PR #652's review named. One
// scenario per JVM, since the statics are the point.
public final class PlayGamesSavesTest {
    private static int fails = 0;

    private static void expect(boolean ok, String what) {
        if (!ok) { System.out.println("FAIL: " + what); fails++; }
    }

    @SuppressWarnings("unchecked")
    private static <T> Task<T> pending(String what) {
        for (int i = Task.all.size() - 1; i >= 0; i--) {
            Task<?> t = Task.all.get(i);
            if (t.what.equals(what) && !t.isDone()) return (Task<T>) t;
        }
        return null;
    }

    private static int count(String what) {
        int n = 0;
        for (Task<?> t : Task.all) if (t.what.equals(what)) n++;
        return n;
    }

    private static void authOk() {
        Task<AuthenticationResult> t = pending("auth");
        expect(t != null, "a sign-in check is pending");
        if (t != null) t.succeed(new AuthenticationResult(true));
        Handler.runAll();
    }

    private static void openOk() {
        Task<SnapshotsClient.DataOrConflict<Snapshot>> t = pending("open");
        expect(t != null, "an open is pending");
        if (t != null)
            t.succeed(new SnapshotsClient.DataOrConflict<Snapshot>(new Snapshot(new byte[] {1})));
        Handler.runAll();
    }

    private static void openNoAccess() {
        Task<SnapshotsClient.DataOrConflict<Snapshot>> t = pending("open");
        expect(t != null, "an open is pending");
        if (t != null) t.fail(new ApiException(CommonStatusCodes.SIGN_IN_REQUIRED));
        Handler.runAll();
    }

    public static void main(String[] args) {
        Activity a = new Activity(), b = new Activity();
        String s = args[0];
        if (s.equals("auth-pending")) {
            // P1: launch 0's sign-in check is still pending when launch 1
            // asks for its pull. The check completing must not consume
            // launch 1's request under launch 0's tag.
            PlayGamesSaves.init(a, 0);
            Handler.runAll();
            PlayGamesSaves.init(b, 1);   // relaunch, same process
            Handler.runAll();
            authOk();
            openOk();
            expect(SavesNative.copies.contains(1),
                   "launch 1 gets a copy tagged with its own launch");
        } else if (s.equals("open-parks")) {
            // P2: launch 0 already has the saved game open when launch 1
            // queues its pull; the open then fails for want of Saved Games.
            // Launch 1's pull must run at once and report its own failure.
            PlayGamesSaves.init(a, 0);
            Handler.runAll();
            authOk();                     // launch 0's open starts
            PlayGamesSaves.init(b, 1);
            Handler.runAll();
            openNoAccess();               // launch 0 parks
            expect(SavesNative.failures.contains(0), "launch 0 reports its failure");
            authOk();                     // launch 1's own attempt
            openNoAccess();
            expect(SavesNative.failures.contains(1),
                   "launch 1 reports its own failure without waiting for a resume");
            int opens = count("open");
            Handler.runAll();
            expect(count("open") == opens, "a parked launch does not retry by itself");
        } else if (s.equals("auth-fails")) {
            // Launch 0's sign-in check fails with launch 1's pull queued:
            // launch 1 tries now instead of inheriting launch 0's backoff.
            PlayGamesSaves.init(a, 0);
            Handler.runAll();
            PlayGamesSaves.init(b, 1);
            Handler.runAll();
            Task<AuthenticationResult> t = pending("auth");
            t.fail(new RuntimeException("offline"));
            Handler.runAll();
            expect(SavesNative.failures.contains(0), "launch 0's failure is reported");
            expect(pending("auth") != null,
                   "launch 1's attempt starts at once, not on the retry timer");
            authOk();
            openOk();
            expect(SavesNative.copies.contains(1), "launch 1 gets its own copy");
        } else if (s.equals("cold")) {
            // An ordinary launch: the resume pull and init's pull share one
            // open, tagged 0.
            PlayGamesSaves.onResume(a);
            PlayGamesSaves.init(a, 0);
            Handler.runAll();
            authOk();
            openOk();
            expect(SavesNative.copies.size() == 1 && SavesNative.copies.get(0) == 0,
                   "one copy, tagged launch 0");
            expect(pending("auth") == null, "nothing else queued");
        } else {
            System.out.println("unknown scenario " + s);
            System.exit(2);
        }
        if (fails == 0) System.out.println("PlayGamesSavesTest " + s + ": OK");
        System.exit(fails == 0 ? 0 : 1);
    }
}
