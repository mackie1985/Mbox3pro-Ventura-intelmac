// SPDX-FileCopyrightText: 2026 Mackie
// SPDX-License-Identifier: LGPL-3.0-or-later
// Mbox3Mixer.app: the control panel the daemon serves (http://127.0.0.1:47310/) in a window of its own.
// No audio goes through it: the daemon plays and keeps the mixer state with or without this app.
// Closing the window quits the app. No menu bar icon, no login item.
// The window opens at the panel's own size (smaller if the screen is smaller) and keeps that shape; resizing it
// scales the whole panel instead of re-flowing it.
#import <Cocoa/Cocoa.h>
#import <WebKit/WebKit.h>

static NSString *const kPanelURL = @"http://127.0.0.1:47310/";
static const CGFloat kLayoutWidth = 1280.0;   /* the panel's .wrap max-width: the width it is laid out for */

@interface MixerDelegate : NSObject <NSApplicationDelegate, NSWindowDelegate, WKNavigationDelegate>
@property (strong) NSWindow *window;
@property (strong) WKWebView *web;
@property NSSize natural;   /* the panel's size at 100 %, zero until measured */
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
    NSRect frame = NSMakeRect(0, 0, kLayoutWidth, 800);
    self.window = [[NSWindow alloc] initWithContentRect:frame
                                              styleMask:NSWindowStyleMaskTitled | NSWindowStyleMaskClosable |
                                                        NSWindowStyleMaskMiniaturizable | NSWindowStyleMaskResizable
                                                backing:NSBackingStoreBuffered
                                                  defer:NO];
    self.window.title = @"Mbox 3 Pro Mixer";
    self.window.releasedWhenClosed = NO;
    self.window.delegate = self;
    self.window.backgroundColor = [NSColor colorWithCalibratedWhite:0.08 alpha:1.0];
    WKWebViewConfiguration *cfg = [[WKWebViewConfiguration alloc] init];
    self.web = [[WKWebView alloc] initWithFrame:frame configuration:cfg];
    self.web.navigationDelegate = self;
    self.web.allowsMagnification = NO;
    self.window.contentView = self.web;
    [self.window center];
    [self buildMenu];
    [self.window makeKeyAndOrderFront:nil];
    [self load];
    [NSApp activateIgnoringOtherApps:YES];
}

/* Measure the panel at 100 % and fit the window to it, in two steps.
 * 1. Width: the panel's cards are as wide as the window, but the strips in them are not, so the width is that of
 *    the widest row of strips (its children's extent) plus the card's and the page's padding, or the header's if wider.
 * 2. Height: lay the page out at that width (text can wrap differently), then take the bottom of .grid. Not the
 *    document's height: the page's body has min-height 100vh, so the document is never shorter than the window. */
static NSString *const kWidthJS =
    @"(function(){var px=function(e,a){return e?a.reduce(function(t,k){return t+(parseFloat(getComputedStyle(e)[k])||0);},0):0;};"
     "var c=0;[].forEach.call(document.querySelectorAll('.strips'),function(s){var k=s.children;if(!k.length)return;"
     "var l=s.getBoundingClientRect().left,r=0;[].forEach.call(k,function(e){r=Math.max(r,e.getBoundingClientRect().right);});"
     "c=Math.max(c,r-l);});if(!c)return 0;"
     "var card=document.querySelector('.card.master');"
     "var cw=c+px(card,['paddingLeft','paddingRight','borderLeftWidth','borderRightWidth']);"
     "var hw=0,hd=document.querySelector('header');if(hd)[].forEach.call(hd.children,function(e){"
     "if(!e.classList.contains('spacer'))hw+=e.getBoundingClientRect().width+16;});"
     "return Math.ceil(Math.max(cw,hw)+px(document.querySelector('.wrap'),['paddingLeft','paddingRight']));})()";
/* the bottom of the content (.grid) plus the same margin the page keeps at the sides (.wrap's left padding, 16 px):
 * .wrap itself ends 40 px lower (its bottom padding), which showed as extra space under the mixer */
