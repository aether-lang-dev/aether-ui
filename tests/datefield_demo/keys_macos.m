// keys_macos.m -- a date field under real mouse and key events.
//
// The driver calls a widget's closure for a press. This puts NSEvents in the
// app's queue, where a mouse's and a keyboard's arrive, so the scrim, the focus
// and the button under the pointer have their say. Loaded into datefield_demo
// by keys_macos.sh; what the field says is read from its accessible name.
#import <Cocoa/Cocoa.h>
#import <objc/runtime.h>

// The app is not brought forward: it would take the keyboard from whoever is at
// this Mac. So its window is told that it is in front, as it is when used: a
// window behind takes its first press only as a call to come forward.
static BOOL yes(id self, SEL cmd) { (void)self; (void)cmd; return YES; }
static BOOL yes_to(id self, SEL cmd, NSEvent* e) { (void)self; (void)cmd; (void)e; return YES; }

static NSWindow* w;
static NSWindow* the_window(id self, SEL cmd) { (void)self; (void)cmd; return w; }
static NSTimeInterval now(void) { return NSProcessInfo.processInfo.systemUptime; }

static void press(double x, double y) {
    NSPoint at = NSMakePoint(x, w.contentView.bounds.size.height - y);
    for (int up = 0; up < 2; up++)
        [NSApp postEvent:[NSEvent mouseEventWithType:up ? NSEventTypeLeftMouseUp : NSEventTypeLeftMouseDown
                                            location:at modifierFlags:0 timestamp:now()
                                        windowNumber:w.windowNumber context:nil eventNumber:0
                                          clickCount:1 pressure:up ? 0 : 1] atStart:NO];
}
static void key(unsigned short code, unichar c) {
    NSString* s = [NSString stringWithCharacters:&c length:1];
    for (int up = 0; up < 2; up++)
        [NSApp postEvent:[NSEvent keyEventWithType:up ? NSEventTypeKeyUp : NSEventTypeKeyDown location:NSZeroPoint
                                     modifierFlags:0 timestamp:now() windowNumber:w.windowNumber context:nil
                                        characters:s charactersIgnoringModifiers:s isARepeat:NO keyCode:code] atStart:NO];
}

// The first view under v whose accessible name starts with name.
static NSView* named(NSView* v, NSString* name) {
    if (!v.isHidden && [v.accessibilityLabel hasPrefix:name]) return v;
    for (NSView* s in v.subviews) { NSView* f = named(s, name); if (f) return f; }
    return nil;
}
static void press_on(NSString* name) {
    NSView* v = named(w.contentView, name);
    if (!v) { fprintf(stderr, "  FAIL nothing is named %s\n", name.UTF8String); _exit(1); }
    NSRect r = [v convertRect:v.bounds toView:nil];
    press(NSMidX(r), w.contentView.bounds.size.height - NSMidY(r));
}
static int failed;
static void check(const char* what, NSString* field, int open) {
    NSString* says = named(w.contentView, @"Due:").accessibilityLabel;
    int is_open = named(w.contentView, @"Previous month") != nil;
    int ok = [says isEqualToString:field] && is_open == open;
    fprintf(stderr, "  %s %s%s%s\n", ok ? "OK  " : "FAIL", what, ok ? "" : ": ", ok ? "" : says.UTF8String);
    failed += !ok;
}
static void then(double at, void (^what)(void)) {
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(at * NSEC_PER_SEC)), dispatch_get_main_queue(), what);
}

__attribute__((constructor)) static void begin(void) {
    class_addMethod(NSClassFromString(@"AetherScrimView"), @selector(acceptsFirstMouse:), (IMP)yes_to, "c@:@");
    method_setImplementation(class_getInstanceMethod([NSWindow class], @selector(isKeyWindow)), (IMP)yes);
    method_setImplementation(class_getInstanceMethod([NSApplication class], @selector(keyWindow)), (IMP)the_window);
    then(1.5, ^{ w = NSApp.windows.firstObject; press_on(@"Due:"); });
    then(2.1, ^{ check("a press on the field opens the month", @"Due: Thursday 24 December 2026", 1);
                 press_on(@"Tuesday 15 December 2026"); });
    then(2.7, ^{ check("a press on a day chooses it", @"Due: Tuesday 15 December 2026", 0); press_on(@"Due:"); });
    then(3.3, ^{ key(124, NSRightArrowFunctionKey); key(125, NSDownArrowFunctionKey); });
    then(3.9, ^{ key(36, '\r'); });
    then(4.5, ^{ check("right, down and Return choose another", @"Due: Wednesday 23 December 2026", 0);
                 press_on(@"Due:"); });
    then(5.1, ^{ press(370, 300); });
    then(5.7, ^{ check("a press outside shuts it", @"Due: Wednesday 23 December 2026", 0); press_on(@"Due:"); });
    then(6.3, ^{ key(124, NSRightArrowFunctionKey); key(53, 27); });
    then(6.9, ^{ check("Escape changes nothing", @"Due: Wednesday 23 December 2026", 0); key(49, ' '); });
    then(7.5, ^{ check("the focus is back: Space opens it", @"Due: Wednesday 23 December 2026", 1); _exit(failed ? 1 : 0); });
}
