package com.google.android.gms.games;
import com.google.android.gms.tasks.Task;
public class GamesSignInClient {
    public Task<AuthenticationResult> isAuthenticated() { return new Task<AuthenticationResult>("auth"); }
    public Task<AuthenticationResult> signIn() { return new Task<AuthenticationResult>("signIn"); }
}
