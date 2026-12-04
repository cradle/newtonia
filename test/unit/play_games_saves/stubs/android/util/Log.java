package android.util;
public class Log {
    public static int i(String t, String m) { System.out.println("I/" + t + ": " + m); return 0; }
    public static int w(String t, String m) { System.out.println("W/" + t + ": " + m); return 0; }
    public static int w(String t, String m, Throwable e) { System.out.println("W/" + t + ": " + m + " " + e); return 0; }
}