static NSString *const kHeightJS =
    @"(function(){var w=document.querySelector('.wrap'),g=document.querySelector('.grid');"
     "if(!w||!g)return document.documentElement.scrollHeight;"
     "var side=parseFloat(getComputedStyle(w).paddingLeft)||0;"
     "return Math.ceil(g.getBoundingClientRect().bottom+window.scrollY+side);})()";

- (void)measureAndFit
{
    [self measureAndFitTry:0];
}

- (void)measureAndFitTry:(int)tries
{
    self.web.pageZoom = 1.0;
    [self.web evaluateJavaScript:kWidthJS completionHandler:^(id wr, NSError *we) {
        if (we || ![wr isKindOfClass:[NSNumber class]]) return;
        CGFloat w = [wr doubleValue];
        if (w == 0 && tries < 30) {   /* the page builds its strips after it loads: wait for them */
            dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(0.2 * NSEC_PER_SEC)), dispatch_get_main_queue(),
                           ^{ [self measureAndFitTry:tries + 1]; });
            return;
        }
        if (w < 300 || w > 4000) return;
        [self.window setContentSize:NSMakeSize(w, MAX(self.web.bounds.size.height, 600))];
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(0.25 * NSEC_PER_SEC)), dispatch_get_main_queue(), ^{
            [self.web evaluateJavaScript:kHeightJS completionHandler:^(id hr, NSError *he) {
                if (he || ![hr isKindOfClass:[NSNumber class]]) return;
                CGFloat h = [hr doubleValue];
                if (h < 200) return;
                self.natural = NSMakeSize(w, h);
                NSRect vis = (self.window.screen ?: [NSScreen mainScreen]).visibleFrame;
                CGFloat chrome = self.window.frame.size.height - self.window.contentLayoutRect.size.height;
                CGFloat scale = MIN(1.0, MIN(vis.size.width / w, (vis.size.height - chrome) / h));
                self.window.contentAspectRatio = self.natural;
                [self.window setContentSize:NSMakeSize(floor(w * scale), floor(h * scale))];
                [self.window center];
                [self applyZoom];
            }];
        });
    }];
}

- (void)applyZoom
{
    if (self.natural.width <= 0) return;
    CGFloat z = self.web.bounds.size.width / self.natural.width;
    if (z > 0.2 && z < 4.0) self.web.pageZoom = z;
}

- (void)windowDidResize:(NSNotification *)note
{
    (void)note;
    [self applyZoom];
}

- (void)webView:(WKWebView *)w didFinishNavigation:(WKNavigation *)n
{
    (void)n;
    if (![w.URL.host isEqualToString:@"127.0.0.1"]) return;   /* the "not running" page */
    if (self.natural.width <= 0) [self measureAndFit];
    else [self applyZoom];
}

/* the daemon is not there (yet): say so and try again every 2 s */
- (void)showNotRunning
{
    BOOL ja = [[[NSLocale preferredLanguages] firstObject] hasPrefix:@"ja"];
    NSString *msg = ja ? @"ドライバにつながりません。Mbox 3 Pro の電源とケーブルを確かめてください。つながると自動でミキサーが開きます。"
                       : @"Cannot reach the driver. Check that the Mbox 3 Pro is on and connected; the mixer opens by itself once it is.";
    NSString *html = [NSString stringWithFormat:
        @"<html><body style='font:15px -apple-system;color:#888;background:#141414;display:flex;align-items:center;justify-content:center;height:90vh'>"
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
    NSMenuItem *fit = [appMenu addItemWithTitle:@"Actual Size" action:@selector(actualSize:) keyEquivalent:@"0"];
    fit.target = self;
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

/* back to the panel's own size (or as large as the screen allows): lay it out at full width and measure again */
- (void)actualSize:(id)sender
{
    (void)sender;
    self.natural = NSZeroSize;
    self.window.resizeIncrements = NSMakeSize(1.0, 1.0);   /* drops the aspect-ratio lock until measured again */
    [self.window setContentSize:NSMakeSize(kLayoutWidth, self.web.bounds.size.height)];
    [self measureAndFit];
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
