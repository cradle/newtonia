package com.google.android.gms.tasks;
import java.util.ArrayList;
import java.util.List;
// A task the test completes by hand; every created task is recorded.
public class Task<T> {
    public static final List<Task<?>> all = new ArrayList<Task<?>>();
    public final String what;
    private OnCompleteListener<T> listener;
    private boolean done, ok;
    private T result;
    private Exception error;
    public Task(String what) { this.what = what; all.add(this); }
    public Task<T> addOnCompleteListener(OnCompleteListener<T> l) { listener = l; return this; }
    public boolean isSuccessful() { return ok; }
    public T getResult() { return result; }
    public Exception getException() { return error; }
    public boolean isDone() { return done; }
    public void succeed(T r) { done = true; ok = true; result = r; listener.onComplete(this); }
    public void fail(Exception e) { done = true; ok = false; error = e; listener.onComplete(this); }
}
