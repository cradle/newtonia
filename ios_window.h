// The game's UIWindow on iOS, for the few places that hang UIKit views off
// it (safe-area insets, the share sheet, Game Center's sign-in sheet).
//
// The app runs on the UIScene life cycle (patches/sdl2-uikit-scene.patch;
// the iOS 27 SDK requires it), where a window belongs to a window scene and
// -[UIApplication windows] / keyWindow are deprecated: ask here instead of
// walking the application's window list.
//
// Objective-C++ only, and Point-free like the other ios_*.mm seams (UIKit's
// MacTypes.h `struct Point` collides with the game's `class Point`).

#ifndef IOS_WINDOW_H
#define IOS_WINDOW_H

#if defined(__IOS__) && defined(__OBJC__)

@class UIWindow;

// The key window of the app's own scene (SDL's, once the game loop runs);
// before one is key, any window of that scene, so an early caller still
// measures something. nil until SDL has created its window.
UIWindow *ios_game_window();

#endif

#endif /* IOS_WINDOW_H */
