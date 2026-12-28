// SPDX-License-Identifier: BSD-2-Clause-Patent
// Repeatable AppKit load for fb perf light. The callback rate is NOT display FPS.
// Run as a new application for every trial: the GPU capabilities are per connection.
#import <AppKit/AppKit.h>
#import <QuartzCore/QuartzCore.h>

@interface DesktopScroll : NSObject <NSApplicationDelegate>
@end

@implementation DesktopScroll {
    NSWindow *background, *window;
    NSScrollView *scroll;
    CADisplayLink *link;
    NSRect screen;
    BOOL move;
    CFTimeInterval start, first, last;
    unsigned callbacks;
}

- (void)applicationDidFinishLaunching:(NSNotification *)notification {
    move = [NSProcessInfo.processInfo.arguments[1] isEqualToString:@"move"];
    NSScreen *display = NSScreen.mainScreen;
    screen = display.frame;
    // Cover other windows without activating, moving or closing them.
    background = [[NSWindow alloc] initWithContentRect:screen styleMask:NSWindowStyleMaskBorderless
                                              backing:NSBackingStoreBuffered defer:NO];
    background.level = NSFloatingWindowLevel;
    background.backgroundColor = [NSColor colorWithRed:0.12 green:0.21 blue:0.32 alpha:1];
    [background orderFrontRegardless];
    NSRect rect = NSInsetRect(screen, screen.size.width * (move ? .19 : .05), screen.size.height * (move ? .22 : .10));
    window = [[NSWindow alloc] initWithContentRect:rect styleMask:NSWindowStyleMaskTitled
                                          backing:NSBackingStoreBuffered defer:NO];
    window.title = move ? @"Window motion" : @"Text scrolling";
    window.level = NSFloatingWindowLevel + 1;
    scroll = [[NSScrollView alloc] initWithFrame:window.contentView.bounds];
    scroll.hasVerticalScroller = YES;
    NSTextView *text = [[NSTextView alloc] initWithFrame:NSMakeRect(0, 0, scroll.contentSize.width, 6000)];
    text.editable = NO;
    text.selectable = NO;
    text.font = [NSFont systemFontOfSize:16];
    NSMutableString *lines = [NSMutableString string];
    for (unsigned i = 1; i < 200; ++i)
        [lines appendFormat:@"\n    %03u     备忘录    Reading list     ·     OPPO Pad Mini     |     %02u:%02u\n", i, i % 24, i % 60];
    text.string = lines;
    scroll.documentView = text;
    window.contentView = scroll;
    [window orderFrontRegardless];

    link = [window.contentView displayLinkWithTarget:self selector:@selector(tick:)];
    float hz = display.maximumFramesPerSecond;
    link.preferredFrameRateRange = CAFrameRateRangeMake(hz, hz, hz);
    start = CACurrentMediaTime();
    [link addToRunLoop:NSRunLoop.mainRunLoop forMode:NSRunLoopCommonModes];
    printf("screen: %.0f Hz, mode %s\n", hz, move ? "move" : "scroll");
    // Don't leave the windows covering the desktop if the display link stalls.
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 20 * NSEC_PER_SEC),
                   dispatch_get_global_queue(QOS_CLASS_DEFAULT, 0), ^{ _exit(2); });
}

- (void)tick:(CADisplayLink *)sender {
    double t = CACurrentMediaTime() - start;
    if (t >= 15) {
        if (callbacks < 2 || last <= first) _exit(2);
        printf("callbacks: %.2f/sec (seconds 3-12)\n", (callbacks - 1) / (last - first));
        _exit(0);
    }
    if (t >= 3 && t < 12) {
        if (callbacks == 0) first = t;
        callbacks++;
        last = t;
    }
    // Use elapsed time so a slow driver doesn't also get a slower trajectory.
    if (move) {
        [window setFrameOrigin:NSMakePoint(screen.origin.x + screen.size.width * (.19 + .16 * sin(t * 3)),
                                           screen.origin.y + screen.size.height * (.20 + .14 * cos(t * 2)))];
    } else {
        [scroll.contentView scrollToPoint:NSMakePoint(0, 100 + 2000 * (1 - cos(t * 1.42)))];
        [scroll reflectScrolledClipView:scroll.contentView];
    }
}
@end

int main(int argc, const char **argv) {
    @autoreleasepool {
        if (argc != 2 || (strcmp(argv[1], "move") && strcmp(argv[1], "scroll"))) {
            fprintf(stderr, "usage: desktop_scroll scroll|move\n");
            return 1;
        }
        setvbuf(stdout, NULL, _IOLBF, 0);
        NSApplication *app = NSApplication.sharedApplication;
        app.activationPolicy = NSApplicationActivationPolicyAccessory;
        __attribute__((objc_precise_lifetime)) DesktopScroll *delegate = [DesktopScroll new];
        app.delegate = delegate;
        [app run];
        return 0;
    }
}
