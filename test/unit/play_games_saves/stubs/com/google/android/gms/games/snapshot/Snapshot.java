package com.google.android.gms.games.snapshot;
public class Snapshot {
    private final SnapshotContents c;
    public Snapshot(byte[] b) { c = new SnapshotContents(b); }
    public SnapshotContents getSnapshotContents() { return c; }
    public SnapshotMetadata getMetadata() { return new SnapshotMetadata(); }
}
