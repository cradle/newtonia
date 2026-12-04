package com.google.android.gms.games.snapshot;
public class SnapshotContents {
    private byte[] b;
    public SnapshotContents(byte[] b) { this.b = b; }
    public byte[] readFully() throws java.io.IOException { return b; }
    public boolean writeBytes(byte[] n) { b = n; return true; }
}
