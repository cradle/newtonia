package com.google.android.gms.games;
public class AuthenticationResult {
    private final boolean auth;
    public AuthenticationResult(boolean a) { auth = a; }
    public boolean isAuthenticated() { return auth; }
}
