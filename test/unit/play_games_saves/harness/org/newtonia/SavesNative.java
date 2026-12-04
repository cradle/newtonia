package org.newtonia;
import java.util.ArrayList;
import java.util.List;
// Stands in for android_cloud_sync.cpp: what PlayGamesSaves told native.
final class SavesNative {
    static final List<Integer> copies = new ArrayList<Integer>();
    static final List<Integer> failures = new ArrayList<Integer>();
    static void cloudData(byte[] data, int launch) { copies.add(launch); }
    static void syncFailed(int launch) { failures.add(launch); }
    static byte[] mergeBundles(byte[] a, byte[] b) { return b; }
}
