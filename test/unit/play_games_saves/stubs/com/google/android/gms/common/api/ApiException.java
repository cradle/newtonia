package com.google.android.gms.common.api;
public class ApiException extends Exception {
    private final int code;
    public ApiException(int code) { super("ApiException " + code); this.code = code; }
    public int getStatusCode() { return code; }
}
