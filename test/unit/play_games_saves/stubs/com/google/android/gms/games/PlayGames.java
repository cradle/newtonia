package com.google.android.gms.games;
import android.app.Activity;
public class PlayGames {
    public static GamesSignInClient getGamesSignInClient(Activity a) { return new GamesSignInClient(); }
    public static SnapshotsClient getSnapshotsClient(Activity a) { return new SnapshotsClient(); }
}
