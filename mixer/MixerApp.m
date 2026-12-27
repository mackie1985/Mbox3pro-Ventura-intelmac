// SPDX-FileCopyrightText: 2026 Mackie
// SPDX-License-Identifier: LGPL-3.0-or-later
// Mbox3Mixer.app: the control panel the daemon serves (http://127.0.0.1:47310/) in a window of its own.
// No audio goes through it: the daemon plays and keeps the mixer state with or without this app.
// Closing the window quits the app. No menu bar icon, no login item.
#import <Cocoa/Cocoa.h>
#import <WebKit/WebKit.h>

static NSString *const kPanelURL = @"http://127.0.0.1:47310/";

@interface MixerDelegate : NSObject <NSApplicationDelegate, WKNavigationDelegate>
@property (strong) NSWindow *window;
@property (strong) WKWebView *web;
@end

@implementation MixerDelegate

- (void)load
{
    [self.web loadRequest:[NSURLRequest requestWithURL:[NSURL URLWithString:kPanelURL]
                                           cachePolicy:NSURLRequestReloadIgnoringLocalCacheData
                                       timeoutInterval:5.0]];
}

- (void)applicationDidFinishLaunching:(NSNotification *)note
{
    (void)note;
    NSRect frame = NSMakeRect(0, 0, 1100, 760);
    self.window = [[NSWindow alloc] initWithContentRect:frame
                                              styleMask:NSWindowStyleMaskTitled | NSWindowStyleMaskClosable |
                                                        NSWindowStyleMaskMiniaturizable | NSWindowStyleMaskResizable
                                                backing:NSBackingStoreBuffered
                                                  defer:NO];
    self.window.title = @"Mbox 3 Pro Mixer";
    self.window.releasedWhenClosed = NO;
    [self.window center];
    [self.window setFrameAutosaveName:@"Mbox3MixerWindow"];
    WKWebViewConfiguration *cfg = [[WKWebViewConfiguration alloc] init];
    self.web = [[WKWebView alloc] initWithFrame:frame configuration:cfg];
    self.web.navigationDelegate = self;
    self.window.contentView = self.web;
    [self buildMenu];
    [self.window makeKeyAndOrderFront:nil];
    [self load];
    [NSApp activateIgnoringOtherApps:YES];
}

/* the daemon is not there (yet): say so and try again every 2 s */
- (void)showNotRunning
{
    BOOL ja = [[[NSLocale preferredLanguages] firstObject] hasPrefix:@"ja"];
    NSString *msg = ja ? @"ドライバにつながりません。Mbox 3 Pro の電源とケーブルを確かめてください。つながると自動でミキサーが開きます。"
                       : @"Cannot reach the driver. Check that the Mbox 3 Pro is on and connected; the mixer opens by itself once it is.";
    NSString *html = [NSString stringWithFormat:
        @"<html><body style='font:15px -apple-system;color:#888;display:flex;align-items:center;justify-content:center;height:90vh'>"
        @"<p>%@</p></body></html>", msg];
    [self.web loadHTMLString:html baseURL:nil];
    __weak MixerDelegate *weakSelf = self;
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(2 * NSEC_PER_SEC)), dispatch_get_main_queue(), ^{ [weakSelf load]; });
}

- (void)webView:(WKWebView *)w didFailProvisionalNavigation:(WKNavigation *)n withError:(NSError *)e
{
    (void)w; (void)n; (void)e;
    [self showNotRunning];
}

- (void)webView:(WKWebView *)w didFailNavigation:(WKNavigation *)n withError:(NSError *)e
{
    (void)w; (void)n; (void)e;
    [self showNotRunning];
}

- (BOOL)applicationShouldTerminateAfterLastWindowClosed:(NSApplication *)app
{
    (void)app;
    return YES;
}

- (void)buildMenu
{
    NSMenu *bar = [[NSMenu alloc] init];
    NSMenuItem *appItem = [[NSMenuItem alloc] init];
    [bar addItem:appItem];
    NSMenu *appMenu = [[NSMenu alloc] init];
    NSMenuItem *reload = [appMenu addItemWithTitle:@"Reload" action:@selector(reload:) keyEquivalent:@"r"];
    reload.target = self;
    [appMenu addItem:[NSMenuItem separatorItem]];
    [appMenu addItemWithTitle:@"Quit Mbox 3 Pro Mixer" action:@selector(terminate:) keyEquivalent:@"q"];
    appItem.submenu = appMenu;
    NSMenuItem *editItem = [[NSMenuItem alloc] init];
    [bar addItem:editItem];
    NSMenu *edit = [[NSMenu alloc] initWithTitle:@"Edit"];
    [edit addItemWithTitle:@"Copy" action:@selector(copy:) keyEquivalent:@"c"];
    [edit addItemWithTitle:@"Paste" action:@selector(paste:) keyEquivalent:@"v"];
    [edit addItemWithTitle:@"Select All" action:@selector(selectAll:) keyEquivalent:@"a"];
    editItem.submenu = edit;
    NSMenuItem *winItem = [[NSMenuItem alloc] init];
    [bar addItem:winItem];
    NSMenu *win = [[NSMenu alloc] initWithTitle:@"Window"];
    [win addItemWithTitle:@"Minimize" action:@selector(performMiniaturize:) keyEquivalent:@"m"];
    [win addItemWithTitle:@"Close" action:@selector(performClose:) keyEquivalent:@"w"];
    winItem.submenu = win;
    NSApp.mainMenu = bar;
}

- (void)reload:(id)sender
{
    (void)sender;
    [self load];
}

@end

int main(int argc, const char *argv[])
{
    (void)argc; (void)argv;
    @autoreleasepool {
        NSApplication *app = [NSApplication sharedApplication];
        [app setActivationPolicy:NSApplicationActivationPolicyRegular];
        MixerDelegate *d = [[MixerDelegate alloc] init];
        app.delegate = d;
        [app run];
    }
    return 0;
}
