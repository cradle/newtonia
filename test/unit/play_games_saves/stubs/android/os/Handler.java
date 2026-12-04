package android.os;
import java.util.ArrayList;
import java.util.List;
// The test's UI thread: posted work queues until the test runs it.
public class Handler {
    public static final List<Runnable> queue = new ArrayList<Runnable>();
    public static final List<Runnable> delayed = new ArrayList<Runnable>();
    public Handler(Looper l) {}
    public boolean post(Runnable r) { queue.add(r); return true; }
    public boolean postDelayed(Runnable r, long ms) { delayed.add(r); return true; }
    public static void runAll() {
        while (!queue.isEmpty()) queue.remove(0).run();
    }
}
