package com.google.android.gms.games;
import com.google.android.gms.games.snapshot.Snapshot;
import com.google.android.gms.games.snapshot.SnapshotContents;
import com.google.android.gms.games.snapshot.SnapshotMetadata;
import com.google.android.gms.games.snapshot.SnapshotMetadataChange;
import com.google.android.gms.tasks.Task;
public class SnapshotsClient {
    public static final int RESOLUTION_POLICY_MANUAL = -1;
    public static class DataOrConflict<T> {
        private final T data;
        public DataOrConflict(T d) { data = d; }
        public boolean isConflict() { return false; }
        public T getData() { return data; }
        public SnapshotConflict getConflict() { return null; }
    }
    public static class SnapshotConflict {
        public Snapshot getSnapshot() { return null; }
        public Snapshot getConflictingSnapshot() { return null; }
        public SnapshotContents getResolutionSnapshotContents() { return null; }
        public String getConflictId() { return ""; }
    }
    public Task<DataOrConflict<Snapshot>> open(String name, boolean create, int policy) {
        return new Task<DataOrConflict<Snapshot>>("open");
    }
    public Task<Void> discardAndClose(Snapshot s) { return new Task<Void>("discard"); }
    public Task<SnapshotMetadata> commitAndClose(Snapshot s, SnapshotMetadataChange c) {
        return new Task<SnapshotMetadata>("commit");
    }
    public Task<DataOrConflict<Snapshot>> resolveConflict(String id, String sid,
            SnapshotMetadataChange c, SnapshotContents out) {
        return new Task<DataOrConflict<Snapshot>>("resolve");
    }
}
