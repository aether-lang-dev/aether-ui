// presses_macos.m -- what real mouse events do in a title bar the app draws.
//
// The driver says what a press is for; AppKit has its own ideas as well (it
// moved the window by a field that was being written in). Loaded into
// titlebar_demo by presses_macos.sh, this puts NSEvents in the app's queue,
// where a mouse's arrive, and stands in for the window being carried off,
// which only the real pointer can do.
#import <Cocoa/Cocoa.h>
#import <objc/runtime.h>

static int drags;
static void carried(id self, SEL cmd, NSEvent* e) { (void)self; (void)cmd; (void)e; drags++; }

static void press(NSWindow* w, double x, double y, int clicks) {
    NSPoint at = NSMakePoint(x, w.contentView.bounds.size.height - y);
    for (int up = 0; up < 2; up++)
        [NSApp postEvent:[NSEvent mouseEventWithType:up ? NSEventTypeLeftMouseUp : NSEventTypeLeftMouseDown
                                            location:at modifierFlags:0
                                           timestamp:NSProcessInfo.processInfo.systemUptime
                                        windowNumber:w.windowNumber context:nil eventNumber:0
                                          clickCount:clicks pressure:up ? 0 : 1] atStart:NO];
}

static const struct { const char* what; double x, y; int clicks, moves; } tries[] = {
    { "the gap", 400, 22, 1, 1 }, { "a label", 90, 22, 1, 1 }, { "a field", 190, 22, 1, 0 },
    { "the field, in use", 190, 22, 1, 0 }, { "a button", 598, 22, 1, 0 },
    { "the ground", 300, 300, 1, 0 }, { "the lower row", 60, 140, 1, 1 },
};
static void try_next(NSWindow* w, int i, int failed) {
    if (i == (int)(sizeof tries / sizeof tries[0])) _exit(failed ? 1 : 0);
    int was = drags;
    press(w, tries[i].x, tries[i].y, tries[i].clicks);
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 300 * NSEC_PER_MSEC), dispatch_get_main_queue(), ^{
        int ok = drags - was == tries[i].moves && w.movable;
        fprintf(stderr, "  %s a press on %s %s the window\n", ok ? "OK  " : "FAIL", tries[i].what,
                drags > was ? "moves" : "leaves");
        try_next(w, i + 1, failed + !ok);
    });
}
__attribute__((constructor)) static void begin(void) {
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 1500 * NSEC_PER_MSEC), dispatch_get_main_queue(), ^{
        method_setImplementation(class_getInstanceMethod([NSWindow class], @selector(performWindowDragWithEvent:)),
                                 (IMP)carried);
        try_next(NSApp.windows.firstObject, 0, 0);
    });
}
