// See ios_window.h.

#ifdef __IOS__

#import <UIKit/UIKit.h>

#include "ios_window.h"

UIWindow *ios_game_window() {
    UIApplication *app = [UIApplication sharedApplication];

    // SDL's app delegate answers with the SDL window itself (nil until
    // SDL_CreateWindow has run). Asked first, because the app's scene also
    // holds windows that are not the game's (the keyboard's text-effects
    // window, a message box's alert window, Game Center's banners), and one
    // of those can be key or first in the scene's list.
    id<UIApplicationDelegate> delegate = app.delegate;
    if ([delegate respondsToSelector:@selector(window)] && delegate.window)
        return delegate.window;

    // An app delegate that doesn't answer: look on the app's own scene (an
    // external display gets a scene of another role, and nothing of ours is
    // ever shown there).
    UIWindow *any = nil;
    for (UIScene *scene in app.connectedScenes) {
        if (![scene isKindOfClass:[UIWindowScene class]]) continue;
        if (![scene.session.role
                isEqualToString:UIWindowSceneSessionRoleApplication]) continue;
        for (UIWindow *w in ((UIWindowScene *)scene).windows) {
            if (w.isKeyWindow) return w;
            if (!any) any = w;
        }
    }
    return any;
}

#endif /* __IOS__ */
