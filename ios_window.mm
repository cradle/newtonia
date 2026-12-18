// See ios_window.h.

#ifdef __IOS__

#import <UIKit/UIKit.h>

#include "ios_window.h"

UIWindow *ios_game_window() {
    UIApplication *app = [UIApplication sharedApplication];
    UIWindow *any = nil;

    // The app's own scene only: an external display gets a scene of another
    // role, and nothing of ours is ever shown there.
    for (UIScene *scene in app.connectedScenes) {
        if (![scene isKindOfClass:[UIWindowScene class]]) continue;
        if (![scene.session.role
                isEqualToString:UIWindowSceneSessionRoleApplication]) continue;
        for (UIWindow *w in ((UIWindowScene *)scene).windows) {
            if (w.isKeyWindow) return w;
            if (!any) any = w;
        }
    }
    if (any) return any;

    // No scene has a window yet: SDL's app delegate answers with the SDL
    // window as soon as there is one.
    id<UIApplicationDelegate> delegate = app.delegate;
    if ([delegate respondsToSelector:@selector(window)]) return delegate.window;
    return nil;
}

#endif /* __IOS__ */
