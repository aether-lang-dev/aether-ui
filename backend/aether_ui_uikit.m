// Aether UI — iOS / iPadOS UIKit backend for Aether
// ===========================================================================
//
// The fourth native implementation of the shared backend ABI
// (backend/aether_ui_backend.h), alongside GTK4 (Linux/FreeBSD), AppKit
// (macOS) and Win32 (Windows). The Aether module.ae is platform-agnostic —
// only the backend changes.
//
// It is a SIBLING of aether_ui_macos.m, not a fork of it: UIKit is not AppKit.
// NSView→UIView, NSWindow→UIWindow+rootViewController, NSApplication's run
// loop→UIApplicationMain, NSStackView→UIStackView (the arranged-subview and
// Auto-Layout model carry over almost 1:1). The lossy desktop idioms (hover,
// right-click menus, resizable multi-window) are re-expressed through the iPad
// affordances — pointer interactions, UIMenu, scenes — behind a
// UIUserInterfaceIdiomPad branch as those sections get ported.
//
// STATUS: ALL 287 ABI functions are implemented — no stubs remain. The one set
// that cannot be functional is the tray/menu-bar family (there is no iOS
// status-bar tray); those are documented no-ops. A few carry a stated
// limitation where iOS differs from the desktop ABI (synchronous file pickers →
// empty selection, since iOS pickers are async; hardware-keyboard presses
// reach the window's key handler through a focused stack (AeuiStackView
// pressesBegan:), not yet through UIKeyCommand for unfocused shortcuts; a
// bg-gradient layer that doesn't track resize). Gated by the iOS SDK
// compile+link+RENDER check in ci.sh (Phase 1e, which pixel-checks the canvas
// natively via Mac Catalyst) and RUN in the iOS simulator (Phase 1e2:
// listbox_demo linked against an `ae build --emit=staticlib` runtime for the
// simulator, installed in a booted iPhone, driven by its driver spec).
//   pass 1 — lifecycle, widget registry, stack layout, core widgets (text,
//            button, textfield/securefield, toggle, slider).
//   pass 2 — visibility/enablement, text getters+truncation, accessibility
//            (UIAccessibility), image (UIImageView), progress bar
//            (UIProgressView), text area (UITextView), scroll view
//            (UIScrollView), picker (UIButton + UIMenu).
//   pass 3 — the CANVAS: a UIView replaying a Core Graphics command buffer
//            (paths, fills, strokes, arcs, gradients, images, clips, group
//            opacity, text), touch→click/move/release, on_resize, text metrics,
//            and the headless offscreen render/read-pixel/write-PNG paths. The
//            CG/CoreText executor is lifted verbatim from the AppKit backend
//            (identical APIs), so every vg app — rubiks_cube, boing, the clocks
//            — renders on iOS from the same .ae source as desktop.
//   pass 4 — timers (NSTimer, drives vg.live's refresh loop), a real headless
//            run loop so the driver server stays alive and serves (matching the
//            other backends), a one-shot headless canvas snapshot facility
//            (AETHER_UI_SNAPSHOT_DIR) for windowless PNG capture, and the
//            AetherUIDriver test server (enable_test_server + a hooks table) so
//            the backend is driver-capable — it binds and serves the canvas
//            pixel routes under Mac Catalyst.
//   pass 6 — styling (colour/corner/opacity/border/gradient/fonts), layout
//            setters (align/distribution/size/margins/match-parent/weight/RTL),
//            CSS classes + widget introspection, system (open-URL/dark-mode/
//            clipboard); the reactive STATE subsystem (typed cells, observers,
//            bind_text/enabled/hidden + two-way bind_value); events (tap/
//            double-tap/hover), zstack, focus/sealing; and the single-window
//            model + alert (UIAlertController) + toast + key/file-drop delivery;
//            container subsystems (tabs/navstack/splitview); in-window overlays
//            (toast/modal/tooltip, real blur scrim, enter/exit tweens) + sheets;
//            grid, form/section, and drawn vg tooltips.
//   pass 5 — modern scene lifecycle (UIWindowSceneDelegate + a scene config in
//            the app delegate): a UIWindow created without a UIWindowScene
//            paints but never composites on iOS 13+/iPad/Catalyst, and this is
//            the seam iPad multi-window / Stage Manager plugs into. Activated by
//            a UIApplicationSceneManifest in Info.plist (packaging emits it);
//            without it UIKit falls back to the legacy app-delegate window path.
//
// Proven on Mac Catalyst (natively, headless): the analog_clock and svg_tetris
// vg apps render correctly through this backend + a from-source Catalyst build
// of libaether, captured via AETHER_UI_SNAPSHOT_DIR — same .ae source as desktop.
//
// Build (simulator, from ci.sh Phase 1e):
//   clang -fobjc-arc -target arm64-apple-ios-simulator -isysroot <SimSDK> \
//         -c backend/aether_ui_uikit.m -Ibackend
//   link: -framework UIKit -framework Foundation -framework QuartzCore \
//         -framework CoreText -framework ImageIO
// ===========================================================================

#import <UIKit/UIKit.h>
#import <UIKit/UIGestureRecognizerSubclass.h>
#include <dlfcn.h>
#import <QuartzCore/QuartzCore.h>
#import <CoreText/CoreText.h>
#include <sys/stat.h>
#import <ImageIO/ImageIO.h>
#import <objc/runtime.h>          // objc_setAssociatedObject (a11y strings)
#import <UserNotifications/UserNotifications.h>  // local notifications
#include <stdlib.h>
#include <limits.h>
#include <string.h>
#include <stdint.h>
#include <math.h>
#include <unistd.h>                 // chdir (bundle files/)
#include "aether_ui_backend.h"
#include "aether_ui_test_server.h"   // AetherDriverHooks + aether_ui_test_server_start
#include "aether_ui_system_extras.h" // headless open_url record (GET /opened_urls)
#include "aether_ui_a11y_grid.h"     // the grid a11y side-store (data-grid.md phase 5)
#include "aether_ui_a11y_announce.h"   // the last announcement each widget made (a11y_announce)
#include "aether_ui_focus_watch.h"   // on_focus_change
#include "aether_ui_fontfile.h"      // aeui_ct_font_file

// ---------------------------------------------------------------------------
// Closure struct — must match Aether codegen's _AeClosure layout (identical to
// the AppKit/Win32 backends). A boxed closure is called by casting its fn to
// the arity the call site needs and passing env first.
// ---------------------------------------------------------------------------
typedef struct {
    void (*fn)(void);
    void* env;
} AeClosure;

// Menu items' accelerators (menu_item_accel): Primary is Command here.
#define AEUI_PRIMARY_IS_CMD 1
#include "aether_ui_accel.h"
#include "aether_ui_keynames.h"     // a typed character -> its GDK key name
// Labels' typography beyond the font's (applied by aeui_typo_apply below).
#include "aether_ui_typo.h"

// Adopted by every helper that holds a boxed closure for its widget (a
// control's target, a tap target, a delegate, a layout hook, the picker),
// so retiring the widget can give every box back through one question.
@protocol AeuiClosureHolder <NSObject>
@property (nonatomic, assign) AeClosure* closure;
@end

static void aeui_unregister_view_tree(UIView* v);

// AETHER_UI_HEADLESS — set by CI / smoke tests. Suppresses anything that would
// spin a modal/user-input loop with no user present.
static int aeui_is_headless(void) {
    const char* v = getenv("AETHER_UI_HEADLESS");
    return v && v[0] && v[0] != '0';
}

// An app bundle packaged by tools/ios-app.sh carries the app's files (what
// sits beside its source, the toolkit's fonts/, ...) under <bundle>/files at
// their checkout-relative paths. Run the app from there, before its main()
// opens anything, so the relative paths a desktop run opens from the checkout
// (vg's fonts/DejaVuSans-Bold.ttf) resolve on the device too -- the iOS
// counterpart of the Android backend's assets copy-out + chdir. A bundle
// without files/ (ci.sh's simulator probe, Catalyst) keeps its working dir.
__attribute__((constructor))
static void aeui_chdir_to_bundle_files(void) {
    @autoreleasepool {
        NSString* res = [[NSBundle mainBundle] resourcePath];
        if (!res) return;
        NSString* files = [res stringByAppendingPathComponent:@"files"];
        BOOL isDir = NO;
        if ([[NSFileManager defaultManager] fileExistsAtPath:files isDirectory:&isDir] && isDir)
            chdir(files.fileSystemRepresentation);
    }
}

// Widget type tags — mirror of the AppKit backend's, used at creation for
// readability and by the (later) driver type-reporting. Pass 1 does not store
// them; kept so widget factories read the same as their AppKit siblings.
enum {
    AUI_UNKNOWN = 0,
    AUI_TEXT, AUI_BUTTON, AUI_TOGGLE, AUI_SLIDER, AUI_PICKER,
    AUI_TEXTFIELD, AUI_SECUREFIELD, AUI_TEXTAREA,
    AUI_PROGRESSBAR, AUI_DIVIDER, AUI_SCROLLVIEW,
    AUI_VSTACK, AUI_HSTACK, AUI_ZSTACK, AUI_SPACER,
    AUI_CANVAS, AUI_IMAGE,
    AUI_TABS, AUI_NAVSTACK, AUI_SPLITVIEW, AUI_WRAP, AUI_GRID, AUI_FORM,
    AUI_BANNER, AUI_SCROLLBAR, AUI_NUMBERFIELD
};

// ---------------------------------------------------------------------------
// Widget registry — flat strong array of UIView*, 1-based handles (as AppKit).
// Parallel arrays hold the type tag and a malloc'd space-separated CSS class
// list (NULL until a class is added), mirroring the AppKit backend so the
// driver can report kind/classes and apps can style by class.
// ---------------------------------------------------------------------------
static UIView* __strong *widgets = NULL;
static int* widget_types = NULL;
static char** widget_classes = NULL;
static int widget_count = 0;
static int widget_capacity = 0;

static int register_widget_typed(void* widget, int type) {
    if (widget_count >= widget_capacity) {
        int new_cap = widget_capacity == 0 ? 64 : widget_capacity * 2;
        UIView* __strong *nw = (__strong UIView**)calloc(new_cap, sizeof(UIView*));
        int* nt = (int*)calloc(new_cap, sizeof(int));
        char** nc = (char**)calloc(new_cap, sizeof(char*));
        if (widgets) {
            // Move, not copy (aether-ui#139): a __strong store retains and
            // free() would drop the old array without releasing, leaking one
            // retain on every view alive at a doubling.
            memcpy((void*)nw, (const void*)widgets, (size_t)widget_count * sizeof(UIView*));
            for (int i = 0; i < widget_count; i++) {
                nt[i] = widget_types[i];
                nc[i] = widget_classes[i];
            }
            free(widgets); free(widget_types); free(widget_classes);
        }
        widgets = nw; widget_types = nt; widget_classes = nc;
        widget_capacity = new_cap;
    }
    widgets[widget_count] = (__bridge UIView*)widget;
    widget_types[widget_count] = type;
    widget_classes[widget_count] = NULL;
    widget_count++;
    return widget_count;
}

static int get_widget_type(int handle) {
    if (handle < 1 || handle > widget_count) return AUI_UNKNOWN;
    return widget_types[handle - 1];
}

// Kind name mirrors the GTK4/AppKit widget_type_name() vocabulary so the driver
// reports the same strings on every backend.
static const char* aeui_kind_name(int type) {
    switch (type) {
        case AUI_TEXT:        return "text";
        case AUI_BUTTON:      return "button";
        case AUI_TOGGLE:      return "toggle";
        case AUI_SLIDER:      return "slider";
        case AUI_SCROLLBAR:   return "scrollbar";
        case AUI_NUMBERFIELD: return "numberfield";
        case AUI_PICKER:      return "picker";
        case AUI_TEXTFIELD:   return "textfield";
        case AUI_SECUREFIELD: return "securefield";
        case AUI_TEXTAREA:    return "textarea";
        case AUI_PROGRESSBAR: return "progressbar";
        case AUI_DIVIDER:     return "divider";
        case AUI_SCROLLVIEW:  return "scrollview";
        case AUI_VSTACK:      return "vstack";
        case AUI_HSTACK:      return "hstack";
        case AUI_ZSTACK:      return "zstack";
        case AUI_SPACER:      return "spacer";
        case AUI_CANVAS:      return "canvas";
        case AUI_IMAGE:       return "image";
        case AUI_TABS:        return "tabs";
        case AUI_NAVSTACK:    return "navstack";
        case AUI_SPLITVIEW:   return "splitview";
        case AUI_WRAP:        return "wrap";
        case AUI_GRID:        return "grid";
        case AUI_FORM:        return "form";
        case AUI_BANNER:      return "banner";
        default:              return "unknown";
    }
}

int aether_ui_register_widget(void* widget) {
    return register_widget_typed(widget, AUI_UNKNOWN);
}

void* aether_ui_get_widget(int handle) {
    if (handle < 1 || handle > widget_count) return NULL;
    return (__bridge void*)widgets[handle - 1];
}

int aether_ui_handle_for_widget(void* widget) {
    if (!widget) return 0;
    UIView* v = (__bridge UIView*)widget;
    for (int i = 0; i < widget_count; i++) {
        if (widgets[i] == v) return i + 1;
    }
    return 0;
}

const char* aether_ui_backend_name_impl(void) { return "uikit"; }

// ---------------------------------------------------------------------------
// Target trampolines. A UIControl's target and a gesture recognizer's target
// are unretained, so each closure-bearing target needs an owner elsewhere.
// The owner is the WIDGET it serves, so it lives exactly as long as that
// widget and dies with it.
//
// These used to go into a global array that was appended to and never
// emptied, so a widget retired by a list rebuild left its target behind for
// the life of the app, and through the target the Aether closure box it
// carries. The AppKit backend had the same defect and has the same fix.
//
// The widget holds an ARRAY of them, and registrations APPEND. A widget can
// hold several helpers at once, a single-tap and a double-tap target for
// instance, and a second on_click on the same widget must not release the
// first target: a UIControl's target and a recognizer's target are
// unretained, so releasing one that is still attached leaves the control
// firing into freed memory. Appending never does, and everything in the
// array goes when the widget goes, which is the point.
// ---------------------------------------------------------------------------
static void aeui_own_helper(id owner, id helper) {
    if (!owner || !helper) return;
    NSMutableArray* held = objc_getAssociatedObject(owner, "aeui_helpers");
    if (!held) {
        held = [NSMutableArray array];
        objc_setAssociatedObject(owner, "aeui_helpers", held,
                                 OBJC_ASSOCIATION_RETAIN_NONATOMIC);
    }
    [held addObject:helper];
}

@interface AeuiButtonTarget : NSObject <AeuiClosureHolder>
@property (nonatomic, assign) AeClosure* closure;
@end
@implementation AeuiButtonTarget
- (void)fire {
    if (self.closure && self.closure->fn)
        ((void(*)(void*))self.closure->fn)(self.closure->env);
}
@end

@interface AeuiToggleTarget : NSObject <AeuiClosureHolder>
@property (nonatomic, assign) AeClosure* closure;
@end
@implementation AeuiToggleTarget
- (void)changed:(UISwitch*)sw {
    if (self.closure && self.closure->fn)
        ((void(*)(void*, intptr_t))self.closure->fn)(
            self.closure->env, (intptr_t)(sw.isOn ? 1 : 0));
}
@end

@interface AeuiSliderTarget : NSObject <AeuiClosureHolder>
@property (nonatomic, assign) AeClosure* closure;
@end
@implementation AeuiSliderTarget
- (void)changed:(UISlider*)s {
    if (self.closure && self.closure->fn)
        ((void(*)(void*, double))self.closure->fn)(self.closure->env, (double)s.value);
}
@end

@interface AeuiFieldTarget : NSObject <AeuiClosureHolder>
@property (nonatomic, assign) AeClosure* closure;
@end
@implementation AeuiFieldTarget
- (void)changed:(UITextField*)f {
    if (self.closure && self.closure->fn) {
        const char* cs = f.text ? f.text.UTF8String : "";
        ((void(*)(void*, const char*))self.closure->fn)(self.closure->env, cs);
    }
}
// on_submit: Return (EditingDidEndOnExit), the same cb(text) shape.
- (void)submitted:(UITextField*)f { [self changed:f]; }
@end

// ---------------------------------------------------------------------------
// App lifecycle — one UIWindow + a root UIViewController hosting the body view.
// ---------------------------------------------------------------------------
static int g_root_handle = 0;
static int g_want_w = 0;
static int g_want_h = 0;
// Signed apps enter UIKit before executing the Aether builder. Scroll/text
// controls created before UIApplicationMain can capture uninitialised touch
// delivery state, then raise inside _delayTouchesForEvent on the first tap.
static int (*aeui_program_main)(int, char **) = NULL;
static int aeui_program_argc;
static char **aeui_program_argv;
static int aeui_program_started;


// The root view controller hosting the app body — shared by the scene path
// (modern, iOS 13+/iPad/Catalyst) and the legacy app-delegate path.
// The root view controller: a plain one that can ask for the pointer to be
// locked (iPadOS 14: prefersPointerLocked; the scene grants it when it is
// full-screen and in front, and says so through its pointerLockState).
static void aeui_traits_changed(void);
@interface AeuiRootVC : UIViewController
@property (assign) BOOL aeuiLockPointer;
@end
@implementation AeuiRootVC
- (BOOL)prefersPointerLocked { return self.aeuiLockPointer; }
- (void)traitCollectionDidChange:(UITraitCollection*)was {   // on_appearance_change
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"   // iOS 17's successor is not in 13 to 16
    [super traitCollectionDidChange:was];
#pragma clang diagnostic pop
    aeui_traits_changed();
}
- (void)viewDidLayoutSubviews {   // window_on_resize: opened, turned, or split
    [super viewDidLayoutSubviews];
    CGSize s = self.view.bounds.size;
    aether_ui_window_resized(1, (int)lround(s.width), (int)lround(s.height));
    aether_ui_settings_maybe_changed();   // turned: the insets are other ones
}
- (void)viewSafeAreaInsetsDidChange {
    [super viewSafeAreaInsetsDidChange];
    aether_ui_settings_maybe_changed();
}
@end

static void aeui_watch_keyboard(void);
static UIViewController* aeui_build_root_vc(void) {
    aeui_watch_keyboard();
    UIViewController* vc = [[AeuiRootVC alloc] init];
    vc.view.backgroundColor = [UIColor systemBackgroundColor];
    UIView* root = (__bridge UIView*)aether_ui_get_widget(g_root_handle);
    if (root) {
        root.translatesAutoresizingMaskIntoConstraints = NO;
        [vc.view addSubview:root];
        // The body FILLS the window, as on every other backend (AppKit pins
        // the root to the content view's four edges, GTK makes it the
        // window's child, Android MATCH_PARENTs it), so its slack reaches
        // the children that expand -- a canvas takes the screen's height as
        // it takes a desktop window's. (It used to be pinned bottom <= the
        // safe area: the body hugged its content and a canvas never grew.)
        // Inset by the view's layout margins -- the safe area plus the
        // system's side margins (16pt iPhone, 20pt iPad) -- the platform's
        // own content inset, as Android insets its body 16dp: content flush
        // to the glass edge reads as a layout bug on a phone.
        UILayoutGuide* g = vc.view.layoutMarginsGuide;
        [NSLayoutConstraint activateConstraints:@[
            [root.topAnchor constraintEqualToAnchor:g.topAnchor],
            [root.leadingAnchor constraintEqualToAnchor:g.leadingAnchor],
            [root.trailingAnchor constraintEqualToAnchor:g.trailingAnchor],
            [root.bottomAnchor constraintEqualToAnchor:g.bottomAnchor],
        ]];
    }
    return vc;
}

// Modern scene lifecycle. A UIWindow created without a UIWindowScene paints but
// never COMPOSITES on iOS 13+/iPad/Catalyst — the window has to belong to the
// scene UIKit hands us here. This is also the seam iPad multi-window / Stage
// Manager plugs into. Activated by the UIApplicationSceneManifest in Info.plist
// (the packaging step emits it); without that manifest UIKit uses the legacy
// app-delegate path below instead.
API_AVAILABLE(ios(13.0))
static void aeui_window_hears_nav(UIWindow* w);
@interface AetherSceneDelegate : UIResponder <UIWindowSceneDelegate>
@property (strong, nonatomic) UIWindow* window;
@end
static void aeui_window_take_appearance(UIWindow* w);
@implementation AetherSceneDelegate
- (void)scene:(UIScene*)scene willConnectToSession:(UISceneSession*)session
      options:(UISceneConnectionOptions*)connectionOptions {
    (void)session;
    if (![scene isKindOfClass:[UIWindowScene class]]) return;
    self.window = [[UIWindow alloc] initWithWindowScene:(UIWindowScene*)scene];
    aeui_window_take_appearance(self.window);
    self.window.rootViewController = aeui_build_root_vc();
    aeui_window_hears_nav(self.window);
    [self.window makeKeyAndVisible];
    [self scene:scene openURLContexts:connectionOptions.URLContexts];   // started for it
}
// A link of a scheme the app's Info.plist claims (CFBundleURLTypes).
- (void)scene:(UIScene*)scene openURLContexts:(NSSet<UIOpenURLContext*>*)contexts {
    (void)scene;
    for (UIOpenURLContext* c in contexts)
        if (![c.URL isFileURL]) aether_ui_app_link([[c.URL absoluteString] UTF8String]);
}
- (void)sceneWillEnterForeground:(UIScene*)scene { (void)scene; aether_ui_app_seen(1); }
- (void)sceneDidEnterBackground:(UIScene*)scene { (void)scene; aether_ui_app_seen(0); }
@end
int aether_ui_link_handoff_impl(const char* scheme, const char* link) { (void)scheme; (void)link; return 0; }

@interface AetherAppDelegate : UIResponder <UIApplicationDelegate>
@property (strong, nonatomic) UIWindow* window;
@end
@implementation AetherAppDelegate
- (BOOL)application:(UIApplication*)application
        didFinishLaunchingWithOptions:(NSDictionary*)launchOptions {
    (void)application; (void)launchOptions;
    if (aeui_program_main) {
        int (*entry)(int,char **)=aeui_program_main;
        aeui_program_main=NULL;
        aeui_program_started=1;
        int result=entry(aeui_program_argc,aeui_program_argv);
        if (result!=0) exit(result);
    }
    // Legacy fallback: only used when no scene manifest is present (the scene
    // path handles the window otherwise). A pre-scenes runtime lands here.
    if (@available(iOS 13.0, *)) return YES;
    CGRect bounds = CGRectMake(0, 0,
                               g_want_w > 0 ? g_want_w : 390,
                               g_want_h > 0 ? g_want_h : 844);
    self.window = [[UIWindow alloc] initWithFrame:bounds];
    self.window.rootViewController = aeui_build_root_vc();
    aeui_window_hears_nav(self.window);
    [self.window makeKeyAndVisible];
    return YES;
}
// Route new scene sessions to AetherSceneDelegate in code, so no per-app
// delegate-class wiring is needed in the Info.plist manifest.
- (UISceneConfiguration*)application:(UIApplication*)application
    configurationForConnectingSceneSession:(UISceneSession*)connectingSceneSession
    options:(UISceneConnectionOptions*)options API_AVAILABLE(ios(13.0)) {
    (void)application; (void)options;
    UISceneConfiguration* cfg = [UISceneConfiguration
        configurationWithName:@"Default"
        sessionRole:connectingSceneSession.role];
    cfg.delegateClass = [AetherSceneDelegate class];
    return cfg;
}
@end

// ── Background work: std.worker's main-thread poster ───────────────────
// Same as AppKit: the pool thread hands the job to the main queue. Installed
// under headless too -- this backend's headless run spins a CFRunLoop that
// services the main queue (see aether_ui_app_run_raw), so a posted job does
// land. See the header for the contract.
static int aeui_worker_poster_installed = 0;

static void aeui_worker_post(void* env, void* job) {
    (void)env;
    dispatch_async(dispatch_get_main_queue(), ^{
        aether_worker_deliver(job);
    });
}

void aether_ui_worker_poster_install_impl(void) {
    if (aeui_worker_poster_installed) return;
    AetherUiWorkerClosure poster;
    poster.fn = (void (*)(void))aeui_worker_post;
    poster.env = NULL;
    aether_worker_set_main_poster(poster);
    aeui_worker_poster_installed = 1;
}

int aether_ui_on_ui_thread_impl(void) {
    return [NSThread isMainThread] ? 1 : 0;
}

int aether_ui_app_create(const char* title, int width, int height) {
    aether_ui_worker_poster_install_impl();   // std.worker completions reach the UI thread
    (void)title;  // iOS has no window title chrome
    g_want_w = width;
    g_want_h = height;
    return 1;
}

void aether_ui_app_set_body(int app_handle, int root_handle) {
    (void)app_handle;
    g_root_handle = root_handle;
}

// Headless canvas snapshot — defined in the canvas section (needs canvas_states
// in scope). Writes every canvas to <dir>/canvas_<id>.png through the same
// offscreen write_png path the goldens use.
static void aeui_snapshot_canvases(const char* dir);
static void aeui_prime_canvases(void);

void aether_ui_app_run_raw(int app_handle) {
    (void)app_handle;
    // UIKit already owns the event loop. Return to didFinishLaunching so scene
    // connection can present the completed tree, never call UIApplicationMain twice.
    if (aeui_program_started) return;
    // Headless: there is no host to run a UIApplication against, but the process
    // must STAY ALIVE so the driver test server (started before this in
    // surface_run_impl) can serve — the widget tree and canvas command buffer
    // are already built by the window(){} block body. A bare CFRunLoop keeps us
    // alive AND services the main queue, which is required because the server
    // thread's read_pixel/redraw routes marshal to main via dispatch. This is
    // what lets the UIKit backend be driven headlessly (e.g. under Mac Catalyst)
    // exactly as the AppKit/GTK4/win32 backends are. /shutdown exits the process.
    if (aeui_is_headless()) {
        // One-shot headless render: dump every canvas to PNG and exit, so an
        // app's scene can be captured with no window, driver or display —
        // house rule #4 (everything renderable renders via write_png).
        const char* snap = getenv("AETHER_UI_SNAPSHOT_DIR");
        if (snap && snap[0]) {
            // Give each canvas its allocation (on_resize never fires with no
            // window, so the vg viewBox→px map would stay degenerate), then let
            // refresh timers run so an ANIMATED scene (vg.live scene_set_
            // refreshing) emits a frame into the command buffer before capture.
            aeui_prime_canvases();
            CFRunLoopRunInMode(kCFRunLoopDefaultMode, 1.0, false);
            aeui_snapshot_canvases(snap);
            return;
        }
        CFRunLoopRun();
        return;
    }
    @autoreleasepool {
        char arg0[] = "aether-ui";
        char* argv[] = { arg0, NULL };
        UIApplicationMain(1, argv, nil,
                          NSStringFromClass([AetherAppDelegate class]));
    }
}

// iOS packaging entry point; the generated app C is compiled with its main
// renamed, while this C/ObjC shim remains the process's actual main.
int aether_ui_ios_main(int argc,char **argv,int (*entry)(int,char **)) {
    if (aeui_is_headless()) return entry(argc,argv);
    aeui_program_main=entry;
    aeui_program_argc=argc;
    aeui_program_argv=argv;
    @autoreleasepool {
        return UIApplicationMain(argc,argv,nil,NSStringFromClass([AetherAppDelegate class]));
    }
}

void aether_ui_app_run_headless_impl(void) { /* no UI loop under headless */ }

// ---------------------------------------------------------------------------
// Surface table — platform-agnostic handle bookkeeping (mirrors AppKit/GTK4).
// ---------------------------------------------------------------------------
#define AUI_SURFACE_WINDOW 0
#define AUI_SURFACE_RENDER 1
#define AUI_SURFACE_RECORD 2

typedef struct {
    int container_handle;
    int kind;
    int app_handle;
    int diag_count;
} SurfaceEntry;

static SurfaceEntry* surfaces = NULL;
static int surface_count = 0;
static int surface_capacity = 0;

static SurfaceEntry* surface_for_container(int container_handle) {
    for (int i = 0; i < surface_count; i++)
        if (surfaces[i].container_handle == container_handle) return &surfaces[i];
    return NULL;
}

static SurfaceEntry* surface_add(int container_handle, int kind, int app_handle) {
    if (surface_count >= surface_capacity) {
        surface_capacity = surface_capacity == 0 ? 4 : surface_capacity * 2;
        surfaces = realloc(surfaces, sizeof(SurfaceEntry) * surface_capacity);
    }
    SurfaceEntry* s = &surfaces[surface_count++];
    s->container_handle = container_handle;
    s->kind = kind;
    s->app_handle = app_handle;
    s->diag_count = 0;
    return s;
}

int aether_ui_surface_container_new_impl(int kind) {
    int container = aether_ui_vstack_create(0);
    surface_add(container, kind, 0);
    return container;
}

// Deferred-flush registry — mirrors AppKit/GTK4 so the AeVG deferred-colour
// path flushes identically.
static AeClosure** deferred_flushes = NULL;
static int deferred_flush_count = 0;
static int deferred_flush_capacity = 0;

void aether_ui_register_deferred_flush_impl(void* boxed_closure) {
    if (!boxed_closure) return;
    if (deferred_flush_count >= deferred_flush_capacity) {
        deferred_flush_capacity = deferred_flush_capacity == 0 ? 4
                                  : deferred_flush_capacity * 2;
        deferred_flushes = realloc(deferred_flushes,
                                   sizeof(AeClosure*) * deferred_flush_capacity);
    }
    deferred_flushes[deferred_flush_count++] = (AeClosure*)boxed_closure;
}

void aether_ui_surface_flush_deferred_impl(void) {
    for (int i = 0; i < deferred_flush_count; i++) {
        AeClosure* c = deferred_flushes[i];
        if (c && c->fn) ((void(*)(void*))c->fn)(c->env);
    }
    deferred_flush_count = 0;
}

void aether_ui_surface_run_impl(int container_handle,
                                const char* title, int width, int height) {
    SurfaceEntry* s = surface_for_container(container_handle);
    if (!s || s->kind != AUI_SURFACE_WINDOW) return;
    aether_ui_surface_flush_deferred_impl();
    int app = aether_ui_app_create(title, width, height);
    s->app_handle = app;
    aether_ui_app_set_body(app, container_handle);
    // Auto-start the driver test server when AETHER_UI_TEST_PORT is set, as the
    // AppKit/Win32/GTK4 run loops do — the window(){} block form owns the loop.
    const char* test_port_env = getenv("AETHER_UI_TEST_PORT");
    if (test_port_env) {
        int port = atoi(test_port_env);
        if (port > 0) aether_ui_enable_test_server_impl(port, container_handle);
    }
    aether_ui_app_run_raw(app);
}

int aether_ui_surface_note_interactive_impl(int container_handle) {
    SurfaceEntry* s = surface_for_container(container_handle);
    if (!s) return 0;
    if (s->kind == AUI_SURFACE_WINDOW) return 0;
    s->diag_count++;
    return 1;
}

int aether_ui_surface_diag_count_impl(int container_handle) {
    SurfaceEntry* s = surface_for_container(container_handle);
    return s ? s->diag_count : 0;
}

// ---------------------------------------------------------------------------
// Stack layout — UIStackView is the direct UIKit analogue of NSStackView.
// alignment=Fill makes arranged children fill the cross axis (what the AppKit
// backend pins by hand); distribution=Fill lets spacers absorb slack.
// ---------------------------------------------------------------------------

// on_layout's hook: the closure and the size it last fired for. A stack
// keeps its hooks in an array of its own, so a second on_layout on the same
// stack adds a hook rather than replacing the first, and they all go with
// the stack.
@interface AeuiLayoutHook : NSObject <AeuiClosureHolder>
@property (nonatomic, assign) AeClosure* closure;
@property (nonatomic, assign) int lastW, lastH;
@end
@implementation AeuiLayoutHook
@end

// Every vstack/hstack is one of these so that on_layout has a
// layoutSubviews to hang off: the pass UIKit runs whenever the view's
// allocation is recomputed, which is exactly the GeometryReader's signal.
// It replaces a KVO on the layer's bounds (aether-ui#144). That observer
// could never be owned by the view, because an observed layer must lose
// its observers before it deallocates and a helper released by the view's
// own teardown cannot promise to run first; so it was parked for the life
// of the app instead, which leaked one observer per on_layout and still
// left the layer deallocating with the observer registered when the stack
// was retired. An override has nothing registered anywhere, so there is
// nothing to unregister and no order to get wrong.
//
// It is also what set_focusable turns on: UIView answers NO to
// canBecomeFirstResponder and has no setter, so a plain container could
// never take focus however hard focus_impl tried, and a listbox's rows
// (focusable by contract, so arrow keys have somewhere to land) never
// owned it -- Down and Home did nothing on iOS. The flag defaults to NO,
// so an unmarked stack behaves as before; AppKit's AetherStackView does
// the same. A focused stack delivers hardware-keyboard presses the way
// the desktop backends deliver key events: to the window's key handler.
@interface AeuiStackView : UIStackView
@property (nonatomic, strong) NSMutableArray<AeuiLayoutHook*>* layoutHooks;
@property (nonatomic, assign) BOOL aeuiFocusable;
// Box packing (vstack/hstack only; see aeui_stack_enable_packing).
@property (nonatomic, strong) UIView* aeuiSlack;
@property (nonatomic, weak) UIView* aeuiSlackCut;
@property (nonatomic, assign) UILayoutPriority aeuiAutoHugH, aeuiAutoHugV;
- (void)aeuiRepack;
@end

int aether_ui_window_key_deliver(const char* key_name, int mods);

// A UIPress as the key name and modifier bits window_key_deliver takes:
// the names the desktop backends use for the navigation keys, and the
// character itself for the rest. 1 shift, 2 ctrl, 4 alt, 8 cmd.
static int aeui_press_key_name(UIPress* press, char* out, int outsz) API_AVAILABLE(ios(13.4)) {
    UIKey* key = press.key;
    if (!key) return 0;
    const char* name = NULL;
    switch (key.keyCode) {
        case UIKeyboardHIDUsageKeyboardUpArrow:    name = "Up"; break;
        case UIKeyboardHIDUsageKeyboardDownArrow:  name = "Down"; break;
        case UIKeyboardHIDUsageKeyboardLeftArrow:  name = "Left"; break;
        case UIKeyboardHIDUsageKeyboardRightArrow: name = "Right"; break;
        case UIKeyboardHIDUsageKeyboardHome:       name = "Home"; break;
        case UIKeyboardHIDUsageKeyboardEnd:        name = "End"; break;
        case UIKeyboardHIDUsageKeyboardPageUp:     name = "Page_Up"; break;
        case UIKeyboardHIDUsageKeyboardPageDown:   name = "Page_Down"; break;
        case UIKeyboardHIDUsageKeyboardReturnOrEnter: name = "Return"; break;
        case UIKeyboardHIDUsageKeyboardEscape:     name = "Escape"; break;
        case UIKeyboardHIDUsageKeyboardTab:        name = "Tab"; break;
        case UIKeyboardHIDUsageKeyboardDeleteOrBackspace: name = "BackSpace"; break;
        case UIKeyboardHIDUsageKeyboardDeleteForward: name = "Delete"; break;
        case UIKeyboardHIDUsageKeyboardSpacebar:   name = "space"; break;
        // The modifier keys alone, by the GDK names every backend gives them.
        case UIKeyboardHIDUsageKeyboardLeftShift:  name = "Shift_L"; break;
        case UIKeyboardHIDUsageKeyboardRightShift: name = "Shift_R"; break;
        case UIKeyboardHIDUsageKeyboardLeftControl:  name = "Control_L"; break;
        case UIKeyboardHIDUsageKeyboardRightControl: name = "Control_R"; break;
        case UIKeyboardHIDUsageKeyboardLeftAlt:  name = "Alt_L"; break;
        case UIKeyboardHIDUsageKeyboardRightAlt: name = "Alt_R"; break;
        case UIKeyboardHIDUsageKeyboardLeftGUI:  name = "Super_L"; break;
        case UIKeyboardHIDUsageKeyboardRightGUI: name = "Super_R"; break;
        default: break;
    }
    if (name) snprintf(out, (size_t)outsz, "%s", name);
    else {
        // What the key types with Shift (not Ctrl, Alt or Command), and
        // printable ASCII by its GDK name ("A", "comma", "exclam"), as the
        // desktop backends name it (#214); charactersIgnoringModifiers drops
        // Shift as well, so Shift+A came as "a".
        NSString* ch = key.charactersIgnoringModifiers;
        if (!(key.modifierFlags & (UIKeyModifierControl | UIKeyModifierAlternate | UIKeyModifierCommand))
            && key.characters.length == 1)
            ch = key.characters;
        const char* c = ch.UTF8String;
        if (!c || !c[0]) return 0;
        if (!c[1] && (unsigned char)c[0] < 0x80 && aeui_keyname_for_char((unsigned char)c[0], out, outsz)) { }
        else snprintf(out, (size_t)outsz, "%s", c);
    }
    int mods = 0;
    if (key.modifierFlags & UIKeyModifierShift)     mods |= 1;
    if (key.modifierFlags & UIKeyModifierControl)   mods |= 2;
    if (key.modifierFlags & UIKeyModifierAlternate) mods |= 4;
    if (key.modifierFlags & UIKeyModifierCommand)   mods |= 8;
    return 1 | (mods << 1);
}

// ── Box packing: where a stack's slack goes ──────────────────────────────
// GTK's boxes (and Android's LinearLayouts) give a box's leftover space to
// the children that ask to expand -- spacer(), a canvas, a weighted child --
// and leave it EMPTY at the end when none does; and a box that holds an
// expanding child expands in its own parent (GTK propagates hexpand/vexpand
// up the tree). AppKit gets the same outcome from NSStackView plus its
// hugging priorities. UIStackView's Fill distribution has no "empty"
// option: the slack always goes to the lowest-hugging arranged view, and on
// a tie to the FIRST -- so a row of three buttons stretched "Reset" across
// most of an iPhone (rubiks_cube on a real device) and, once the window body
// filled the screen, the first plain child of a vstack would have grown to
// the screen's height.
//
// The vstack/hstack a program builds therefore carries one backend-owned,
// unregistered trailing view (the "slack") that resists growing just under
// the default hugging (a zero length at priority 249.5): an expander -- a
// spacer (free to grow), a weighted child (hugging 249), a canvas (natural
// size held at only 150) -- still takes the space first; otherwise the
// slack does, and the
// children keep their natural size, packed at the start. It is never a
// widget (no handle, so the driver's children/indices skip it), takes no
// spacing (custom spacing 0 after the last real child), and is hidden --
// out of layout entirely -- under any distribution but Fill. A stack's own
// hugging follows its most eager child, so expansion propagates upward.
#define AEUI_SLACK_HUG ((UILayoutPriority)249.5f)

static UILayoutPriority aeui_child_min_hug(AeuiStackView* sv, UILayoutConstraintAxis ax) {
    UILayoutPriority m = UILayoutPriorityRequired;
    for (UIView* c in sv.arrangedSubviews) {
        if (c == sv.aeuiSlack || c.hidden) continue;
        UILayoutPriority h = [c contentHuggingPriorityForAxis:ax];
        if (h < m) m = h;
    }
    return m;
}

static void aeui_stack_enable_packing(AeuiStackView* sv) {
    UIView* slack = [[UIView alloc] init];
    slack.translatesAutoresizingMaskIntoConstraints = NO;
    slack.userInteractionEnabled = NO;
    slack.isAccessibilityElement = NO;
    for (int a = 0; a < 2; a++) {
        UILayoutConstraintAxis ax = a ? UILayoutConstraintAxisVertical : UILayoutConstraintAxisHorizontal;
        [slack setContentHuggingPriority:AEUI_SLACK_HUG forAxis:ax];
        [slack setContentCompressionResistancePriority:1 forAxis:ax];
    }
    // A plain UIView has no intrinsic size, so hugging alone would make the
    // slack FREE to grow -- ahead of a canvas, whose natural size is only a
    // priority-150 constraint. A zero length at the slack's own priority is
    // what makes it the space-taker of last resort.
    NSLayoutConstraint* z = sv.axis == UILayoutConstraintAxisVertical
        ? [slack.heightAnchor constraintEqualToConstant:0]
        : [slack.widthAnchor constraintEqualToConstant:0];
    z.priority = AEUI_SLACK_HUG;
    z.active = YES;
    sv.aeuiAutoHugH = [sv contentHuggingPriorityForAxis:UILayoutConstraintAxisHorizontal];
    sv.aeuiAutoHugV = [sv contentHuggingPriorityForAxis:UILayoutConstraintAxisVertical];
    sv.aeuiSlack = slack;
    [sv aeuiRepack];
}

// Spacers share a stack's slack equally. Two spacers are two views free to
// grow with nothing relating their sizes, and Auto Layout settles that
// arbitrarily: spacer/canvas/spacer put 82 points left of the canvas and
// none right (spacercanvas_demo on the simulator; AppKit gave the first
// spacer everything). Each spacer after the first is held equal to the first
// along the stack's axis, below required so a squeezed stack still lays out.
static void aeui_equalize_spacers(UIStackView* sv) {
    NSMutableArray* stale = [NSMutableArray array];
    for (NSLayoutConstraint* c in sv.constraints) {
        if ([c.identifier isEqualToString:@"aeui-spacer-eq"]) [stale addObject:c];
    }
    [NSLayoutConstraint deactivateConstraints:stale];
    BOOL horiz = sv.axis == UILayoutConstraintAxisHorizontal;
    UIView* first = nil;
    for (UIView* c in sv.arrangedSubviews) {
        if (!objc_getAssociatedObject(c, "aeui_spacer")) continue;
        if (!first) { first = c; continue; }
        NSLayoutConstraint* eq = horiz
            ? [c.widthAnchor constraintEqualToAnchor:first.widthAnchor]
            : [c.heightAnchor constraintEqualToAnchor:first.heightAnchor];
        eq.identifier = @"aeui-spacer-eq";
        eq.priority = 700;
        eq.active = YES;
    }
}

@implementation AeuiStackView
- (BOOL)canBecomeFirstResponder { return self.aeuiFocusable; }
// Real children go before the slack, at their index among real children.
- (void)addArrangedSubview:(UIView*)view {
    UIView* slack = self.aeuiSlack;
    if (slack && view != slack && slack.superview == self) {
        NSUInteger at = [self.arrangedSubviews indexOfObject:slack];
        if (at != NSNotFound) {
            [super insertArrangedSubview:view atIndex:at];
            [self aeuiRepack];
            if (objc_getAssociatedObject(view, "aeui_spacer")) aeui_equalize_spacers(self);
            return;
        }
    }
    [super addArrangedSubview:view];
    [self aeuiRepack];
    if (objc_getAssociatedObject(view, "aeui_spacer")) aeui_equalize_spacers(self);
}
- (void)insertArrangedSubview:(UIView*)view atIndex:(NSUInteger)index {
    UIView* slack = self.aeuiSlack;
    if (slack && view != slack && slack.superview == self) {
        NSUInteger at = [self.arrangedSubviews indexOfObject:slack];
        if (at != NSNotFound && index > at) index = at;
    }
    [super insertArrangedSubview:view atIndex:index];
    [self aeuiRepack];
    if (objc_getAssociatedObject(view, "aeui_spacer")) aeui_equalize_spacers(self);
}
- (void)setDistribution:(UIStackViewDistribution)distribution {
    [super setDistribution:distribution];
    [self aeuiRepack];
}
- (void)willRemoveSubview:(UIView*)subview {
    [super willRemoveSubview:subview];
    if (self.aeuiSlack && subview != self.aeuiSlack) [self setNeedsLayout];
}
// Idempotent: slack present and last, hidden unless Fill, no spacing before
// it, and the stack's hugging following its most eager child.
- (void)aeuiRepack {
    UIView* slack = self.aeuiSlack;
    if (!slack) return;
    if (slack.superview != self) [super addArrangedSubview:slack];   // e.g. after clear_children
    else if (self.arrangedSubviews.lastObject != slack) {
        [super removeArrangedSubview:slack];
        [super addArrangedSubview:slack];
    }
    BOOL fill = self.distribution == UIStackViewDistributionFill;
    // A stack holding an expander along its axis (a weighted child, a spacer,
    // a stack holding one) has no slack: the leftover must go to the
    // expander. With the slack there, the slacks all down the chain tied at
    // AEUI_SLACK_HUG and the window's own took it, and a weighted stack,
    // held to its content by its children's hugging (250) through the
    // stack's fill alignment, never outbid it: a window's vstack round a
    // weighted body stayed at its content height, and a weighted pane at its
    // label's width.
    BOOL expands = aeui_child_min_hug(self, self.axis) < AEUI_SLACK_HUG;
    BOOL hide = !fill || expands;
    if (slack.hidden != hide) slack.hidden = hide;
    NSArray* kids = self.arrangedSubviews;
    UIView* last = kids.count >= 2 ? kids[kids.count - 2] : nil;
    if (last != self.aeuiSlackCut) {
        UIView* old = self.aeuiSlackCut;
        if (old && old.superview == self)
            [self setCustomSpacing:UIStackViewSpacingUseDefault afterView:old];
        if (last) [self setCustomSpacing:0 afterView:last];
        self.aeuiSlackCut = last;
    }
    // Expansion propagates up -- unless the program set this stack's
    // hugging itself (weight()), which is left alone.
    for (int a = 0; a < 2; a++) {
        UILayoutConstraintAxis ax = a ? UILayoutConstraintAxisVertical : UILayoutConstraintAxisHorizontal;
        UILayoutPriority cur = [self contentHuggingPriorityForAxis:ax];
        UILayoutPriority mine = a ? self.aeuiAutoHugV : self.aeuiAutoHugH;
        if (cur != mine) continue;
        UILayoutPriority m = aeui_child_min_hug(self, ax);
        UILayoutPriority want = m < AEUI_SLACK_HUG ? m : UILayoutPriorityDefaultLow;
        if (want != cur) {
            [self setContentHuggingPriority:want forAxis:ax];
            if (a) self.aeuiAutoHugV = want; else self.aeuiAutoHugH = want;
            [self.superview setNeedsUpdateConstraints];
            [self.superview setNeedsLayout];
        }
    }
}
- (void)updateConstraints {
    [self aeuiRepack];   // bottom-up: children have settled their hugging
    [super updateConstraints];
}
- (void)pressesBegan:(NSSet<UIPress*>*)presses withEvent:(UIPressesEvent*)event {
    BOOL handled = NO;
    if (@available(iOS 13.4, *)) {
        for (UIPress* press in presses) {
            char name[64];
            int r = aeui_press_key_name(press, name, sizeof(name));
            if (!r) continue;
            // A handler that used the key claims it (key_claim): UIKit then
            // does not pass it on (a focus move); otherwise it goes on.
            aether_ui_key_claim_take();
            aether_ui_window_key_deliver(name, r >> 1);
            if (aether_ui_key_claim_take()) handled = YES;
        }
    }
    if (!handled) [super pressesBegan:presses withEvent:event];
}
- (void)layoutSubviews {
    [self aeuiRepack];   // a child removed or re-weighted since the last pass
    [super layoutSubviews];
    if (!self.layoutHooks) return;
    int w = (int)lround(self.bounds.size.width);
    int h = (int)lround(self.bounds.size.height);
    for (AeuiLayoutHook* hk in self.layoutHooks) {
        if (w == hk.lastW && h == hk.lastH) continue;   // change only
        hk.lastW = w; hk.lastH = h;
        AeClosure* c = hk.closure;
        if (!c || !c->fn) continue;
        // Deferred, as GTK defers to an idle: the closure is free to build
        // and mutate widgets (a GeometryReader), which must not happen
        // inside a layout pass.
        dispatch_async(dispatch_get_main_queue(), ^{
            /* on_layout hands its closure INTS (its callers declare
               |w: int, h: int|), unlike the canvas pointer callbacks. */
            ((void(*)(void*, intptr_t, intptr_t))c->fn)(c->env, (intptr_t)w, (intptr_t)h);
        });
    }
}
@end

static UIStackView* make_stack(UILayoutConstraintAxis axis, int spacing) {
    UIStackView* stack = [[AeuiStackView alloc] init];
    stack.axis = axis;
    stack.spacing = (CGFloat)spacing;
    stack.alignment = UIStackViewAlignmentFill;
    stack.distribution = UIStackViewDistributionFill;
    stack.translatesAutoresizingMaskIntoConstraints = NO;
    return stack;
}

// vstack/hstack pack like GTK boxes (see aeui_stack_enable_packing); the
// other stacks make_stack builds (grid rows, forms, tabs) keep plain Fill,
// since they index their arranged views directly.
int aether_ui_vstack_create(int spacing) {
    UIStackView* sv = make_stack(UILayoutConstraintAxisVertical, spacing);
    aeui_stack_enable_packing((AeuiStackView*)sv);
    return register_widget_typed((__bridge void*)sv, AUI_VSTACK);
}

int aether_ui_hstack_create(int spacing) {
    UIStackView* sv = make_stack(UILayoutConstraintAxisHorizontal, spacing);
    aeui_stack_enable_packing((AeuiStackView*)sv);
    return register_widget_typed((__bridge void*)sv, AUI_HSTACK);
}

int aether_ui_spacer_create(void) {
    UIView* v = [[UIView alloc] init];
    v.translatesAutoresizingMaskIntoConstraints = NO;
    // Low hugging + low compression resistance → the spacer soaks up slack.
    [v setContentHuggingPriority:UILayoutPriorityDefaultLow - 1
                         forAxis:UILayoutConstraintAxisHorizontal];
    [v setContentHuggingPriority:UILayoutPriorityDefaultLow - 1
                         forAxis:UILayoutConstraintAxisVertical];
    [v setContentCompressionResistancePriority:UILayoutPriorityDefaultLow - 1
                                       forAxis:UILayoutConstraintAxisHorizontal];
    [v setContentCompressionResistancePriority:UILayoutPriorityDefaultLow - 1
                                       forAxis:UILayoutConstraintAxisVertical];
    // Marked so a stack can find its spacers and keep them equal
    // (aeui_equalize_spacers).
    objc_setAssociatedObject(v, "aeui_spacer", @YES, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
    return register_widget_typed((__bridge void*)v, AUI_SPACER);
}

int aether_ui_divider_create(void) {
    UIView* v = [[UIView alloc] init];
    v.translatesAutoresizingMaskIntoConstraints = NO;
    v.backgroundColor = [UIColor separatorColor];
    [v.heightAnchor constraintEqualToConstant:1.0].active = YES;
    return register_widget_typed((__bridge void*)v, AUI_DIVIDER);
}

static const char kGridCols;   // a grid's column count (associated object key)

// Scroll containers are vertical: content follows viewport width, while its
// natural/explicit height defines the scroll range. Pinning to the scroll view's
// own bottom instead would force content to viewport height and prevent scroll.
static void aeui_scroll_attach(UIScrollView *scroll, UIView *child) {
    child.translatesAutoresizingMaskIntoConstraints = NO;
    [scroll addSubview:child];
    UILayoutGuide *content = scroll.contentLayoutGuide;
    [NSLayoutConstraint activateConstraints:@[
        [child.topAnchor constraintEqualToAnchor:content.topAnchor],
        [child.leadingAnchor constraintEqualToAnchor:content.leadingAnchor],
        [child.trailingAnchor constraintEqualToAnchor:content.trailingAnchor],
        [child.bottomAnchor constraintEqualToAnchor:content.bottomAnchor],
        [child.widthAnchor constraintEqualToAnchor:scroll.frameLayoutGuide.widthAnchor],
    ]];
}

void aether_ui_widget_add_child_ctx(void* parent_ctx, int child_handle) {
    int parent_handle = (int)(intptr_t)parent_ctx;
    UIView* parent = (__bridge UIView*)aether_ui_get_widget(parent_handle);
    UIView* child = (__bridge UIView*)aether_ui_get_widget(child_handle);
    if (!parent || !child) return;
    if (get_widget_type(parent_handle) == AUI_BUTTON) {
        // A button's block: what is declared in it is the button's face
        // (button { canvas... }), as ui.button_set_content gives it.
        aether_ui_widget_set_child_impl(parent_handle, child_handle);
        return;
    }
    if (get_widget_type(parent_handle) == AUI_GRID) {
        // A grid's block: each child takes the next cell, row by row (after
        // the last row's last cell; grid_place fills rows from the left).
        NSNumber* cn = objc_getAssociatedObject(parent, &kGridCols);
        int cols = cn ? cn.intValue : 1;
        NSArray* rows = ((UIStackView*)parent).arrangedSubviews;
        int row = (int)rows.count - 1, col = 0;
        if (row < 0) row = 0;
        else {
            col = (int)((UIStackView*)rows[row]).arrangedSubviews.count;
            if (col >= cols) { row++; col = 0; }
        }
        aether_ui_grid_place(parent_handle, child_handle, row, col, 1, 1);
        return;
    }
    if ([parent isKindOfClass:[UIStackView class]]) {
        [(UIStackView*)parent addArrangedSubview:child];
    } else if ([parent isKindOfClass:[UIScrollView class]]) {
        aeui_scroll_attach((UIScrollView *)parent, child);
    } else if (get_widget_type(parent_handle) == AUI_WRAP) {
        // Flow layout positions children by frame, so they must NOT be driven
        // by Auto Layout — flip the child back to autoresizing.
        child.translatesAutoresizingMaskIntoConstraints = YES;
        [parent addSubview:child];
        [parent setNeedsLayout];
        [parent invalidateIntrinsicContentSize];
    } else if (get_widget_type(parent_handle) == AUI_ZSTACK) {
        // zstack: children overlap, each pinned to fill the parent (z-order =
        // insertion order, last on top).
        child.translatesAutoresizingMaskIntoConstraints = NO;
        [parent addSubview:child];
        [NSLayoutConstraint activateConstraints:@[
            [child.topAnchor constraintEqualToAnchor:parent.topAnchor],
            [child.leadingAnchor constraintEqualToAnchor:parent.leadingAnchor],
            [child.trailingAnchor constraintEqualToAnchor:parent.trailingAnchor],
            [child.bottomAnchor constraintEqualToAnchor:parent.bottomAnchor],
        ]];
    } else {
        [parent addSubview:child];
    }
}

// Retired, not just detached: see aeui_unregister_view_tree.
void aether_ui_remove_child_impl(int parent_handle, int child_handle) {
    (void)parent_handle;
    UIView* child = (__bridge UIView*)aether_ui_get_widget(child_handle);
    if (!child) return;
    aeui_unregister_view_tree(child);
    [child removeFromSuperview];  // also removes it as arranged
}

void aether_ui_clear_children_impl(int handle) {
    UIView* v = (__bridge UIView*)aether_ui_get_widget(handle);
    if (!v) return;
    NSArray<UIView*>* kids = [v.subviews copy];
    for (UIView* k in kids) {
        aeui_unregister_view_tree(k);
        [k removeFromSuperview];
    }
}

// ---------------------------------------------------------------------------
// Text — UILabel.
// ---------------------------------------------------------------------------
// A label that can carry cell decorations (aether_ui_text_set_decor): a bar
// painted under its text, edge lines and a corner triangle over it. The
// view's background colour is behind all of it, as before.
typedef struct { int e[8]; double bar; int bar_rgb; int corner; int any; } AeuiLabelDecor;

static UIColor* aeui_rgb_uicolor(int rgb) {
    return [UIColor colorWithRed:((rgb >> 16) & 255) / 255.0 green:((rgb >> 8) & 255) / 255.0
                            blue:(rgb & 255) / 255.0 alpha:1.0];
}

@interface AetherUILabel : UILabel
- (AeuiLabelDecor*)aeuiDecor;
@property (assign) int aeuiValign;        // 0 UILabel's (centred), 1 top, 2 middle, 3 bottom
@property (assign) int aeuiIndent;        // pt
@property (assign) CGFloat aeuiRotation;  // degrees, counter-clockwise
@end

@implementation AetherUILabel {
    AeuiLabelDecor _decor;
}
- (AeuiLabelDecor*)aeuiDecor { return &_decor; }
// Typography's indent and vertical placement (aether_ui_typo.h), as the
// rect the text is drawn in.
- (CGRect)aeuiTextRect:(CGRect)b {
    CGRect r = b;
    if (self.aeuiIndent > 0) { r.origin.x += self.aeuiIndent; r.size.width = MAX(0, r.size.width - self.aeuiIndent); }
    if (self.aeuiValign > 0) {
        CGRect t = [self textRectForBounds:r limitedToNumberOfLines:self.numberOfLines];
        CGFloat room = r.size.height - t.size.height;
        if (room > 0) {
            r.origin.y += self.aeuiValign == 1 ? 0 : self.aeuiValign == 2 ? room / 2 : room;
            r.size.height = t.size.height;
        }
    }
    return r;
}
- (void)drawTextInRect:(CGRect)rect {
    if (self.aeuiValign == 0 && self.aeuiIndent == 0) { [super drawTextInRect:rect]; return; }
    [super drawTextInRect:[self aeuiTextRect:rect]];
}
- (void)drawRect:(CGRect)rect {
    if (self.aeuiRotation != 0.0) {
        // Turned about its own centre, brought to the box's, clipped to it.
        CGFloat r = self.aeuiRotation;
        self.aeuiRotation = 0.0;
        CGContextRef c = UIGraphicsGetCurrentContext();
        CGContextSaveGState(c);
        CGContextClipToRect(c, self.bounds);
        CGRect tr = [self textRectForBounds:self.bounds limitedToNumberOfLines:self.numberOfLines];
        CGFloat tx = CGRectGetMidX(tr), ty = CGRectGetMidY(tr);
        if (self.textAlignment == NSTextAlignmentLeft || self.textAlignment == NSTextAlignmentNatural) tx = tr.origin.x + tr.size.width / 2;
        CGContextTranslateCTM(c, CGRectGetMidX(self.bounds), CGRectGetMidY(self.bounds));
        CGContextRotateCTM(c, -r * M_PI / 180.0);
        CGContextTranslateCTM(c, -tx, -ty);
        [self drawRect:rect];
        CGContextRestoreGState(c);
        self.aeuiRotation = r;
        return;
    }
    CGRect b = self.bounds;
    AeuiLabelDecor* d = &_decor;
    BOOL rtl = self.effectiveUserInterfaceLayoutDirection == UIUserInterfaceLayoutDirectionRightToLeft;
    if (d->any && d->bar != 0.0) {
        CGFloat f = d->bar < 0 ? -d->bar : d->bar;
        CGFloat w = b.size.width * f;
        BOOL from_left = (d->bar > 0) != rtl;
        [aeui_rgb_uicolor(d->bar_rgb) setFill];
        UIRectFill(CGRectMake(from_left ? b.origin.x : CGRectGetMaxX(b) - w, b.origin.y, w, b.size.height));
    }
    [super drawRect:rect];
    if (!d->any) return;
    for (int k = 0; k < 4; k++) {
        int wd = d->e[k * 2];
        if (wd <= 0) continue;
        CGRect r;
        if (k == 0) r = CGRectMake(b.origin.x, b.origin.y, b.size.width, wd);
        else if (k == 1) r = CGRectMake(CGRectGetMaxX(b) - wd, b.origin.y, wd, b.size.height);
        else if (k == 2) r = CGRectMake(b.origin.x, CGRectGetMaxY(b) - wd, b.size.width, wd);
        else r = CGRectMake(b.origin.x, b.origin.y, wd, b.size.height);
        [aeui_rgb_uicolor(d->e[k * 2 + 1]) setFill];
        UIRectFill(r);
    }
    if (d->corner >= 0) {
        CGFloat x = rtl ? b.origin.x : CGRectGetMaxX(b);
        CGFloat dx = rtl ? 6 : -6;
        UIBezierPath* p = [UIBezierPath bezierPath];
        [p moveToPoint:CGPointMake(x, b.origin.y)];
        [p addLineToPoint:CGPointMake(x + dx, b.origin.y)];
        [p addLineToPoint:CGPointMake(x, b.origin.y + 6)];
        [p closePath];
        [aeui_rgb_uicolor(d->corner) setFill];
        [p fill];
    }
}
@end

// Underline and line-through, as the label's attributed text, made again
// from its plain text, font, colour, alignment and line breaking whenever
// any of them changes (setting .text drops attributes).
static void aeui_uilabel_redecorate(UILabel* l) {
    NSNumber* ts = objc_getAssociatedObject(l, "aeui_text_style");
    int v = ts ? ts.intValue : 0;
    AeuiTypo* ty = aeui_typo_of(aether_ui_handle_for_widget((__bridge void*)l));
    int dbl = ty && ty->underline == 2, script = ty ? ty->script : 0;
    if (!(v & 6) && !dbl && !script) {
        NSNumber* had = objc_getAssociatedObject(l, "aeui_decorated");
        if (had.boolValue) {
            // UILabel gives text set later the attributes of what it held, and
            // a nil attributedText does not end that: a grid's cell once
            // underlined stayed so under every row that scrolled into it. So
            // they are said to be off, and then the text is plain.
            NSString* plain = l.text ?: @"";
            l.attributedText = [[NSAttributedString alloc] initWithString:(plain.length ? plain : @" ")
                attributes:@{NSUnderlineStyleAttributeName: @0, NSStrikethroughStyleAttributeName: @0,
                             NSBaselineOffsetAttributeName: @0,
                             NSFontAttributeName: l.font ?: [UIFont systemFontOfSize:[UIFont labelFontSize]],
                             NSForegroundColorAttributeName: l.textColor ?: [UIColor labelColor]}];
            l.text = plain;
            objc_setAssociatedObject(l, "aeui_decorated", nil, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
        }
        return;
    }
    NSMutableParagraphStyle* ps = [[NSMutableParagraphStyle alloc] init];
    ps.alignment = l.textAlignment;
    ps.lineBreakMode = l.lineBreakMode;
    NSMutableDictionary* at = [NSMutableDictionary dictionary];
    if (l.font) at[NSFontAttributeName] = l.font;
    if (l.textColor) at[NSForegroundColorAttributeName] = l.textColor;
    at[NSParagraphStyleAttributeName] = ps;
    if (v & 2 || dbl) at[NSUnderlineStyleAttributeName] = @(dbl ? NSUnderlineStyleDouble : NSUnderlineStyleSingle);
    if (v & 4) at[NSStrikethroughStyleAttributeName] = @(NSUnderlineStyleSingle);
    if (script && l.font) {
        // Super- or subscript: two thirds the size, the baseline a third of
        // it up or a fifth down.
        CGFloat sz = l.font.pointSize;
        at[NSFontAttributeName] = [l.font fontWithSize:sz * 0.66];
        at[NSBaselineOffsetAttributeName] = @(script == 1 ? sz * 0.33 : -sz * 0.2);
    }
    l.attributedText = [[NSAttributedString alloc] initWithString:(l.text ?: @"") attributes:at];
    objc_setAssociatedObject(l, "aeui_decorated", @YES, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
}

static void aeui_view_redecorate(UIView* v) {
    if ([v isKindOfClass:[UILabel class]]) aeui_uilabel_redecorate((UILabel*)v);
}

// A label's typography (aether_ui_typo.h): the double underline and the
// script in its attributed string, the placement and indent where its text
// is drawn, the rotation as it draws.
static void aeui_typo_apply(int handle, const AeuiTypo* t) {
    UIView* v = (__bridge UIView*)aether_ui_get_widget(handle);
    if (![v isKindOfClass:[AetherUILabel class]]) return;
    AetherUILabel* l = (AetherUILabel*)v;
    l.aeuiValign = t->valign;
    l.aeuiIndent = t->indent;
    l.aeuiRotation = t->rotation;
    aeui_uilabel_redecorate(l);
    [l setNeedsDisplay];
}

// Where a UILabel draws its text anyway.
void aether_ui_text_set_middle_impl(int handle) { (void)handle; }

int aether_ui_text_create(const char* text) {
    UILabel* label = [[AetherUILabel alloc] init];
    label.translatesAutoresizingMaskIntoConstraints = NO;
    label.text = [NSString stringWithUTF8String:text ? text : ""];
    label.numberOfLines = 1;
    return register_widget_typed((__bridge void*)label, AUI_TEXT);
}

int aether_ui_text_wrapped_create(const char* text, int wrap_width_px) {
    UILabel* label = [[AetherUILabel alloc] init];
    label.translatesAutoresizingMaskIntoConstraints = NO;
    label.text = [NSString stringWithUTF8String:text ? text : ""];
    label.numberOfLines = 0;
    if (wrap_width_px > 0) {
        label.preferredMaxLayoutWidth = (CGFloat)wrap_width_px;
        [label.widthAnchor constraintEqualToConstant:(CGFloat)wrap_width_px].active = YES;
    }
    return register_widget_typed((__bridge void*)label, AUI_TEXT);
}

// A text view that does not scroll is as tall as its words.
@interface AeuiRichLabel : UITextView <UITextViewDelegate>
@property (strong) UIFont* baseFont;
@property (strong) UIColor* baseInk;
@end
@implementation AeuiRichLabel
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"   // iOS 17 has another, and calls this one
- (BOOL)textView:(UITextView*)tv shouldInteractWithURL:(NSURL*)url inRange:(NSRange)r
     interaction:(UITextItemInteraction)how {
    (void)tv; (void)r;
    if (how == UITextItemInteractionInvokeDefaultAction)
        aether_ui_richtext_follow(aether_ui_handle_for_widget((__bridge void*)self), url.resourceSpecifier.intValue);
    return NO;
}
#pragma clang diagnostic pop
@end

int aether_ui_richtext_create(int wrap_px) {
    AeuiRichLabel* l = [[AeuiRichLabel alloc] init];
    l.translatesAutoresizingMaskIntoConstraints = NO;
    l.editable = NO;
    l.selectable = YES;
    l.scrollEnabled = NO;
    l.backgroundColor = [UIColor clearColor];
    l.textContainerInset = UIEdgeInsetsZero;
    l.textContainer.lineFragmentPadding = 0;
    l.delegate = l;
    l.font = [UIFont systemFontOfSize:[UIFont labelFontSize]];   // an empty one has none to resize
    if (wrap_px > 0) [l.widthAnchor constraintEqualToConstant:(CGFloat)wrap_px].active = YES;
    return register_widget_typed((__bridge void*)l, AUI_TEXT);
}

void aether_ui_richtext_render_impl(int handle) {
    UIView* v = (__bridge UIView*)aether_ui_get_widget(handle);
    if (![v isKindOfClass:[AeuiRichLabel class]]) return;
    AeuiRichLabel* l = (AeuiRichLabel*)v;
    // What it was given before its first words, which then are its font.
    if (!l.baseFont) l.baseFont = l.font ?: [UIFont systemFontOfSize:[UIFont labelFontSize]];
    if (!l.baseInk) l.baseInk = l.textColor ?: [UIColor labelColor];
    NSMutableAttributedString* all = [[NSMutableAttributedString alloc] init];
    for (int i = 0; i < aether_ui_richtext_count(handle); i++) {
        int st = aether_ui_richtext_style(handle, i), rgb = aether_ui_richtext_rgb(handle, i);
        UIFont* f = l.baseFont;
        if (st & AETHER_UI_SPAN_MONO) f = [UIFont monospacedSystemFontOfSize:f.pointSize weight:UIFontWeightRegular];
        UIFontDescriptorSymbolicTraits tr = f.fontDescriptor.symbolicTraits;
        if (st & AETHER_UI_SPAN_BOLD) tr |= UIFontDescriptorTraitBold;
        if (st & AETHER_UI_SPAN_ITALIC) tr |= UIFontDescriptorTraitItalic;
        UIFontDescriptor* d = [f.fontDescriptor fontDescriptorWithSymbolicTraits:tr];
        if (d) f = [UIFont fontWithDescriptor:d size:0];
        NSMutableDictionary* at = [@{ NSFontAttributeName: f, NSForegroundColorAttributeName: l.baseInk } mutableCopy];
        if (rgb >= 0) at[NSForegroundColorAttributeName] = aeui_rgb_uicolor(rgb);
        if (st & AETHER_UI_SPAN_UNDER) at[NSUnderlineStyleAttributeName] = @(NSUnderlineStyleSingle);
        if (st & AETHER_UI_SPAN_STRUCK) at[NSStrikethroughStyleAttributeName] = @(NSUnderlineStyleSingle);
        if (aether_ui_richtext_link(handle, i)[0])
            at[NSLinkAttributeName] = [NSURL URLWithString:[NSString stringWithFormat:@"aeui-span:%d", i]];
        NSString* t = [NSString stringWithUTF8String:aether_ui_richtext_text(handle, i)];
        if (t) [all appendAttributedString:[[NSAttributedString alloc] initWithString:t attributes:at]];
    }
    l.attributedText = all;
    [l invalidateIntrinsicContentSize];
}

void aether_ui_text_set_anchor(int handle, int anchor) {
    UIView* v = (__bridge UIView*)aether_ui_get_widget(handle);
    if ([v isKindOfClass:[UIButton class]]) {
        ((UIButton*)v).contentHorizontalAlignment =
            anchor == 1 ? UIControlContentHorizontalAlignmentCenter
          : anchor == 2 ? UIControlContentHorizontalAlignmentTrailing
                        : UIControlContentHorizontalAlignmentLeading;
        return;
    }
    if (!v || ![v isKindOfClass:[UILabel class]]) return;
    NSTextAlignment a = anchor == 1 ? NSTextAlignmentCenter
                      : anchor == 2 ? NSTextAlignmentRight
                                    : NSTextAlignmentLeft;
    ((UILabel*)v).textAlignment = a;
    aeui_uilabel_redecorate((UILabel*)v);
}

// ---------------------------------------------------------------------------
// Button — UIButton (system). Closure fires on .TouchUpInside, no args.
// ---------------------------------------------------------------------------
static UIButton* make_button(const char* label) {
    UIButton* btn = [UIButton buttonWithType:UIButtonTypeSystem];
    btn.translatesAutoresizingMaskIntoConstraints = NO;
    [btn setTitle:[NSString stringWithUTF8String:label ? label : ""]
         forState:UIControlStateNormal];
    return btn;
}

static void wire_button(UIButton* btn, void* boxed_closure) {
    if (!boxed_closure) return;
    AeuiButtonTarget* t = [[AeuiButtonTarget alloc] init];
    t.closure = (AeClosure*)boxed_closure;
    [btn addTarget:t action:@selector(fire)
        forControlEvents:UIControlEventTouchUpInside];
    aeui_own_helper(btn, t);
}

int aether_ui_button_create(const char* label, void* boxed_closure) {
    UIButton* btn = make_button(label);
    wire_button(btn, boxed_closure);
    return register_widget_typed((__bridge void*)btn, AUI_BUTTON);
}

int aether_ui_button_create_plain(const char* label) {
    return register_widget_typed((__bridge void*)make_button(label), AUI_BUTTON);
}

void aether_ui_button_set_label(int handle, const char* label) {
    UIView* v = (__bridge UIView*)aether_ui_get_widget(handle);
    if (v && [v isKindOfClass:[UIButton class]])
        [(UIButton*)v setTitle:[NSString stringWithUTF8String:label ? label : ""]
                      forState:UIControlStateNormal];
}

void aether_ui_set_onclick_ctx(void* ctx, void* boxed_closure) {
    int handle = (int)(intptr_t)ctx;
    UIView* v = (__bridge UIView*)aether_ui_get_widget(handle);
    if (!v || !boxed_closure) return;
    if ([v isKindOfClass:[UIButton class]])
        wire_button((UIButton*)v, boxed_closure);
    // Non-button widgets get a tap gesture in a later pass (aether_ui_on_click).
}

// ---------------------------------------------------------------------------
// Text fields — UITextField, closure fires the changed text on EditingChanged.
// ---------------------------------------------------------------------------
static UITextField* make_field(const char* placeholder, void* boxed_closure,
                               BOOL secure) {
    UITextField* f = [[UITextField alloc] init];
    f.translatesAutoresizingMaskIntoConstraints = NO;
    f.borderStyle = UITextBorderStyleRoundedRect;
    f.secureTextEntry = secure;
    if (placeholder && *placeholder)
        f.placeholder = [NSString stringWithUTF8String:placeholder];
    if (boxed_closure) {
        AeuiFieldTarget* t = [[AeuiFieldTarget alloc] init];
        t.closure = (AeClosure*)boxed_closure;
        [f addTarget:t action:@selector(changed:)
            forControlEvents:UIControlEventEditingChanged];
        aeui_own_helper(f, t);
    }
    return f;
}

void aether_ui_textfield_on_submit_impl(int handle, void* boxed_closure) {
    int t = get_widget_type(handle);
    if (!boxed_closure || (t != AUI_TEXTFIELD && t != AUI_SECUREFIELD)) return;
    UIView* v = (__bridge UIView*)aether_ui_get_widget(handle);
    if (!v || ![v isKindOfClass:[UITextField class]]) return;
    AeuiFieldTarget* ft = [[AeuiFieldTarget alloc] init];
    ft.closure = (AeClosure*)boxed_closure;
    // EditingDidEndOnExit is Return (and dismisses the keyboard, as a
    // phone's Return should).
    [(UITextField*)v addTarget:ft action:@selector(submitted:)
              forControlEvents:UIControlEventEditingDidEndOnExit];
    aeui_own_helper(v, ft);
}

int aether_ui_textfield_create(const char* placeholder, void* boxed_closure) {
    return register_widget_typed(
        (__bridge void*)make_field(placeholder, boxed_closure, NO), AUI_TEXTFIELD);
}

int aether_ui_securefield_create(const char* placeholder, void* boxed_closure) {
    return register_widget_typed(
        (__bridge void*)make_field(placeholder, boxed_closure, YES), AUI_SECUREFIELD);
}

// Selection in UTF-16 units, as UITextInput positions.
void aether_ui_textfield_select_impl(int handle, int start, int end) {
    UIView* v = (__bridge UIView*)aether_ui_get_widget(handle);
    if (![v isKindOfClass:[UITextField class]]) return;
    UITextField* f = (UITextField*)v;
    int n = (int)f.text.length;
    if (start < 0 || start > n) start = n;
    if (end < 0 || end > n) end = n;
    if (end < start) { int t = start; start = end; end = t; }
    UITextPosition* b = f.beginningOfDocument;
    UITextPosition* p1 = [f positionFromPosition:b offset:start];
    UITextPosition* p2 = [f positionFromPosition:b offset:end];
    if (p1 && p2) f.selectedTextRange = [f textRangeFromPosition:p1 toPosition:p2];
}

int aether_ui_textfield_selection_impl(int handle, int* start, int* end) {
    UIView* v = (__bridge UIView*)aether_ui_get_widget(handle);
    if (![v isKindOfClass:[UITextField class]]) return 0;
    UITextField* f = (UITextField*)v;
    UITextRange* r = f.selectedTextRange;
    if (!r) return 0;
    *start = (int)[f offsetFromPosition:f.beginningOfDocument toPosition:r.start];
    *end = (int)[f offsetFromPosition:f.beginningOfDocument toPosition:r.end];
    return 1;
}

// In place of the selection, or at the caret (the end when there is none);
// a programmatic replace sends no editing-changed, so it is sent here, as a
// keystroke's would be.
void aether_ui_textfield_insert_impl(int handle, const char* text) {
    UIView* v = (__bridge UIView*)aether_ui_get_widget(handle);
    if (![v isKindOfClass:[UITextField class]] || !text) return;
    UITextField* f = (UITextField*)v;
    UITextRange* r = f.selectedTextRange;
    if (!r) r = [f textRangeFromPosition:f.endOfDocument toPosition:f.endOfDocument];
    [f replaceRange:r withText:[NSString stringWithUTF8String:text] ?: @""];
    [f sendActionsForControlEvents:UIControlEventEditingChanged];
}

void aether_ui_textfield_set_text(int handle, const char* text) {
    UIView* v = (__bridge UIView*)aether_ui_get_widget(handle);
    if (v && [v isKindOfClass:[UITextField class]])
        ((UITextField*)v).text = [NSString stringWithUTF8String:text ? text : ""];
}

/* Returns a buffer the CALLER owns, matching its textarea sibling and every
 * other string-returning entry point here (see the @heap externs in
 * ui/module.ae). Three backends used to hand back a borrowed pointer while
 * win32 handed back an allocation, so the same ABI call leaked on one platform
 * and, on macOS, returned an autoreleased buffer valid only until the pool
 * drained. */
const char* aether_ui_textfield_get_text(int handle) {
    UIView* v = (__bridge UIView*)aether_ui_get_widget(handle);
    if (v && [v isKindOfClass:[UITextField class]]) {
        UITextField* f = (UITextField*)v;
        const char* u = f.text ? f.text.UTF8String : "";
        return strdup(u ? u : "");
    }
    return strdup("");
}

// ---------------------------------------------------------------------------
// Toggle — UISwitch. Closure fires 0/1 as intptr_t. (UISwitch carries no
// title; a labelled row is composed at the DSL level, as on iOS generally.)
// The label is still the switch's name: it is its accessibilityLabel, what
// VoiceOver says for it, as the other backends' toggles are named by theirs.
// ---------------------------------------------------------------------------
int aether_ui_toggle_create(const char* label, void* boxed_closure) {
    UISwitch* sw = [[UISwitch alloc] init];
    sw.translatesAutoresizingMaskIntoConstraints = NO;
    if (label && *label) sw.accessibilityLabel = [NSString stringWithUTF8String:label];
    if (boxed_closure) {
        AeuiToggleTarget* t = [[AeuiToggleTarget alloc] init];
        t.closure = (AeClosure*)boxed_closure;
        [sw addTarget:t action:@selector(changed:)
            forControlEvents:UIControlEventValueChanged];
        aeui_own_helper(sw, t);
    }
    int h = register_widget_typed((__bridge void*)sw, AUI_TOGGLE);
    // A UISwitch carries no label of its own, so the label is what a screen reader
    // calls it (and the driver reports as its accessible name), as the other
    // backends' toggles are named by theirs.
    if (label && label[0]) aether_ui_a11y_set_label_impl(h, label);
    return h;
}

void aether_ui_toggle_set_active(int handle, int active) {
    UIView* v = (__bridge UIView*)aether_ui_get_widget(handle);
    if (v && [v isKindOfClass:[UISwitch class]])
        [(UISwitch*)v setOn:(active != 0)];
}

int aether_ui_toggle_get_active(int handle) {
    UIView* v = (__bridge UIView*)aether_ui_get_widget(handle);
    if (v && [v isKindOfClass:[UISwitch class]]) return ((UISwitch*)v).isOn ? 1 : 0;
    return 0;
}

// ---------------------------------------------------------------------------
// A vertical slider: UIKit has none, so a UISlider turned a quarter turn
// clockwise (its minimum end at the top, as a scrollbar's) inside a box that
// takes the size the layout gives. Auto Layout sizes a view by its unrotated
// bounds, so the slider's bounds are the box's turned on their side and set
// by hand in layoutSubviews; the box is what is registered.
@interface AeuiVSliderBox : UIView
@property (nonatomic, strong) UISlider* slider;
@end
@implementation AeuiVSliderBox
- (CGSize)intrinsicContentSize { return CGSizeMake(34, UIViewNoIntrinsicMetric); }
- (void)layoutSubviews {
    [super layoutSubviews];
    CGSize b = self.bounds.size;
    self.slider.transform = CGAffineTransformIdentity;
    self.slider.bounds = CGRectMake(0, 0, b.height, b.width);
    self.slider.center = CGPointMake(b.width / 2.0, b.height / 2.0);
    self.slider.transform = CGAffineTransformMakeRotation(M_PI_2);
}
@end

// The UISlider of a slider widget: the view itself, or a vertical box's.
static UISlider* aeui_slider_in(UIView* v) {
    if ([v isKindOfClass:[UISlider class]]) return (UISlider*)v;
    if ([v isKindOfClass:[AeuiVSliderBox class]]) return ((AeuiVSliderBox*)v).slider;
    return nil;
}

// Slider — UISlider. Closure fires the value as a double on change.
// ---------------------------------------------------------------------------
static UISlider* make_uislider(double min_val, double max_val, double initial,
                               void* boxed_closure) {
    UISlider* s = [[UISlider alloc] init];
    s.translatesAutoresizingMaskIntoConstraints = NO;
    s.minimumValue = (float)min_val;
    s.maximumValue = (float)max_val;
    s.value = (float)initial;
    if (boxed_closure) {
        AeuiSliderTarget* t = [[AeuiSliderTarget alloc] init];
        t.closure = (AeClosure*)boxed_closure;
        [s addTarget:t action:@selector(changed:)
            forControlEvents:UIControlEventValueChanged];
        aeui_own_helper(s, t);
    }
    return s;
}

int aether_ui_slider_create(double min_val, double max_val, double initial,
                            void* boxed_closure) {
    return register_widget_typed(
        (__bridge void*)make_uislider(min_val, max_val, initial, boxed_closure), AUI_SLIDER);
}

int aether_ui_vslider_create(double min_val, double max_val, double initial,
                             void* boxed_closure) {
    UISlider* s = make_uislider(min_val, max_val, initial, boxed_closure);
    AeuiVSliderBox* box = [[AeuiVSliderBox alloc] init];
    box.translatesAutoresizingMaskIntoConstraints = NO;
    s.translatesAutoresizingMaskIntoConstraints = YES;
    box.slider = s;
    [box addSubview:s];
    [box setContentHuggingPriority:UILayoutPriorityRequired forAxis:UILayoutConstraintAxisHorizontal];
    return register_widget_typed((__bridge void*)box, AUI_SLIDER);
}

// Scrollbar -- a windowing slider. UIKit has no scrollbar control of its
// own (a UIScrollView's indicator cannot be held or dragged by itself), so
// this one is drawn: a track and a thumb the window's share of it, the
// thumb dragged, the track tapped to page, VoiceOver's adjust to step. The
// state and its rules are shared (aether_ui_scrollbar.h).
#include "aether_ui_scrollbar.h"

@interface AeuiScrollbarView : UIView
@property (assign) int aeuiHandle;
@property (assign) BOOL vertical;
@property (strong) UIView* thumb;
@property (assign) double dragStartValue;
@end

static const CGFloat AEUI_SB_THICK = 14;

@implementation AeuiScrollbarView
- (instancetype)initVertical:(BOOL)vertical {
    self = [super initWithFrame:CGRectZero];
    if (!self) return nil;
    _vertical = vertical;
    self.translatesAutoresizingMaskIntoConstraints = NO;
    self.backgroundColor = [UIColor tertiarySystemFillColor];
    self.layer.cornerRadius = AEUI_SB_THICK / 2;
    _thumb = [[UIView alloc] initWithFrame:CGRectZero];
    _thumb.backgroundColor = [UIColor secondaryLabelColor];
    _thumb.layer.cornerRadius = (AEUI_SB_THICK - 4) / 2;
    _thumb.userInteractionEnabled = NO;
    [self addSubview:_thumb];
    [self addGestureRecognizer:[[UIPanGestureRecognizer alloc]
        initWithTarget:self action:@selector(aeuiPan:)]];
    [self addGestureRecognizer:[[UITapGestureRecognizer alloc]
        initWithTarget:self action:@selector(aeuiTap:)]];
    self.isAccessibilityElement = YES;
    self.accessibilityTraits = UIAccessibilityTraitAdjustable;
    [self setContentHuggingPriority:UILayoutPriorityRequired
                            forAxis:vertical ? UILayoutConstraintAxisHorizontal : UILayoutConstraintAxisVertical];
    // Nor is it squeezed thinner when the screen is too short for what the
    // page holds: at the default resistance it was the first thing to give, so
    // on a phone a datagrid's horizontal scrollbar went to 0 points, and
    // datagrid_fit_height, reading that, made the grid 314 high for 300.
    [self setContentCompressionResistancePriority:UILayoutPriorityRequired
                                          forAxis:vertical ? UILayoutConstraintAxisHorizontal : UILayoutConstraintAxisVertical];
    // Along its run it takes what its row (column) has: below the stack's
    // slack (AEUI_SLACK_HUG), which is how a UIKit stack here expands.
    [self setContentHuggingPriority:1
                            forAxis:vertical ? UILayoutConstraintAxisVertical : UILayoutConstraintAxisHorizontal];
    return self;
}
- (CGSize)intrinsicContentSize {
    return _vertical ? CGSizeMake(AEUI_SB_THICK, UIViewNoIntrinsicMetric)
                     : CGSizeMake(UIViewNoIntrinsicMetric, AEUI_SB_THICK);
}
- (CGFloat)aeuiLength { return _vertical ? self.bounds.size.height : self.bounds.size.width; }
- (CGFloat)aeuiThumbLength:(AeuiScrollbar*)s {
    CGFloat len = [self aeuiLength] - 4;
    CGFloat t = (CGFloat)(aeui_sb_proportion(s) * len);
    return t < AEUI_SB_THICK ? (len < AEUI_SB_THICK ? len : AEUI_SB_THICK) : t;
}
- (void)layoutSubviews {
    [super layoutSubviews];
    AeuiScrollbar* s = aeui_sb_get(_aeuiHandle);
    if (!s) return;
    CGFloat len = [self aeuiLength] - 4, t = [self aeuiThumbLength:s];
    CGFloat at = 2 + (CGFloat)(aeui_sb_fraction(s) * (len - t));
    _thumb.frame = _vertical ? CGRectMake(2, at, AEUI_SB_THICK - 4, t)
                             : CGRectMake(at, 2, t, AEUI_SB_THICK - 4);
    _thumb.hidden = aeui_sb_proportion(s) >= 1.0;
    self.accessibilityValue = [NSString stringWithFormat:@"%.0f%%", aeui_sb_fraction(s) * 100];
}
- (void)aeuiPan:(UIPanGestureRecognizer*)g {
    AeuiScrollbar* s = aeui_sb_get(_aeuiHandle);
    if (!s) return;
    if (g.state == UIGestureRecognizerStateBegan) _dragStartValue = s->value;
    CGPoint d = [g translationInView:self];
    CGFloat room = [self aeuiLength] - 4 - [self aeuiThumbLength:s];
    if (room <= 0) return;
    double moved = (_vertical ? d.y : d.x) / room * (aeui_sb_top(s) - s->min);
    aether_ui_scrollbar_user_set(_aeuiHandle, _dragStartValue + moved);
}
- (void)aeuiTap:(UITapGestureRecognizer*)g {
    AeuiScrollbar* s = aeui_sb_get(_aeuiHandle);
    if (!s) return;
    CGPoint p = [g locationInView:self];
    CGFloat at = _vertical ? p.y : p.x;
    CGFloat start = _vertical ? _thumb.frame.origin.y : _thumb.frame.origin.x;
    double ps = aeui_sb_page_step(s);
    aether_ui_scrollbar_user_set(_aeuiHandle, s->value + (at < start ? -ps : ps));
}
- (void)accessibilityIncrement {
    AeuiScrollbar* s = aeui_sb_get(_aeuiHandle);
    if (s) aether_ui_scrollbar_user_set(_aeuiHandle, s->value + aeui_sb_page_step(s));
}
- (void)accessibilityDecrement {
    AeuiScrollbar* s = aeui_sb_get(_aeuiHandle);
    if (s) aether_ui_scrollbar_user_set(_aeuiHandle, s->value - aeui_sb_page_step(s));
}
@end

static void aeui_sb_render(AeuiScrollbar* s) {
    UIView* v = (__bridge UIView*)aether_ui_get_widget(s->handle);
    if (![v isKindOfClass:[AeuiScrollbarView class]]) return;
    [v setNeedsLayout];
}

int aether_ui_scrollbar_create(int vertical, double min, double max, double page,
                               double value, void* boxed_closure) {
    AeuiScrollbar* s = aeui_sb_new(vertical, min, max, page, value, boxed_closure);
    if (!s) return 0;
    AeuiScrollbarView* v = [[AeuiScrollbarView alloc] initVertical:vertical != 0];
    int h = register_widget_typed((__bridge void*)v, AUI_SCROLLBAR);
    s->handle = h;
    v.aeuiHandle = h;
    aeui_sb_render(s);
    return h;
}

// Number field (toolkit-envy T5) -- a UITextField with a UIStepper beside
// it, in a view that is the registered widget. The rules are shared
// (aether_ui_numberfield.h): the field's end of editing (Return, or the focus
// leaving) commits, and the stepper is an arrow.
#include "aether_ui_numberfield.h"

static int aeui_nf_rendering = 0;

@interface AeuiNumberFieldView : UIView
@property (assign) int aeuiHandle;
@property (strong) UITextField* field;
@property (strong) UIStepper* stepper;
@end

@implementation AeuiNumberFieldView
- (void)aeuiEnded:(id)sender {
    (void)sender;
    if (!aeui_nf_rendering) aether_ui_numberfield_commit(self.aeuiHandle);
}
// The stepper sits at 0 between taps; which way it moved is the arrow.
- (void)aeuiStepped:(id)sender {
    (void)sender;
    int dir = self.stepper.value > 0 ? 1 : -1;
    self.stepper.value = 0;
    aether_ui_numberfield_step(self.aeuiHandle, dir);
}
@end

static AeuiNumberFieldView* aeui_nf_view(AeuiNumberField* s) {
    UIView* v = (__bridge UIView*)aether_ui_get_widget(s->handle);
    return [v isKindOfClass:[AeuiNumberFieldView class]] ? (AeuiNumberFieldView*)v : nil;
}

static void aeui_nf_write(AeuiNumberField* s, const char* text) {
    AeuiNumberFieldView* v = aeui_nf_view(s);
    if (!v) return;
    aeui_nf_rendering = 1;
    v.field.text = [NSString stringWithUTF8String:text] ?: @"";
    aeui_nf_rendering = 0;
}

static void aeui_nf_render(AeuiNumberField* s) {
    char buf[64];
    aeui_nf_format(s, s->value, buf, (int)sizeof(buf));
    aeui_nf_write(s, buf);
}

static void aeui_nf_read(AeuiNumberField* s, char* buf, int n) {
    AeuiNumberFieldView* v = aeui_nf_view(s);
    if (!v) return;
    snprintf(buf, (size_t)n, "%s", v.field.text ? v.field.text.UTF8String : "");
}

int aether_ui_numberfield_create(double min, double max, double step, double value,
                                 void* boxed_closure) {
    AeuiNumberField* s = aeui_nf_new(min, max, step, value, boxed_closure);
    if (!s) return 0;
    AeuiNumberFieldView* box = [[AeuiNumberFieldView alloc] initWithFrame:CGRectZero];
    box.translatesAutoresizingMaskIntoConstraints = NO;
    UITextField* f = [[UITextField alloc] initWithFrame:CGRectZero];
    f.translatesAutoresizingMaskIntoConstraints = NO;
    f.borderStyle = UITextBorderStyleRoundedRect;
    f.textAlignment = NSTextAlignmentRight;
    f.keyboardType = UIKeyboardTypeNumbersAndPunctuation;   // has Return and a minus
    f.returnKeyType = UIReturnKeyDone;
    [f addTarget:box action:@selector(aeuiEnded:) forControlEvents:UIControlEventEditingDidEnd];
    [f addTarget:box action:@selector(aeuiEnded:) forControlEvents:UIControlEventEditingDidEndOnExit];
    UIStepper* st = [[UIStepper alloc] initWithFrame:CGRectZero];
    st.translatesAutoresizingMaskIntoConstraints = NO;
    st.minimumValue = -1;
    st.maximumValue = 1;
    st.stepValue = 1;
    st.value = 0;
    st.wraps = NO;
    [st addTarget:box action:@selector(aeuiStepped:) forControlEvents:UIControlEventValueChanged];
    [box addSubview:f];
    [box addSubview:st];
    box.field = f;
    box.stepper = st;
    [NSLayoutConstraint activateConstraints:@[
        [f.leadingAnchor constraintEqualToAnchor:box.leadingAnchor],
        [f.centerYAnchor constraintEqualToAnchor:box.centerYAnchor],
        [f.widthAnchor constraintGreaterThanOrEqualToConstant:64],
        [st.leadingAnchor constraintEqualToAnchor:f.trailingAnchor constant:8],
        [st.trailingAnchor constraintEqualToAnchor:box.trailingAnchor],
        [st.centerYAnchor constraintEqualToAnchor:box.centerYAnchor],
        [box.heightAnchor constraintGreaterThanOrEqualToAnchor:f.heightAnchor],
        [box.heightAnchor constraintGreaterThanOrEqualToAnchor:st.heightAnchor],
    ]];
    int h = register_widget_typed((__bridge void*)box, AUI_NUMBERFIELD);
    s->handle = h;
    box.aeuiHandle = h;
    aeui_nf_render(s);
    return h;
}

void aether_ui_slider_set_value(int handle, double value) {
    UIView* v = (__bridge UIView*)aether_ui_get_widget(handle);
    UISlider* sl = v ? aeui_slider_in(v) : nil;
    if (sl) sl.value = (float)value;
}

double aether_ui_slider_get_value(int handle) {
    UIView* v = (__bridge UIView*)aether_ui_get_widget(handle);
    UISlider* sl = v ? aeui_slider_in(v) : nil;
    if (sl) return (double)sl.value;
    return 0.0;
}

// ===========================================================================
// Pass 2 — static content, basic controls, visibility and accessibility.
// Ported out of the stub block below into real UIKit implementations, mirroring
// the corresponding AppKit sections of aether_ui_macos.m.
// ===========================================================================

// --- Widget visibility / enablement -----------------------------------------
void aether_ui_widget_set_hidden(int handle, int hidden) {
    UIView* v = (__bridge UIView*)aether_ui_get_widget(handle);
    if (v) v.hidden = (hidden != 0);
}

void aether_ui_set_enabled(int handle, int enabled) {
    UIView* v = (__bridge UIView*)aether_ui_get_widget(handle);
    if (!v) return;
    BOOL on = (enabled != 0);
    if ([v isKindOfClass:[UIControl class]]) ((UIControl*)v).enabled = on;
    v.userInteractionEnabled = on;
    v.alpha = on ? 1.0 : 0.4;   // the AppKit backend dims a disabled control too
}

void aether_ui_set_enabled_ctx(void* ctx, int enabled) {
    aether_ui_set_enabled((int)(intptr_t)ctx, enabled);
}

// --- Text getters / truncation ----------------------------------------------
int aether_ui_text_get_wrap(int handle) {
    UIView* v = (__bridge UIView*)aether_ui_get_widget(handle);
    if (v && [v isKindOfClass:[UILabel class]])
        return ((UILabel*)v).numberOfLines != 1 ? 1 : 0;
    return 0;
}

// Wrapping onto at most `lines` lines: UILabel wraps by word and cuts the
// last line as its lineBreakMode says (the tail, for a grid cell).
void aether_ui_text_set_lines(int handle, int lines) {
    UIView* v = (__bridge UIView*)aether_ui_get_widget(handle);
    if (![v isKindOfClass:[UILabel class]]) return;
    ((UILabel*)v).numberOfLines = lines <= 1 ? 1 : lines;
    [v setNeedsLayout];
}

int aether_ui_text_get_anchor(int handle) {
    UIView* v = (__bridge UIView*)aether_ui_get_widget(handle);
    if ([v isKindOfClass:[UIButton class]]) {
        UIControlContentHorizontalAlignment b = ((UIButton*)v).contentHorizontalAlignment;
        return b == UIControlContentHorizontalAlignmentLeading ? 0
             : b == UIControlContentHorizontalAlignmentTrailing ? 2 : 1;
    }
    if (!v || ![v isKindOfClass:[UILabel class]]) return 0;
    switch (((UILabel*)v).textAlignment) {
        case NSTextAlignmentCenter: return 1;
        case NSTextAlignmentRight:  return 2;
        default:                    return 0;
    }
}

void aether_ui_text_set_truncate(int handle, int mode) {
    UIView* v = (__bridge UIView*)aether_ui_get_widget(handle);
    if (!v || ![v isKindOfClass:[UILabel class]]) return;
    UILabel* l = (UILabel*)v;
    NSLineBreakMode lb;
    if (mode == 1)      lb = NSLineBreakByTruncatingHead;
    else if (mode == 2) lb = NSLineBreakByTruncatingMiddle;
    else if (mode == 3) lb = NSLineBreakByTruncatingTail;
    else lb = (l.numberOfLines == 0) ? NSLineBreakByWordWrapping
                                     : NSLineBreakByClipping;
    l.lineBreakMode = lb;
    if (mode != 0 && l.numberOfLines != 0) l.numberOfLines = 1;
    aeui_uilabel_redecorate(l);
}

int aether_ui_text_get_truncate(int handle) {
    UIView* v = (__bridge UIView*)aether_ui_get_widget(handle);
    if (!v || ![v isKindOfClass:[UILabel class]]) return 0;
    switch (((UILabel*)v).lineBreakMode) {
        case NSLineBreakByTruncatingHead:   return 1;
        case NSLineBreakByTruncatingMiddle: return 2;
        case NSLineBreakByTruncatingTail:   return 3;
        default:                            return 0;
    }
}

const char* aether_ui_placeholder_impl(int handle) {
    UIView* v = (__bridge UIView*)aether_ui_get_widget(handle);
    if (v && [v isKindOfClass:[UITextField class]]) {
        NSString* p = ((UITextField*)v).placeholder;
        if (p) return p.UTF8String;
    }
    return "";
}

// --- Accessibility — stored per-view + mapped onto UIAccessibility ----------
static const char kA11yRole;
static const char kA11yName;
static const char kA11yDesc;

static void a11y_store(UIView* v, const void* key, const char* s) {
    objc_setAssociatedObject(v, key,
        s ? [NSString stringWithUTF8String:s] : nil,
        OBJC_ASSOCIATION_RETAIN_NONATOMIC);
}
static void a11y_copy(char* dst, int sz, NSString* s) {
    if (sz <= 0) return;
    const char* c = s ? s.UTF8String : "";
    if (!c) c = "";
    strncpy(dst, c, (size_t)sz - 1);
    dst[sz - 1] = '\0';
}

void aether_ui_a11y_set_role_impl(int handle, const char* role) {
    UIView* v = (__bridge UIView*)aether_ui_get_widget(handle);
    if (v) a11y_store(v, &kA11yRole, role);
}

// UIKit takes a role at any time: nothing beyond what a11y_role does.
void aether_ui_a11y_next_role_impl(const char* role) { (void)role; }

// ── A grid's structure for VoiceOver ────────────────────────────────────
// UIKit reads a table through UIAccessibilityContainerDataTable on the
// container (accessibilityContainerType = DataTable) and
// UIAccessibilityContainerDataTableCell on its cells. Both are answered from
// the grid side-store by a category on UIView: UIKit asks a view only when
// its container type says it is a data table, so every other view is
// untouched.
static UIView* aeui_ga_find(UIView* in, int kind, NSInteger row, NSInteger col) {
    for (UIView* sv in in.subviews) {
        int h = aether_ui_handle_for_widget((__bridge void*)sv);
        AeuiGridA11y* e = aeui_ga_at(h, 0);
        if (e && e->set && e->kind == kind && (row < 0 || e->row == row) && e->col == col)
            return sv;
        UIView* deeper = aeui_ga_find(sv, kind, row, col);
        if (deeper) return deeper;
    }
    return nil;
}

@interface UIView (AeuiGridA11y) <UIAccessibilityContainerDataTable, UIAccessibilityContainerDataTableCell>
@end
@implementation UIView (AeuiGridA11y)
- (AeuiGridA11y*)aeui_ga {
    AeuiGridA11y* e = aeui_ga_at(aether_ui_handle_for_widget((__bridge void*)self), 0);
    return (e && e->set) ? e : NULL;
}
- (NSUInteger)accessibilityRowCount {
    AeuiGridA11y* e = [self aeui_ga];
    return (e && e->kind == 0) ? (NSUInteger)e->rows : 0;
}
- (NSUInteger)accessibilityColumnCount {
    AeuiGridA11y* e = [self aeui_ga];
    return (e && e->kind == 0) ? (NSUInteger)e->cols : 0;
}
- (id<UIAccessibilityContainerDataTableCell>)accessibilityDataTableCellElementForRow:(NSUInteger)row
                                                                                column:(NSUInteger)column {
    if (row == 0) return (id<UIAccessibilityContainerDataTableCell>)aeui_ga_find(self, 3, -1, (NSInteger)column);
    return (id<UIAccessibilityContainerDataTableCell>)aeui_ga_find(self, 2, (NSInteger)row, (NSInteger)column);
}
- (NSArray<id<UIAccessibilityContainerDataTableCell>>*)accessibilityHeaderElementsForColumn:(NSUInteger)column {
    UIView* h = aeui_ga_find(self, 3, -1, (NSInteger)column);
    return h ? @[(id<UIAccessibilityContainerDataTableCell>)h] : @[];
}
- (NSRange)accessibilityRowRange {
    AeuiGridA11y* e = [self aeui_ga];
    return (e && e->kind >= 2) ? NSMakeRange((NSUInteger)e->row, 1) : NSMakeRange(NSNotFound, 0);
}
- (NSRange)accessibilityColumnRange {
    AeuiGridA11y* e = [self aeui_ga];
    return (e && e->kind >= 2) ? NSMakeRange((NSUInteger)e->col, 1) : NSMakeRange(NSNotFound, 0);
}
@end

// Driver readback through the data-table protocol VoiceOver uses: the
// grid's counts only if it really is a DataTable container, a cell's ranges
// from its UIAccessibilityContainerDataTableCell methods, and its header
// from the grid's accessibilityHeaderElementsForColumn:.
int aether_ui_a11y_grid_get_impl(int handle, int* kind, int* row, int* col,
                                 int* rows, int* cols, int* header) {
    if (!aeui_ga_get(handle, kind, row, col, rows, cols, header)) return 0;
    UIView* v = (__bridge UIView*)aether_ui_get_widget(handle);
    if (!v) return 0;
    if (*kind == 0) {
        int table = v.accessibilityContainerType == UIAccessibilityContainerTypeDataTable;
        *rows = table ? (int)[v accessibilityRowCount] : -1;
        *cols = table ? (int)[v accessibilityColumnCount] : -1;
    } else if (*kind >= 2) {
        NSRange rr = [v accessibilityRowRange], cr = [v accessibilityColumnRange];
        *row = rr.location == NSNotFound ? -1 : (int)rr.location;
        *col = cr.location == NSNotFound ? -1 : (int)cr.location;
        if (*kind == 2) {
            *header = 0;
            for (UIView* a = v.superview; a; a = a.superview) {
                if (a.accessibilityContainerType == UIAccessibilityContainerTypeDataTable) {
                    NSArray* hs = [a accessibilityHeaderElementsForColumn:(NSUInteger)*col];
                    UIView* hv = hs.count ? (UIView*)hs[0] : nil;
                    *header = hv ? aether_ui_handle_for_widget((__bridge void*)hv) : 0;
                    break;
                }
            }
        }
    }
    return 1;
}

void aether_ui_a11y_grid_impl(int handle, int kind, int row, int col,
                              int rows, int cols, int header) {
    UIView* v = (__bridge UIView*)aether_ui_get_widget(handle);
    if (!v) return;
    if (!aeui_ga_store(handle, kind, row, col, rows, cols, header)) return;
    static const char* roles[] = { "grid", "row", "gridcell", "columnheader" };
    if (kind >= 0 && kind <= 3) a11y_store(v, &kA11yRole, roles[kind]);
    if (kind == 0) {
        v.isAccessibilityElement = NO;   // a container: its cells are the elements
        v.accessibilityContainerType = UIAccessibilityContainerTypeDataTable;
    } else if (kind >= 2) {
        v.isAccessibilityElement = YES;
        if (kind == 3) v.accessibilityTraits |= UIAccessibilityTraitHeader;
    }
}

void aether_ui_a11y_set_label_impl(int handle, const char* name) {
    UIView* v = (__bridge UIView*)aether_ui_get_widget(handle);
    if (!v) return;
    a11y_store(v, &kA11yName, name);
    v.isAccessibilityElement = YES;
    v.accessibilityLabel = name ? [NSString stringWithUTF8String:name] : nil;
}

void aether_ui_a11y_set_description_impl(int handle, const char* desc) {
    UIView* v = (__bridge UIView*)aether_ui_get_widget(handle);
    if (!v) return;
    a11y_store(v, &kA11yDesc, desc);
    v.accessibilityHint = desc ? [NSString stringWithUTF8String:desc] : nil;
}

// Not yet: what is drawn on a canvas is not given to UIAccessibility here.
int aether_ui_canvas_semantics_impl(int canvas_id) { (void)canvas_id; return 0; }

void aether_ui_a11y_announce_impl(int handle, const char* text) {
    UIView* v = (__bridge UIView*)aether_ui_get_widget(handle);
    if (!v || !text) return;
    NSString* s = [NSString stringWithUTF8String:text];
    if (!s) return;
    UIAccessibilityPostNotification(UIAccessibilityAnnouncementNotification, s);
    aeui_an_store(handle, text);
}

int aether_ui_a11y_announced_get_impl(int handle, char* buf, int bufsz) {
    return aeui_an_get(handle, buf, bufsz);
}

void aether_ui_a11y_get_impl(int handle, char* role, int rolesz,
                             char* name, int namesz, char* desc, int descsz) {
    UIView* v = (__bridge UIView*)aether_ui_get_widget(handle);
    a11y_copy(role, rolesz, v ? objc_getAssociatedObject(v, &kA11yRole) : nil);
    a11y_copy(name, namesz, v ? objc_getAssociatedObject(v, &kA11yName) : nil);
    a11y_copy(desc, descsz, v ? objc_getAssociatedObject(v, &kA11yDesc) : nil);
    // Nothing set: what UIKit gives a button by itself, as the other
    // backends report (its role, and its title for its name), read on the
    // main thread, where UIKit's views live.
    if (v && get_widget_type(handle) == AUI_BUTTON && [v isKindOfClass:[UIButton class]]) {
        if (role && rolesz && !role[0]) snprintf(role, (size_t)rolesz, "%s", "button");
        if (name && namesz && !name[0]) {
            __block NSString* t = nil;
            void (^read)(void) = ^{ t = [(UIButton*)v currentTitle]; };
            if ([NSThread isMainThread]) read(); else dispatch_sync(dispatch_get_main_queue(), read);
            a11y_copy(name, namesz, t);
        }
    }
    // A toggle's is its label, which it was created with.
    if (v && get_widget_type(handle) == AUI_TOGGLE && [v isKindOfClass:[UISwitch class]] &&
        name && namesz && !name[0]) {
        __block NSString* t = nil;
        void (^read)(void) = ^{ t = v.accessibilityLabel; };
        if ([NSThread isMainThread]) read(); else dispatch_sync(dispatch_get_main_queue(), read);
        a11y_copy(name, namesz, t);
    }
}

// --- Image — UIImageView ----------------------------------------------------
static const char kImgTint;

static UIViewContentMode image_mode_for(int mode) {
    switch (mode) {
        case 1:  return UIViewContentModeScaleAspectFit;  // proportional up/down
        case 3:  return UIViewContentModeScaleToFill;     // axes independently
        default: return UIViewContentModeCenter;          // none
    }
}

static int image_register(UIImage* img) {
    UIImageView* iv = [[UIImageView alloc] initWithImage:img];
    iv.translatesAutoresizingMaskIntoConstraints = NO;
    iv.contentMode = UIViewContentModeCenter;
    iv.clipsToBounds = YES;
    return register_widget_typed((__bridge void*)iv, AUI_IMAGE);
}

int aether_ui_image_create(const char* filepath) {
    UIImage* img = (filepath && *filepath)
        ? [UIImage imageWithContentsOfFile:[NSString stringWithUTF8String:filepath]]
        : nil;
    return image_register(img);
}

int aether_ui_image_copy_impl(int dst, int src) {
    UIView* d = (__bridge UIView*)aether_ui_get_widget(dst);
    UIView* s = (__bridge UIView*)aether_ui_get_widget(src);
    if (![d isKindOfClass:[UIImageView class]] || ![s isKindOfClass:[UIImageView class]]) return 0;
    UIImage* img = ((UIImageView*)s).image;
    if (!img) return 0;
    ((UIImageView*)d).image = img;
    return 1;
}

int aether_ui_image_from_bytes(const char* data, int length) {
    UIImage* img = nil;
    if (data && length > 0) {
        NSData* d = [NSData dataWithBytes:data length:(NSUInteger)length];
        img = [UIImage imageWithData:d];
    }
    return image_register(img);
}

// The same decoders to pixels (aether_ui_backend.h): UIImage's CGImage drawn
// into a premultiplied-RGBA bitmap context, then unpremultiplied.
unsigned char* aether_ui_image_decode_rgba_impl(const unsigned char* data, int length,
                                                int* out_w, int* out_h) {
    if (out_w) *out_w = 0;
    if (out_h) *out_h = 0;
    if (!data || length <= 0) return NULL;
    // Its own pool: a ui.background worker lives on with no event loop to drain
    // one, and each picture decoded there stayed for good.
    @autoreleasepool {
    NSData* d = [NSData dataWithBytes:data length:(NSUInteger)length];
    UIImage* img = [UIImage imageWithData:d];
    CGImageRef cg = img ? img.CGImage : NULL;
    if (!cg) return NULL;
    size_t w = CGImageGetWidth(cg), h = CGImageGetHeight(cg);
    if (w == 0 || h == 0 || w * h > (size_t)(INT_MAX / 4)) return NULL;
    unsigned char* out = (unsigned char*)calloc(w * h, 4);
    if (!out) return NULL;
    CGColorSpaceRef cs = CGColorSpaceCreateDeviceRGB();
    CGContextRef ctx = CGBitmapContextCreate(out, w, h, 8, w * 4, cs,
        kCGImageAlphaPremultipliedLast | kCGBitmapByteOrder32Big);
    CGColorSpaceRelease(cs);
    if (!ctx) { free(out); return NULL; }
    CGContextDrawImage(ctx, CGRectMake(0, 0, (CGFloat)w, (CGFloat)h), cg);
    CGContextRelease(ctx);
    // A bitmap context's first row is the TOP of the image drawn into it
    // (the buffer is top-down, as every RGBA the canvas takes): no flip.
    aether_ui_rgba_unpremultiply(out, w * h);
    if (out_w) *out_w = (int)w;
    if (out_h) *out_h = (int)h;
    return out;
    }
}

void aether_ui_image_set_fill(int handle, int mode) {
    UIView* v = (__bridge UIView*)aether_ui_get_widget(handle);
    if (v && [v isKindOfClass:[UIImageView class]])
        ((UIImageView*)v).contentMode = image_mode_for(mode);
}

int aether_ui_image_get_fill(int handle) {
    UIView* v = (__bridge UIView*)aether_ui_get_widget(handle);
    if (!v || ![v isKindOfClass:[UIImageView class]]) return 0;
    switch (((UIImageView*)v).contentMode) {
        case UIViewContentModeScaleAspectFit: return 1;
        case UIViewContentModeScaleToFill:    return 3;
        default:                              return 2;
    }
}

static void aeui_own_size(UIView* v, int vertical, int px);
void aether_ui_image_set_size(int handle, int width, int height) {
    UIView* v = (__bridge UIView*)aether_ui_get_widget(handle);
    if (!v) return;
    // Moved, not added to, at each call: a grid sizes its pictures every redraw.
    if (width > 0)  aeui_own_size(v, 0, width);
    if (height > 0) aeui_own_size(v, 1, height);
}

void aether_ui_image_set_tint(int handle, int on, double r, double g, double b) {
    UIView* v = (__bridge UIView*)aether_ui_get_widget(handle);
    if (!v || ![v isKindOfClass:[UIImageView class]]) return;
    UIImageView* iv = (UIImageView*)v;
    objc_setAssociatedObject(iv, &kImgTint, @(on != 0),
                             OBJC_ASSOCIATION_RETAIN_NONATOMIC);
    if (on) {
        iv.image = [iv.image imageWithRenderingMode:UIImageRenderingModeAlwaysTemplate];
        iv.tintColor = [UIColor colorWithRed:r green:g blue:b alpha:1.0];
    } else {
        iv.image = [iv.image imageWithRenderingMode:UIImageRenderingModeAlwaysOriginal];
    }
}

int aether_ui_image_get_tint(int handle) {
    UIView* v = (__bridge UIView*)aether_ui_get_widget(handle);
    if (!v || ![v isKindOfClass:[UIImageView class]]) return -1;
    NSNumber* n = objc_getAssociatedObject(v, &kImgTint);
    CGFloat r = 0, g = 0, b = 0, a = 0;
    if (!n || !n.boolValue || ![v.tintColor getRed:&r green:&g blue:&b alpha:&a]) return -1;
    return (((int)(r * 255) & 255) << 16) | (((int)(g * 255) & 255) << 8) | ((int)(b * 255) & 255) | 0x1000000;
}

int aether_ui_image_has_content(int handle) {
    UIView* v = (__bridge UIView*)aether_ui_get_widget(handle);
    if (v && [v isKindOfClass:[UIImageView class]])
        return ((UIImageView*)v).image != nil ? 1 : 0;
    return 0;
}

// --- Progress bar — UIProgressView ------------------------------------------
int aether_ui_progressbar_create(double fraction) {
    UIProgressView* p = [[UIProgressView alloc]
        initWithProgressViewStyle:UIProgressViewStyleDefault];
    p.translatesAutoresizingMaskIntoConstraints = NO;
    p.progress = (float)fraction;
    return register_widget_typed((__bridge void*)p, AUI_PROGRESSBAR);
}

void aether_ui_progressbar_set_fraction(int handle, double fraction) {
    UIView* v = (__bridge UIView*)aether_ui_get_widget(handle);
    if (v && [v isKindOfClass:[UIProgressView class]])
        ((UIProgressView*)v).progress = (float)fraction;
}

// --- Text area — UITextView -------------------------------------------------
// A textarea is an AeuiTextView: a UITextView on TextKit 1 (its layout
// manager is what finds a line's place, as AppKit's does) that carries its
// own state as an editor's text view: the program's key filter, selection,
// scroll and change closures, the line last reported to on_scroll, the
// gutter of line numbers, and whether the host's undo is on. Each textarea
// holds its own; nothing is shared between them.
static void aeui_release_boxed_later(AeClosure* boxed);

// One closure a textarea hears with, owned as the textarea's helper so
// retiring the widget gives its box back (aeui_unregister_view_tree).
@interface AeuiTextareaHook : NSObject <AeuiClosureHolder>
@property (nonatomic, assign) AeClosure* closure;
@end
@implementation AeuiTextareaHook
@end

@class AeuiTextView;
// The gutter: each line's number beside its first line fragment, in the
// text's font, right-aligned. A subview of the text view kept at its
// visible left edge, so the text scrolls under it, not it with the text.
@interface AeuiLineGutter : UIView
@property (nonatomic, weak) AeuiTextView* textView;
@end

// The program's colour runs are text storage attributes marked as its own
// (AeuiTextRun, AeuiMarkRun): color_at tells a run from the default by the
// mark, and typing never extends one, because the typing attributes go back
// to the plain ones whenever the selection moves.
static NSString* const AeuiTextRun = @"AeuiTextRun";
static NSString* const AeuiMarkRun = @"AeuiMarkRun";

// The text container of a textarea. While its lines run on, UITextView
// still puts the container back to its own width now and then (taking the
// focus, an attribute edit), which wraps them again: this one holds the
// width it was fitted to (aeui_ta_fit_nowrap) until wrapping is back on.
@interface AeuiTextContainer : NSTextContainer
@property (nonatomic, assign) CGFloat nowrapWidth;   // 0 while lines wrap
@end
@implementation AeuiTextContainer
- (void)setSize:(CGSize)size {
    if (self.nowrapWidth > 0) size.width = self.nowrapWidth;
    [super setSize:size];
}
@end

@interface AeuiTextView : UITextView <NSLayoutManagerDelegate>
@property (nonatomic, strong) AeuiTextareaHook* onKey;
@property (nonatomic, strong) AeuiTextareaHook* onSelect;
@property (nonatomic, strong) AeuiTextareaHook* onScroll;
@property (nonatomic, strong) AeuiTextareaHook* onChange;
@property (nonatomic, strong) AeuiTextareaHook* onClick;
@property (nonatomic, assign) BOOL hostUndo;
@property (nonatomic, assign) int lastSelStart, lastSelEnd, lastFirstLine;
@property (nonatomic, assign) unsigned scrollSeq;      // scroll_to calls
@property (nonatomic, assign) unsigned changeSeq;      // textViewDidChange: calls
@property (nonatomic, strong) NSDictionary* plainAttrs;
@property (nonatomic, strong) AeuiLineGutter* gutter;
@property (nonatomic, assign) CGFloat gutterWidth;
@property (nonatomic, assign) CGFloat baseInsetLeft, baseInsetRight;
@property (nonatomic, assign) CGFloat fitWidth;          // the view width last fitted for
// The TextKit 1 stack it was made with: the storage owns the layout
// manager, which the container and the view only point at.
@property (nonatomic, strong) NSTextStorage* ownStorage;
// While the host's undo is off: an undo manager that records nothing, in
// place of the responder chain's, so neither the text view nor Cmd+Z nor
// the shortcut bar has anything to undo.
@property (nonatomic, strong) NSUndoManager* noUndo;
// Presses the key filter took: their ends are the program's too.
@property (nonatomic, strong) NSMutableSet* takenPresses;
@end

static int aeui_ta_key_taken(AeuiTextView* tv, const char* name, int mods) {
    AeClosure* c = tv.onKey.closure;
    if (!c || !c->fn) return 0;
    return ((int(*)(void*, const char*, int))c->fn)(c->env, name, mods) != 0;
}

static int aeui_ta_byte_of_u16(NSString* s, NSUInteger i);

/* textarea_on_click: a press at byte offset `at`, the program's on_click
   asked: 1 it heard it, 3 it took it (0 no on_click). One path for a
   person's touch and the driver's. */
static int aeui_ta_press(AeuiTextView* tv, int at, int clicks, int button) {
    AeClosure* c = tv.onClick.closure;
    if (!c || !c->fn) return 0;
    return ((int(*)(void*, int, int, int))c->fn)(c->env, at, clicks, button) ? 3 : 1;
}

/* Hears a touch before the text view's own recognisers do. It fails at once
   when the program lets the press go (they were only held for that moment);
   when the program takes it, it recognises, and they, required to fail for
   it, never act: no caret, no word selected, no menu. */
@interface AeuiPressRecognizer : UIGestureRecognizer <UIGestureRecognizerDelegate>
@end
@implementation AeuiPressRecognizer
- (instancetype)initWithTarget:(id)t action:(SEL)a {
    self = [super initWithTarget:t action:a];
    if (self) { self.delegate = self; self.cancelsTouchesInView = NO; }
    return self;
}
- (void)touchesBegan:(NSSet<UITouch*>*)touches withEvent:(UIEvent*)ev {
    AeuiTextView* tv = (AeuiTextView*)self.view;
    UITouch* t = touches.anyObject;
    if (!tv.onClick.closure || self.numberOfTouches > 1 || !t) { self.state = UIGestureRecognizerStateFailed; return; }
    UITextPosition* pos = [tv closestPositionToPoint:[t locationInView:tv]];
    NSInteger u = pos ? [tv offsetFromPosition:tv.beginningOfDocument toPosition:pos] : 0;
    int button = (ev.buttonMask & UIEventButtonMaskSecondary) ? 2 : 1;
    int r = aeui_ta_press(tv, aeui_ta_byte_of_u16(tv.text ?: @"", (NSUInteger)(u < 0 ? 0 : u)),
                          (int)MAX(t.tapCount, 1), button);
    self.state = (r & 2) ? UIGestureRecognizerStateBegan : UIGestureRecognizerStateFailed;
}
- (void)touchesMoved:(NSSet<UITouch*>*)touches withEvent:(UIEvent*)ev {}
- (void)touchesEnded:(NSSet<UITouch*>*)touches withEvent:(UIEvent*)ev {
    if (self.state == UIGestureRecognizerStateBegan || self.state == UIGestureRecognizerStateChanged)
        self.state = UIGestureRecognizerStateEnded;
}
- (void)touchesCancelled:(NSSet<UITouch*>*)touches withEvent:(UIEvent*)ev {
    if (self.state == UIGestureRecognizerStateBegan || self.state == UIGestureRecognizerStateChanged)
        self.state = UIGestureRecognizerStateCancelled;
}
- (BOOL)gestureRecognizer:(UIGestureRecognizer*)g shouldBeRequiredToFailByGestureRecognizer:(UIGestureRecognizer*)o {
    return o.view == g.view;
}
@end

static void aeui_ta_layout_gutter(AeuiTextView* tv);
static void aeui_ta_fit_nowrap(AeuiTextView* tv);

@implementation AeuiTextView
- (NSUndoManager*)undoManager {
    if (self.hostUndo) return [super undoManager];
    if (!self.noUndo) {
        self.noUndo = [[NSUndoManager alloc] init];
        [self.noUndo disableUndoRegistration];
    }
    return self.noUndo;
}
- (BOOL)canPerformAction:(SEL)action withSender:(id)sender {
    if (!self.hostUndo && (action == @selector(undo:) || action == @selector(redo:))) return NO;
    return [super canPerformAction:action withSender:sender];
}
// textarea_on_key: a hardware keyboard's press goes to the program first,
// with the key name and modifiers window_on_key hears; a press it takes
// never reaches the text view, nor does its release.
- (void)pressesBegan:(NSSet<UIPress*>*)presses withEvent:(UIPressesEvent*)event {
    if (@available(iOS 13.4, *)) {
        if (self.onKey.closure) {
            NSMutableSet* rest = [NSMutableSet set];
            for (UIPress* p in presses) {
                char name[64];
                int r = aeui_press_key_name(p, name, sizeof(name));
                if (r && aeui_ta_key_taken(self, name, r >> 1)) {
                    if (!self.takenPresses) self.takenPresses = [NSMutableSet set];
                    [self.takenPresses addObject:p];
                } else {
                    [rest addObject:p];
                }
            }
            if (rest.count) [super pressesBegan:rest withEvent:event];
            return;
        }
    }
    [super pressesBegan:presses withEvent:event];
}
- (NSSet*)aeuiUntaken:(NSSet*)presses {
    if (!self.takenPresses.count) return presses;
    NSMutableSet* rest = [presses mutableCopy];
    [rest minusSet:self.takenPresses];
    return rest;
}
- (void)pressesChanged:(NSSet<UIPress*>*)presses withEvent:(UIPressesEvent*)event {
    NSSet* rest = [self aeuiUntaken:presses];
    if (rest.count) [super pressesChanged:rest withEvent:event];
}
- (void)pressesEnded:(NSSet<UIPress*>*)presses withEvent:(UIPressesEvent*)event {
    NSSet* rest = [self aeuiUntaken:presses];
    [self.takenPresses minusSet:presses];
    if (rest.count) [super pressesEnded:rest withEvent:event];
}
- (void)pressesCancelled:(NSSet<UIPress*>*)presses withEvent:(UIPressesEvent*)event {
    NSSet* rest = [self aeuiUntaken:presses];
    [self.takenPresses minusSet:presses];
    if (rest.count) [super pressesCancelled:rest withEvent:event];
}
// Lines that run on: UITextView sizes its content to its own width, so
// the width the longest line needs is given here, to scroll across.
// With a gutter, which sits in the content inset at the left, lines that
// wrap are as wide as what is shown beside it, so nothing scrolls across.
- (void)setContentSize:(CGSize)size {
    CGFloat nw = ((AeuiTextContainer*)self.textContainer).nowrapWidth;
    if (nw > 0) {
        UIEdgeInsets in = self.textContainerInset;
        CGFloat w = ceil(nw + in.left + in.right);
        if (size.width < w) size.width = w;
    } else if (self.gutter) {
        size.width = self.bounds.size.width - self.contentInset.left;
    }
    [super setContentSize:size];
}
// What UITextView scrolls to show (the selection, the caret) from its
// start when it is wider than the view: it asks for a whole line run on
// past the edge, which would bring that line's far end into view.
- (void)scrollRectToVisible:(CGRect)rect animated:(BOOL)animated {
    CGFloat shown = self.bounds.size.width - self.contentInset.left;
    if (rect.size.width > shown) rect.size.width = shown;
    [super scrollRectToVisible:rect animated:animated];
}
// UITextView puts back the place it was scrolled to after its layout
// changes (wrap on or off) by the x of a line's start, which does not know
// the gutter in the left content inset: the line's first characters went
// under it. An offset UIKit sets to a line's start (not a person's drag) is
// taken as the line shown from its start, right of the gutter.
- (void)setContentOffset:(CGPoint)o {
    if (self.gutter && !self.isTracking && !self.isDecelerating) {
        CGFloat start = self.textContainerInset.left + self.textContainer.lineFragmentPadding;
        if (o.x > -self.adjustedContentInset.left && o.x <= start)
            o.x = -self.adjustedContentInset.left;
    }
    [super setContentOffset:o];
}
- (void)layoutSubviews {
    [super layoutSubviews];
    // while lines run on: refitted when the view's width changes, and the
    // content as wide as the container
    if (!self.textContainer.widthTracksTextView) {
        if (self.bounds.size.width != self.fitWidth) {
            self.fitWidth = self.bounds.size.width;
            aeui_ta_fit_nowrap(self);
        }
        if (self.contentSize.width < self.textContainer.size.width) self.contentSize = self.contentSize;
        // UITextView draws its text in a view it keeps as wide as itself;
        // lines that run on past that are drawn only if it is as wide as
        // the content
        CGFloat cw = self.contentSize.width;
        for (UIView* sub in self.subviews) {
            if (![NSStringFromClass([sub class]) isEqualToString:@"_UITextContainerView"]) continue;
            CGRect f = sub.frame;
            if (fabs(f.size.width - cw) > 0.5) { f.size.width = cw; sub.frame = f; [sub setNeedsDisplay]; }
        }
    }
    aeui_ta_layout_gutter(self);
}
@end

static AeuiTextView* aeui_textarea_view(int handle) {
    if (get_widget_type(handle) != AUI_TEXTAREA) return nil;
    UIView* v = (__bridge UIView*)aether_ui_get_widget(handle);
    return [v isKindOfClass:[AeuiTextView class]] ? (AeuiTextView*)v : nil;
}

/* A byte offset into s's UTF-8 as a UTF-16 index (inside a character: its
   start; past the end: the end), and back. */
static NSUInteger aeui_ta_u16_of_byte(NSString* s, long byte) {
    if (byte <= 0) return 0;
    const char* u = s.UTF8String;
    size_t len = u ? strlen(u) : 0;
    if ((size_t)byte >= len) return s.length;
    size_t b = (size_t)byte;
    while (b > 0 && (((unsigned char)u[b]) & 0xC0) == 0x80) b--;
    NSString* head = [[NSString alloc] initWithBytes:u length:b encoding:NSUTF8StringEncoding];
    return head ? head.length : 0;
}
static int aeui_ta_byte_of_u16(NSString* s, NSUInteger i) {
    if (i > s.length) i = s.length;
    // a UTF-16 index inside a surrogate pair is taken as the pair's start
    if (i > 0 && i < s.length && CFStringIsSurrogateLowCharacter([s characterAtIndex:i])) i--;
    return (int)[[s substringToIndex:i] lengthOfBytesUsingEncoding:NSUTF8StringEncoding];
}

/* The line (0-based) of a UTF-16 index: the '\n's before it; and where a
   line starts. */
static int aeui_ta_line_of_u16(NSString* s, NSUInteger i) {
    int n = 0;
    if (i > s.length) i = s.length;
    for (NSUInteger k = 0; k < i; k++) if ([s characterAtIndex:k] == '\n') n++;
    return n;
}
static NSUInteger aeui_ta_u16_of_line(NSString* s, int line) {
    if (line <= 0) return 0;
    int n = 0;
    for (NSUInteger k = 0, len = s.length; k < len; k++)
        if ([s characterAtIndex:k] == '\n' && ++n == line) return k + 1;
    return s.length;
}

/* Where line's first fragment sits in the text container (y), as layout put
   it: the extra fragment after a final '\n' for the line past it. */
static CGFloat aeui_ta_line_y(AeuiTextView* tv, NSUInteger at) {
    NSLayoutManager* lm = tv.layoutManager;
    NSString* s = tv.textStorage.string;
    if (s.length == 0) return 0;
    if (at < s.length) {
        NSUInteger g = [lm glyphIndexForCharacterAtIndex:at];
        return [lm lineFragmentRectForGlyphAtIndex:g effectiveRange:NULL].origin.y;
    }
    CGRect extra = lm.extraLineFragmentRect;
    if (!CGRectIsEmpty(extra)) return extra.origin.y;
    return [lm lineFragmentRectForGlyphAtIndex:lm.numberOfGlyphs - 1 effectiveRange:NULL].origin.y;
}

static CGFloat aeui_ta_line_height(AeuiTextView* tv) {
    NSLayoutManager* lm = tv.layoutManager;
    if (lm.numberOfGlyphs > 0) {
        CGFloat h = [lm lineFragmentRectForGlyphAtIndex:0 effectiveRange:NULL].size.height;
        if (h > 0) return h;
    }
    UIFont* f = tv.font ?: [UIFont systemFontOfSize:UIFont.systemFontSize];
    return f.lineHeight;
}

/* The first line at least partly shown: the line of the glyph at the top
   of what the view shows of its text container. */
static int aeui_ta_first_line(AeuiTextView* tv) {
    NSString* s = tv.textStorage.string;
    if (s.length == 0) return 0;
    CGFloat y = tv.contentOffset.y + tv.adjustedContentInset.top - tv.textContainerInset.top;
    if (y < 0) y = 0;
    NSLayoutManager* lm = tv.layoutManager;
    NSUInteger g = [lm glyphIndexForPoint:CGPointMake(0, y + 0.5) inTextContainer:tv.textContainer];
    return aeui_ta_line_of_u16(s, [lm characterIndexForGlyphAtIndex:g]);
}

static int aeui_ta_lines_shown(AeuiTextView* tv) {
    UIEdgeInsets a = tv.adjustedContentInset, t = tv.textContainerInset;
    CGFloat h = tv.bounds.size.height - a.top - a.bottom - t.top - t.bottom;
    CGFloat lh = aeui_ta_line_height(tv);
    if (h <= 0 || lh <= 0) return 0;
    return (int)floor(h / lh);
}

static void aeui_ta_report_select(AeuiTextView* tv) {
    // a run is the program's: what is typed next is plain
    if (tv.plainAttrs) tv.typingAttributes = tv.plainAttrs;
    NSString* s = tv.textStorage.string;
    NSRange r = tv.selectedRange;
    int a = aeui_ta_byte_of_u16(s, r.location);
    int b = aeui_ta_byte_of_u16(s, r.location + r.length);
    if (a == tv.lastSelStart && b == tv.lastSelEnd) return;
    tv.lastSelStart = a;
    tv.lastSelEnd = b;
    AeClosure* c = tv.onSelect.closure;
    if (c && c->fn) ((void(*)(void*, intptr_t, intptr_t))c->fn)(c->env, (intptr_t)a, (intptr_t)b);
}

static void aeui_ta_report_scroll(AeuiTextView* tv) {
    [tv.gutter setNeedsDisplay];
    int first = aeui_ta_first_line(tv);
    if (first == tv.lastFirstLine) return;
    tv.lastFirstLine = first;
    AeClosure* c = tv.onScroll.closure;
    if (c && c->fn) ((void(*)(void*, intptr_t))c->fn)(c->env, (intptr_t)first);
}

/* The gutter's width for the lines the text has (two digits at least), and
   the text pushed right of it. */
static void aeui_ta_size_gutter(AeuiTextView* tv) {
    if (!tv.gutter) return;
    UIFont* f = tv.font ?: [UIFont systemFontOfSize:UIFont.systemFontSize];
    int lines = aeui_ta_line_of_u16(tv.textStorage.string, tv.textStorage.length) + 1;
    int digits = 1;
    while (lines >= 10) { lines /= 10; digits++; }
    if (digits < 2) digits = 2;
    NSString* w = [@"" stringByPaddingToLength:(NSUInteger)digits withString:@"8" startingAtIndex:0];
    CGFloat width = ceil([w sizeWithAttributes:@{NSFontAttributeName: f}].width) + 10;
    if (width != tv.gutterWidth) {
        // The gutter is the scroll view's left content inset, so UIKit's
        // own scrolling (to the caret, to a selection) shows text right of
        // it; the container is narrowed by as much on the right, so lines
        // that wrap still fit what is shown.
        tv.gutterWidth = width;
        UIEdgeInsets ci = tv.contentInset;
        ci.left = width;
        tv.contentInset = ci;
        UIEdgeInsets in = tv.textContainerInset;
        in.left = tv.baseInsetLeft + 4;
        in.right = tv.baseInsetRight + width;
        tv.textContainerInset = in;
        if (tv.textContainer.widthTracksTextView)
            tv.textContainer.size = CGSizeMake(tv.bounds.size.width - in.left - in.right, CGFLOAT_MAX);
        else
            aeui_ta_fit_nowrap(tv);
        tv.contentOffset = CGPointMake(-width, tv.contentOffset.y);
        [tv setNeedsLayout];
    }
    [tv.gutter setNeedsDisplay];
}

static void aeui_ta_layout_gutter(AeuiTextView* tv) {
    AeuiLineGutter* g = tv.gutter;
    if (!g) return;
    CGRect want = CGRectMake(tv.contentOffset.x, tv.contentOffset.y,
                             tv.gutterWidth, tv.bounds.size.height);
    if (!CGRectEqualToRect(g.frame, want)) {
        g.frame = want;
        [g setNeedsDisplay];
    }
    if (tv.subviews.lastObject != g) [tv bringSubviewToFront:g];
}

@implementation AeuiLineGutter
- (void)drawRect:(CGRect)rect {
    (void)rect;
    AeuiTextView* tv = self.textView;
    if (!tv) return;
    [[UIColor secondarySystemBackgroundColor] setFill];
    UIRectFill(self.bounds);
    NSLayoutManager* lm = tv.layoutManager;
    NSTextContainer* tc = tv.textContainer;
    NSString* s = tv.textStorage.string;
    UIFont* f = tv.font ?: [UIFont systemFontOfSize:UIFont.systemFontSize];
    NSDictionary* attrs = @{ NSFontAttributeName: f,
                             NSForegroundColorAttributeName: [UIColor secondaryLabelColor] };
    // view y = container y + inset; this view's top is the text view's
    // contentOffset.y
    CGFloat yoff = tv.textContainerInset.top - tv.contentOffset.y;
    CGRect vis = CGRectMake(0, tv.contentOffset.y - tv.textContainerInset.top,
                            tc.size.width, tv.bounds.size.height);
    NSUInteger at = 0, end = 0;
    int line = 0;
    if (s.length) {
        NSRange glyphs = [lm glyphRangeForBoundingRect:vis inTextContainer:tc];
        NSRange chars = [lm characterRangeForGlyphRange:glyphs actualGlyphRange:NULL];
        line = aeui_ta_line_of_u16(s, chars.location);
        at = aeui_ta_u16_of_line(s, line);
        end = NSMaxRange(chars);
    }
    CGFloat width = self.bounds.size.width;
    while (at <= end) {
        CGFloat y;
        if (at < s.length || s.length == 0) {
            y = s.length ? aeui_ta_line_y(tv, at) : 0;
        } else {
            CGRect extra = lm.extraLineFragmentRect;
            if (CGRectIsEmpty(extra)) break;
            y = extra.origin.y;
        }
        NSString* label = [NSString stringWithFormat:@"%d", line + 1];
        CGSize ls = [label sizeWithAttributes:attrs];
        [label drawAtPoint:CGPointMake(width - ls.width - 4, y + yoff) withAttributes:attrs];
        if (s.length == 0) break;
        NSRange nl = [s rangeOfString:@"\n" options:0 range:NSMakeRange(at, s.length - at)];
        if (nl.location == NSNotFound) break;
        at = nl.location + 1;
        line++;
    }
}
@end

@interface AeuiTextViewDelegate : NSObject <UITextViewDelegate, AeuiClosureHolder>
@property (nonatomic, assign) AeClosure* closure;
@property (nonatomic, assign) int stateHandle;   // two-way bind_value (0 = none)
@end
@implementation AeuiTextViewDelegate
- (void)textViewDidChange:(UITextView*)tv {
    const char* cs = tv.text ? tv.text.UTF8String : "";
    if (!cs) cs = "";
    if (self.closure && self.closure->fn) {
        ((void(*)(void*, const char*))self.closure->fn)(self.closure->env, cs);
    }
    if (self.stateHandle > 0) aether_ui_state_set_s(self.stateHandle, cs);
    if ([tv isKindOfClass:[AeuiTextView class]]) {
        AeuiTextView* t = (AeuiTextView*)tv;
        t.changeSeq++;
        AeClosure* c = t.onChange.closure;
        if (c && c->fn) ((void(*)(void*, const char*))c->fn)(c->env, cs);
        aeui_ta_size_gutter(t);
        aeui_ta_fit_nowrap(t);
    }
}
- (void)textViewDidChangeSelection:(UITextView*)tv {
    if ([tv isKindOfClass:[AeuiTextView class]]) aeui_ta_report_select((AeuiTextView*)tv);
}
- (void)scrollViewDidScroll:(UIScrollView*)sv {
    if ([sv isKindOfClass:[AeuiTextView class]]) aeui_ta_report_scroll((AeuiTextView*)sv);
}
@end

int aether_ui_textarea_create(const char* placeholder, void* boxed_closure) {
    (void)placeholder;  // UITextView has no native placeholder (pass 3)
    // TextKit 1, as the gutter, the line lookups and the colour runs use it
    NSTextStorage* storage = [[NSTextStorage alloc] init];
    NSLayoutManager* lm = [[NSLayoutManager alloc] init];
    AeuiTextContainer* tc = [[AeuiTextContainer alloc] initWithSize:CGSizeMake(0, CGFLOAT_MAX)];
    tc.widthTracksTextView = YES;
    [lm addTextContainer:tc];
    [storage addLayoutManager:lm];
    AeuiTextView* tv = [[AeuiTextView alloc] initWithFrame:CGRectZero textContainer:tc];
    tv.ownStorage = storage;
    tv.translatesAutoresizingMaskIntoConstraints = NO;
    tv.editable = YES;
    tv.font = [UIFont systemFontOfSize:UIFont.systemFontSize];
    // Laid out whole, not just around what is shown: with the layout in
    // pieces, a view scrolled back to text laid out before its lines
    // changed width (wrap on and off) drew those lines blank.
    tv.layoutManager.allowsNonContiguousLayout = NO;
    // Defaults on every backend: lines wrapped, the host's undo on,
    // typed into, no gutter.
    tv.hostUndo = YES;
    tv.textContainer.widthTracksTextView = YES;
    tv.baseInsetLeft = tv.textContainerInset.left;
    tv.baseInsetRight = tv.textContainerInset.right;
    tv.plainAttrs = @{ NSFontAttributeName: tv.font,
                       NSForegroundColorAttributeName: tv.textColor ?: [UIColor labelColor] };
    tv.onKey = [[AeuiTextareaHook alloc] init];
    tv.onSelect = [[AeuiTextareaHook alloc] init];
    tv.onScroll = [[AeuiTextareaHook alloc] init];
    tv.onChange = [[AeuiTextareaHook alloc] init];
    tv.onClick = [[AeuiTextareaHook alloc] init];
    for (AeuiTextareaHook* h in @[tv.onKey, tv.onSelect, tv.onScroll, tv.onChange, tv.onClick])
        aeui_own_helper(tv, h);
    [tv addGestureRecognizer:[[AeuiPressRecognizer alloc] initWithTarget:nil action:NULL]];
    // Always a delegate: it reports the selection, the scroll and edits
    // whether or not the textarea was made with a closure.
    AeuiTextViewDelegate* d = [[AeuiTextViewDelegate alloc] init];
    d.closure = (AeClosure*)boxed_closure;
    tv.delegate = d;
    aeui_own_helper(tv, d);
    return register_widget_typed((__bridge void*)tv, AUI_TEXTAREA);
}

void aether_ui_textarea_set_text(int handle, const char* text) {
    UIView* v = (__bridge UIView*)aether_ui_get_widget(handle);
    if (v && [v isKindOfClass:[UITextView class]])
        ((UITextView*)v).text = [NSString stringWithUTF8String:text ? text : ""];
    if ([v isKindOfClass:[AeuiTextView class]]) {
        AeuiTextView* tv = (AeuiTextView*)v;
        aeui_ta_size_gutter(tv);
        aeui_ta_fit_nowrap(tv);
        aeui_ta_report_select(tv);
    }
}

char* aether_ui_textarea_get_text(int handle) {
    UIView* v = (__bridge UIView*)aether_ui_get_widget(handle);
    if (v && [v isKindOfClass:[UITextView class]]) {
        UITextView* tv = (UITextView*)v;
        const char* cs = tv.text ? tv.text.UTF8String : "";
        return strdup(cs ? cs : "");   // caller owns (char*, not const char*)
    }
    return strdup("");
}

/* ---- a textarea as an editor's text view ----
   Positions cross the ABI as byte offsets into the UTF-8 text; UITextView
   counts UTF-16 units, so each is converted at the boundary. */

static int aeui_ta_flags(AeuiTextView* tv) {
    // what is in effect, read off the view, not what was last asked
    int f = 0;
    if (tv.textContainer.widthTracksTextView) f |= AETHER_UI_TEXTAREA_WRAP;
    if (!tv.editable) f |= AETHER_UI_TEXTAREA_READ_ONLY;
    if (tv.gutter && !tv.gutter.hidden) f |= AETHER_UI_TEXTAREA_LINE_NUMBERS;
    if (tv.hostUndo) f |= AETHER_UI_TEXTAREA_HOST_UNDO;
    return f;
}

int aether_ui_textarea_info_impl(int handle, int what) {
    AeuiTextView* tv = aeui_textarea_view(handle);
    if (!tv) return -1;
    NSString* s = tv.textStorage.string;
    NSRange r = tv.selectedRange;
    switch (what) {
        case AETHER_UI_TEXTAREA_SEL_START: return aeui_ta_byte_of_u16(s, r.location);
        case AETHER_UI_TEXTAREA_SEL_END: return aeui_ta_byte_of_u16(s, r.location + r.length);
        case AETHER_UI_TEXTAREA_FIRST_LINE: return aeui_ta_first_line(tv);
        case AETHER_UI_TEXTAREA_LINES_SHOWN: return aeui_ta_lines_shown(tv);
        case AETHER_UI_TEXTAREA_FLAGS: return aeui_ta_flags(tv);
    }
    return -1;
}

static void aeui_ta_range(NSString* s, int start, int end, NSUInteger* a, NSUInteger* b) {
    *a = aeui_ta_u16_of_byte(s, start < 0 ? LONG_MAX : start);
    *b = aeui_ta_u16_of_byte(s, end < 0 ? LONG_MAX : end);
    if (*b < *a) { NSUInteger t = *a; *a = *b; *b = t; }
}

void aether_ui_textarea_select_impl(int handle, int start, int end) {
    AeuiTextView* tv = aeui_textarea_view(handle);
    if (!tv) return;
    NSUInteger a, b;
    aeui_ta_range(tv.textStorage.string, start, end, &a, &b);
    tv.selectedRange = NSMakeRange(a, b - a);
    [tv scrollRangeToVisible:NSMakeRange(b, 0)];
    aeui_ta_report_select(tv);
}

void aether_ui_textarea_replace_impl(int handle, int start, int end, const char* text) {
    AeuiTextView* tv = aeui_textarea_view(handle);
    if (!tv) return;
    NSUInteger a, b;
    aeui_ta_range(tv.textStorage.string, start, end, &a, &b);
    NSString* with = [NSString stringWithUTF8String:text ? text : ""] ?: @"";
    NSDictionary* plain = tv.plainAttrs ?: tv.typingAttributes;
    unsigned seq = tv.changeSeq;
    if (tv.editable) {
        // as typing is, through UITextInput: the host's undo records it and
        // the delegate hears it
        UITextPosition* p0 = [tv positionFromPosition:tv.beginningOfDocument offset:(NSInteger)a];
        UITextPosition* p1 = [tv positionFromPosition:tv.beginningOfDocument offset:(NSInteger)b];
        tv.typingAttributes = plain;
        [tv replaceRange:[tv textRangeFromPosition:p0 toPosition:p1] withText:with];
    } else {
        // a read-only textarea is still the program's to change
        NSAttributedString* as = [[NSAttributedString alloc] initWithString:with attributes:plain];
        [tv.textStorage replaceCharactersInRange:NSMakeRange(a, b - a) withAttributedString:as];
    }
    // the new text is plain: a run beside it is not extended over it
    if (with.length && a + with.length <= tv.textStorage.length)
        [tv.textStorage setAttributes:plain range:NSMakeRange(a, with.length)];
    if (tv.changeSeq == seq) {
        id<UITextViewDelegate> d = tv.delegate;
        if ([d respondsToSelector:@selector(textViewDidChange:)]) [d textViewDidChange:tv];
    }
    tv.selectedRange = NSMakeRange(a + with.length, 0);
    aeui_ta_report_select(tv);
}

static void aeui_ta_scroll_to_line(AeuiTextView* tv, int line) {
    // a scroll UIKit animates (to a caret just set) would run on to its end and
    // undo this one: stop it where it is first
    [tv setContentOffset:tv.contentOffset animated:NO];
    [tv layoutIfNeeded];
    [tv.layoutManager ensureLayoutForTextContainer:tv.textContainer];
    NSString* s = tv.textStorage.string;
    CGFloat y = aeui_ta_line_y(tv, aeui_ta_u16_of_line(s, line));
    UIEdgeInsets a = tv.adjustedContentInset;
    CGFloat want = y + tv.textContainerInset.top - a.top;
    CGFloat most = tv.contentSize.height + a.bottom - tv.bounds.size.height;
    if (want > most) want = most;
    if (want < -a.top) want = -a.top;
    // as a view scrolled to show a screenful there: UIKit records that place
    // as the one to keep, which a plain offset it does not
    CGRect page = CGRectMake(tv.contentOffset.x, want, tv.bounds.size.width, tv.bounds.size.height);
    [tv scrollRectToVisible:page animated:NO];
    if (tv.contentOffset.y != want)
        [tv setContentOffset:CGPointMake(tv.contentOffset.x, want) animated:NO];
    // UIKit puts the place it recorded back when the container's size next
    // changes (as the text is laid out again): this one is the place now
    [tv layoutIfNeeded];
    if (tv.contentOffset.y != want)
        [tv setContentOffset:CGPointMake(tv.contentOffset.x, want) animated:NO];
    // ... and it can do so a turn of the run loop later: once more then, if
    // nothing has scrolled it since
    unsigned seq = ++tv.scrollSeq;
    dispatch_async(dispatch_get_main_queue(), ^{
        if (tv.scrollSeq != seq || tv.isTracking || tv.isDecelerating) return;
        [tv setContentOffset:tv.contentOffset animated:NO];   // and any scroll it animates
        if (fabs(tv.contentOffset.y - want) > 0.01)
            [tv setContentOffset:CGPointMake(tv.contentOffset.x, want) animated:NO];
        aeui_ta_report_scroll(tv);
    });
    aeui_ta_report_scroll(tv);
}

void aether_ui_textarea_scroll_to_impl(int handle, int line) {
    AeuiTextView* tv = aeui_textarea_view(handle);
    if (tv) aeui_ta_scroll_to_line(tv, line);
}

void aether_ui_textarea_color_impl(int handle, int start, int end, int what,
                                   double r, double g, double b, double a) {
    AeuiTextView* tv = aeui_textarea_view(handle);
    if (!tv) return;
    NSString* s = tv.textStorage.string;
    NSUInteger x = aeui_ta_u16_of_byte(s, start < 0 ? 0 : start);
    NSUInteger y = aeui_ta_u16_of_byte(s, end < 0 ? LONG_MAX : end);
    if (y <= x) return;
    UIColor* c = [UIColor colorWithRed:r green:g blue:b alpha:a];
    NSRange range = NSMakeRange(x, y - x);
    NSTextStorage* ts = tv.textStorage;
    [ts beginEditing];
    if (what == 0) {
        [ts addAttribute:NSForegroundColorAttributeName value:c range:range];
        [ts addAttribute:AeuiTextRun value:c range:range];
    } else {
        [ts addAttribute:NSBackgroundColorAttributeName value:c range:range];
        [ts addAttribute:AeuiMarkRun value:c range:range];
    }
    [ts endEditing];
}

void aether_ui_textarea_clear_colors_impl(int handle) {
    AeuiTextView* tv = aeui_textarea_view(handle);
    if (!tv) return;
    NSTextStorage* ts = tv.textStorage;
    NSRange all = NSMakeRange(0, ts.length);
    UIColor* ink = tv.plainAttrs[NSForegroundColorAttributeName];
    [ts beginEditing];
    [ts removeAttribute:AeuiTextRun range:all];
    [ts removeAttribute:AeuiMarkRun range:all];
    [ts removeAttribute:NSBackgroundColorAttributeName range:all];
    if (ink) [ts addAttribute:NSForegroundColorAttributeName value:ink range:all];
    else [ts removeAttribute:NSForegroundColorAttributeName range:all];
    [ts endEditing];
}

long long aether_ui_textarea_color_at_impl(int handle, int pos, int what) {
    AeuiTextView* tv = aeui_textarea_view(handle);
    if (!tv) return -1;
    NSString* s = tv.textStorage.string;
    NSUInteger i = aeui_ta_u16_of_byte(s, pos);
    if (pos < 0 || i >= s.length) return -1;
    UIColor* c = [tv.textStorage attribute:(what == 0 ? AeuiTextRun : AeuiMarkRun)
                                   atIndex:i effectiveRange:NULL];
    CGFloat R, G, B, A;
    if (!c || ![c getRed:&R green:&G blue:&B alpha:&A]) return -1;
    return ((long long)lround(A * 255.0) << 24) | ((long long)lround(R * 255.0) << 16)
         | ((long long)lround(G * 255.0) << 8) | (long long)lround(B * 255.0);
}

/* While lines run on, the text container is as wide as the longest line
   (and at least the view): not "unbounded", because UITextView draws its
   text into one view as wide as the container, and one far wider than a
   layer can be draws nothing at all. Measured line by line in the text's
   font, which is the one font a textarea's text has (colour runs change
   only colours). */
static void aeui_ta_fit_nowrap(AeuiTextView* tv) {
    NSTextContainer* tc = tv.textContainer;
    if (tc.widthTracksTextView) return;
    NSDictionary* attrs = @{ NSFontAttributeName: tv.font ?: [UIFont systemFontOfSize:UIFont.systemFontSize] };
    __block CGFloat widest = 0;
    [tv.textStorage.string enumerateLinesUsingBlock:^(NSString* line, BOOL* stop) {
        (void)stop;
        CGFloat w = [line sizeWithAttributes:attrs].width;
        if (w > widest) widest = w;
    }];
    UIEdgeInsets in = tv.textContainerInset;
    CGFloat view = tv.bounds.size.width - tv.contentInset.left - in.left - in.right;
    // a little over the measure, so a line is never wrapped by rounding
    CGFloat w = ceil(widest + 2 * tc.lineFragmentPadding + 8);
    if (w < view) w = view;
    ((AeuiTextContainer*)tc).nowrapWidth = w;
    if (fabs(tc.size.width - w) > 0.5) tc.size = CGSizeMake(w, CGFLOAT_MAX);
}

static void aeui_ta_scroll_to_line(AeuiTextView* tv, int line);

static void aeui_ta_apply_wrap(AeuiTextView* tv, int on) {
    NSTextContainer* tc = tv.textContainer;
    int first = aeui_ta_first_line(tv);
    if (on) {
        // tracking the view's width takes hold only when the view resizes:
        // the width is put back now
        tc.widthTracksTextView = YES;
        ((AeuiTextContainer*)tc).nowrapWidth = 0;
        UIEdgeInsets in = tv.textContainerInset;
        tc.size = CGSizeMake(tv.bounds.size.width - in.left - in.right, CGFLOAT_MAX);
        tv.showsHorizontalScrollIndicator = NO;
    } else {
        // a container as wide as the longest line, the view scrolling
        // across it (its content width set in -layoutSubviews)
        tc.widthTracksTextView = NO;
        tv.showsHorizontalScrollIndicator = YES;
        tv.alwaysBounceHorizontal = NO;
        aeui_ta_fit_nowrap(tv);
    }
    // every line's fragments move: laid out and drawn afresh, the text
    // view's own drawing views included
    NSRange all = NSMakeRange(0, tv.textStorage.length);
    [tv.layoutManager invalidateLayoutForCharacterRange:all actualCharacterRange:NULL];
    [tv.layoutManager ensureLayoutForTextContainer:tc];
    [tv.layoutManager invalidateDisplayForCharacterRange:all];
    for (UIView* sub in tv.subviews) [sub setNeedsDisplay];
    [tv setNeedsLayout];
    [tv layoutIfNeeded];
    // the same line stays first in view, shown from its start
    tv.contentOffset = CGPointMake(-tv.adjustedContentInset.left, tv.contentOffset.y);
    aeui_ta_scroll_to_line(tv, first);
}

static void aeui_ta_apply_line_numbers(AeuiTextView* tv, int on) {
    if (on) {
        if (!tv.gutter) {
            AeuiLineGutter* g = [[AeuiLineGutter alloc] initWithFrame:CGRectZero];
            g.textView = tv;
            g.contentMode = UIViewContentModeRedraw;
            g.userInteractionEnabled = NO;
            tv.gutter = g;
            [tv addSubview:g];
        }
        tv.gutter.hidden = NO;
        tv.gutterWidth = 0;   // sized afresh below
        aeui_ta_size_gutter(tv);
    } else if (tv.gutter) {
        [tv.gutter removeFromSuperview];
        tv.gutter = nil;
        tv.gutterWidth = 0;
        UIEdgeInsets ci = tv.contentInset;
        ci.left = 0;
        tv.contentInset = ci;
        UIEdgeInsets in = tv.textContainerInset;
        in.left = tv.baseInsetLeft;
        in.right = tv.baseInsetRight;
        tv.textContainerInset = in;
        if (tv.textContainer.widthTracksTextView)
            tv.textContainer.size = CGSizeMake(tv.bounds.size.width - in.left - in.right, CGFLOAT_MAX);
        else
            aeui_ta_fit_nowrap(tv);
        tv.contentOffset = CGPointMake(0, tv.contentOffset.y);
    }
    [tv setNeedsLayout];
}

static void aeui_ta_apply_host_undo(AeuiTextView* tv, int on) {
    if (on == (tv.hostUndo ? 1 : 0)) return;
    if (!on) {
        // what the host recorded for this text goes too: the program's undo
        // starts from here
        NSUndoManager* um = [tv undoManager];
        [um removeAllActionsWithTarget:tv];
        [um removeAllActionsWithTarget:tv.textStorage];
    }
    tv.hostUndo = on ? YES : NO;
}

void aether_ui_textarea_set_flag_impl(int handle, int flag, int on) {
    AeuiTextView* tv = aeui_textarea_view(handle);
    if (!tv) return;
    if (flag & AETHER_UI_TEXTAREA_WRAP) aeui_ta_apply_wrap(tv, on);
    if (flag & AETHER_UI_TEXTAREA_READ_ONLY) tv.editable = on ? NO : YES;
    if (flag & AETHER_UI_TEXTAREA_LINE_NUMBERS) aeui_ta_apply_line_numbers(tv, on);
    if (flag & AETHER_UI_TEXTAREA_HOST_UNDO) aeui_ta_apply_host_undo(tv, on);
}

void aether_ui_textarea_set_font_impl(int handle, const char* family, double size) {
    AeuiTextView* tv = aeui_textarea_view(handle);
    if (!tv) return;
    CGFloat pt = size > 0 ? size : UIFont.systemFontSize;
    UIFont* f = nil;
    if (family && strcmp(family, "monospace") == 0)
        f = [UIFont monospacedSystemFontOfSize:pt weight:UIFontWeightRegular];
    else if (family && *family)
        f = [UIFont fontWithName:[NSString stringWithUTF8String:family] size:pt];
    if (!f) f = [UIFont systemFontOfSize:pt];
    tv.font = f;
    NSMutableDictionary* plain = [tv.plainAttrs mutableCopy] ?: [NSMutableDictionary dictionary];
    plain[NSFontAttributeName] = f;
    tv.plainAttrs = plain;
    tv.typingAttributes = plain;
    if (tv.gutter) { tv.gutterWidth = 0; aeui_ta_size_gutter(tv); }
    aeui_ta_fit_nowrap(tv);
}

const char* aether_ui_textarea_font_family_impl(int handle) {
    AeuiTextView* tv = aeui_textarea_view(handle);
    if (!tv) return "";
    UIFont* f = tv.font ?: [UIFont systemFontOfSize:UIFont.systemFontSize];
    static char buf[256];   // the server copies it at once, on the main queue
    snprintf(buf, sizeof(buf), "%s", f.familyName.UTF8String ?: "");
    return buf;
}

double aether_ui_textarea_font_size_impl(int handle) {
    AeuiTextView* tv = aeui_textarea_view(handle);
    if (!tv) return 0;
    UIFont* f = tv.font ?: [UIFont systemFontOfSize:UIFont.systemFontSize];
    return f.pointSize;
}

static void aeui_ta_set_hook(AeuiTextareaHook* h, void* boxed) {
    if (!h) { aeui_release_boxed_later((AeClosure*)boxed); return; }
    aeui_release_boxed_later(h.closure);
    h.closure = (AeClosure*)boxed;
}
void aether_ui_textarea_on_key_impl(int handle, void* boxed) {
    aeui_ta_set_hook(aeui_textarea_view(handle).onKey, boxed);
}
void aether_ui_textarea_on_select_impl(int handle, void* boxed) {
    aeui_ta_set_hook(aeui_textarea_view(handle).onSelect, boxed);
}
void aether_ui_textarea_on_scroll_impl(int handle, void* boxed) {
    aeui_ta_set_hook(aeui_textarea_view(handle).onScroll, boxed);
}
void aether_ui_textarea_on_change_impl(int handle, void* boxed) {
    aeui_ta_set_hook(aeui_textarea_view(handle).onChange, boxed);
}

void aether_ui_textarea_on_click_impl(int handle, void* boxed) {
    aeui_ta_set_hook(aeui_textarea_view(handle).onClick, boxed);
}

/* The driver's /window/key?real=1 while a textarea is the first responder.
   A UIPress cannot be made, so a key reaches the textarea the nearest real
   way there is: its key filter first, with the name and modifiers a
   hardware press of it would carry (aeui_press_key_name), then, when the
   filter lets it go, the text system's own entry for what the key types
   (UIKeyInput insertText:/deleteBackward, as the keyboard sends them).
   -1 when no textarea has the focus; else whether the key was used. A key
   that types nothing (an arrow, a combo with Ctrl, Alt or Command) goes on
   to the window's key handlers: the text view's own bindings for those
   (Ctrl+K's kill to the line's end) are not reached from the driver. */
static int aeui_textarea_real_key(const char* key, int mods) {
    AeuiTextView* tv = nil;
    for (int i = 1; i <= widget_count; i++) {
        AeuiTextView* t = aeui_textarea_view(i);
        if (t && t.isFirstResponder) { tv = t; break; }
    }
    if (!tv) return -1;
    // the name a press would carry: a letter is lower case unless Shift
    // alone made it a capital; punctuation by its GDK name
    char name[64];
    snprintf(name, sizeof(name), "%s", key);
    if (key[0] && !key[1] && (unsigned char)key[0] < 0x80) {
        int c = (unsigned char)key[0];
        int typed_mods = mods & (2 | 4 | 8);
        if (c >= 'A' && c <= 'Z' && !((mods & 1) && !typed_mods)) c = c - 'A' + 'a';
        if (c >= 'a' && c <= 'z' && (mods & 1) && !typed_mods) c = c - 'a' + 'A';
        aeui_keyname_for_char(c, name, sizeof(name));
    }
    if (aeui_ta_key_taken(tv, name, mods)) return 1;
    if (mods & (2 | 4 | 8)) return aether_ui_window_key_deliver(name, mods);
    NSString* typed = nil;
    if (strcmp(name, "BackSpace") == 0) {
        if (!tv.editable) return 0;
        [tv deleteBackward];
        return 1;
    }
    if (strcmp(name, "Return") == 0) typed = @"\n";
    else if (strcmp(name, "Tab") == 0) typed = @"\t";
    else if (!name[1]) typed = [NSString stringWithUTF8String:name];
    else {
        // a GDK name ("comma", "space") back to the character it types
        for (int c = 0x20; c < 0x7f && !typed; c++) {
            char n2[32];
            if (aeui_keyname_for_char(c, n2, sizeof(n2)) && strcmp(n2, name) == 0)
                typed = [NSString stringWithFormat:@"%c", (char)c];
        }
    }
    if (!typed) return aether_ui_window_key_deliver(name, mods);
    if (!tv.editable) return 0;
    [tv insertText:typed];
    return 1;
}

// --- Scroll view — UIScrollView ---------------------------------------------
// Content is attached to the content/frame layout guides by aeui_scroll_attach.
// It lays out again for a scroll, more content and a resize alike, which is
// where on_scroll is told from.
@interface AeuiScrollView : UIScrollView
@property (nonatomic, assign) AeClosure* cb;
@property (nonatomic, assign) int handle, pos, range;
@property (nonatomic, assign) BOOL due;
@end
@implementation AeuiScrollView
- (void)layoutSubviews {
    [super layoutSubviews];
    if (!self.cb || self.due) return;
    self.due = YES;
    __weak AeuiScrollView* me = self;
    dispatch_async(dispatch_get_main_queue(), ^{ [me tell]; });
}
- (void)tell {
    self.due = NO;
    int p = aether_ui_scrollview_pos_impl(self.handle), r = aether_ui_scrollview_range_impl(self.handle);
    if (p < 0 || (p == self.pos && r == self.range)) return;
    self.pos = p;
    self.range = r;
    AeClosure* c = self.cb;
    if (c && c->fn) ((void(*)(void*, intptr_t, intptr_t))c->fn)(c->env, (intptr_t)p, (intptr_t)r);
}
- (void)dealloc { aeui_release_boxed_later(_cb); }
@end
int aether_ui_scrollview_create(void) {
    AeuiScrollView* sv = [[AeuiScrollView alloc] init];
    sv.translatesAutoresizingMaskIntoConstraints = NO;
    sv.handle = register_widget_typed((__bridge void*)sv, AUI_SCROLLVIEW);
    return sv.handle;
}

static AeuiScrollView* aeui_scrollview(int handle) {
    if (get_widget_type(handle) != AUI_SCROLLVIEW) return nil;
    return (__bridge AeuiScrollView*)aether_ui_get_widget(handle);
}
int aether_ui_scrollview_range_impl(int handle) {
    AeuiScrollView* sv = aeui_scrollview(handle);
    if (!sv) return -1;
    UIEdgeInsets in = sv.adjustedContentInset;
    int r = (int)lround(sv.contentSize.height + in.top + in.bottom - sv.bounds.size.height);
    return r > 0 ? r : 0;
}
int aether_ui_scrollview_pos_impl(int handle) {
    AeuiScrollView* sv = aeui_scrollview(handle);
    if (!sv) return -1;
    // Pulled past an end it springs back: the end, meanwhile.
    int y = (int)lround(sv.contentOffset.y + sv.adjustedContentInset.top);
    int r = aether_ui_scrollview_range_impl(handle);
    return y < 0 ? 0 : y > r ? r : y;
}
void aether_ui_scrollview_scroll_to_impl(int handle, int y) {
    AeuiScrollView* sv = aeui_scrollview(handle);
    if (!sv) return;
    [sv layoutIfNeeded];   // content added this turn counts
    int range = aether_ui_scrollview_range_impl(handle);
    if (y > range) y = range;
    if (y < 0) y = 0;
    [sv setContentOffset:CGPointMake(sv.contentOffset.x, y - sv.adjustedContentInset.top) animated:NO];
}
void aether_ui_scrollview_bar_impl(int handle, int shown) {
    aeui_scrollview(handle).showsVerticalScrollIndicator = shown ? YES : NO;
}
void aether_ui_scrollview_on_scroll_impl(int handle, void* boxed) {
    AeuiScrollView* sv = aeui_scrollview(handle);
    if (!sv) { aeui_release_boxed_later((AeClosure*)boxed); return; }
    aeui_release_boxed_later(sv.cb);
    sv.cb = (AeClosure*)boxed;
    sv.pos = sv.range = -1;
    [sv setNeedsLayout];
}

// --- Picker — a UIButton driving a UIMenu (iPad-friendly; iOS 14+) ----------
@interface AeuiPicker : UIButton <AeuiClosureHolder>
@property (nonatomic, strong) NSMutableArray<NSString*>* items;
@property (nonatomic, assign) int selectedIndex;
@property (nonatomic, assign) AeClosure* closure;
- (void)rebuildMenu;
@end
@implementation AeuiPicker
- (void)rebuildMenu {
    NSMutableArray<UIAction*>* actions = [NSMutableArray array];
    for (NSUInteger i = 0; i < self.items.count; i++) {
        NSUInteger idx = i;
        UIAction* a = [UIAction actionWithTitle:self.items[i] image:nil
                                     identifier:nil
                                        handler:^(__kindof UIAction* action) {
            (void)action;
            self.selectedIndex = (int)idx;
            [self setTitle:self.items[idx] forState:UIControlStateNormal];
            if (self.closure && self.closure->fn)
                ((void(*)(void*, intptr_t))self.closure->fn)(
                    self.closure->env, (intptr_t)idx);
            [self rebuildMenu];
        }];
        a.state = (self.selectedIndex == (int)i) ? UIMenuElementStateOn
                                            : UIMenuElementStateOff;
        [actions addObject:a];
    }
    self.menu = [UIMenu menuWithTitle:@"" children:actions];
    self.showsMenuAsPrimaryAction = YES;
}
@end

int aether_ui_picker_create(void* boxed_closure) {
    AeuiPicker* p = [AeuiPicker buttonWithType:UIButtonTypeSystem];
    p.translatesAutoresizingMaskIntoConstraints = NO;
    p.items = [NSMutableArray array];
    p.selectedIndex = 0;
    p.closure = (AeClosure*)boxed_closure;
    [p rebuildMenu];
    return register_widget_typed((__bridge void*)p, AUI_PICKER);
}

void aether_ui_picker_add_item(int handle, const char* item) {
    UIView* v = (__bridge UIView*)aether_ui_get_widget(handle);
    if (!v || ![v isKindOfClass:[AeuiPicker class]]) return;
    AeuiPicker* p = (AeuiPicker*)v;
    [p.items addObject:[NSString stringWithUTF8String:item ? item : ""]];
    if (p.items.count == 1)
        [p setTitle:p.items[0] forState:UIControlStateNormal];
    [p rebuildMenu];
}

void aether_ui_picker_set_selected(int handle, int index) {
    UIView* v = (__bridge UIView*)aether_ui_get_widget(handle);
    if (!v || ![v isKindOfClass:[AeuiPicker class]]) return;
    AeuiPicker* p = (AeuiPicker*)v;
    // A programmatic selection runs the change callback once, with the new
    // index, when the selection CHANGES, as on every backend (the menu action
    // above runs it for a tap). The index already selected runs nothing, and
    // one outside the items is ignored.
    if (index < 0 || index >= (int)p.items.count || index == p.selectedIndex) return;
    p.selectedIndex = index;
    [p setTitle:p.items[index] forState:UIControlStateNormal];
    [p rebuildMenu];
    if (p.closure && p.closure->fn)
        ((void(*)(void*, intptr_t))p.closure->fn)(p.closure->env, (intptr_t)index);
}

int aether_ui_picker_get_selected(int handle) {
    UIView* v = (__bridge UIView*)aether_ui_get_widget(handle);
    if (v && [v isKindOfClass:[AeuiPicker class]]) {
        AeuiPicker* p = (AeuiPicker*)v;
        return p.items.count ? p.selectedIndex : -1;   // -1: no items
    }
    return -1;
}

// ===========================================================================
// Pass 3 — the canvas: a UIView that replays a command buffer via Core
// Graphics, the iOS counterpart of aether_ui_macos.m's NSView canvas. Core
// Graphics and Core Text are identical on macOS and iOS, so the command
// executor, gradients, images and offscreen PNG/pixel readback are lifted
// verbatim; only the view/event plumbing, font resolution and the
// current-graphics-context handling for text are UIKit-specific. This is
// what makes the vg apps (rubiks_cube, boing, the clocks, ...) render on iOS
// from the same .ae source as desktop. UIView is already top-left/y-down, so
// no isFlipped is needed; the command buffer's y-down coords replay directly.
// ===========================================================================

typedef enum {
    CANVAS_BEGIN_PATH,
    CANVAS_MOVE_TO,
    CANVAS_LINE_TO,
    CANVAS_STROKE,
    CANVAS_FILL_RECT,
    CANVAS_CLEAR,
    CANVAS_ARC,
    CANVAS_CLOSE_PATH,
    CANVAS_FILL,
    CANVAS_FILL_TEXT,
    CANVAS_STROKE_TEXT,   /* SVG stroke on <text>: outline over the fill */
    CANVAS_DRAW_IMAGE,
    CANVAS_FILL_LINEAR,
    CANVAS_FILL_RADIAL,
    CANVAS_CLIP_RECT,
    /* True group opacity: composite everything between BEGIN and END
       into one transparency layer, then paint that layer ONCE at the
       group alpha, so overlapping children do not double-darken.
       GTK4 has had it via cairo_push_group since the feature landed and
       win32 gained it later; this backend's pair stayed empty stubs,
       which is the same defect the win32 comment records for mememe.svg
       (a <g opacity="0.5"> of three overlapping strokes).
       Appended at the END: the values are positional. */
    CANVAS_GROUP_BEGIN, CANVAS_GROUP_END,
    CANVAS_RESET_CLIP,
    /* Intersect the clip with the current path (vg clip-path), consuming
       it; iw = 1 for even-odd. Scoped like CLIP_RECT: the enclosing group's
       END restores the gstate it saved, which drops it. */
    CANVAS_CLIP_PATH,
    /* Image smoothing for the DRAW_IMAGEs after it: x = 1 smoothed (the
       default), 0 nearest (vg image_rendering "pixelated"). State, like the
       web canvas's imageSmoothingEnabled; appended, the values are positional. */
    CANVAS_IMAGE_SMOOTHING
} CanvasCmdType;

typedef struct {
    CanvasCmdType type;
    double x, y;
    double r, g, b, a;
    double w, h;
    double a0, a1;   // ARC start/end angle
    char* text;     // FILL_TEXT string (owned)
    unsigned char* pixels;  // DRAW_IMAGE RGBA8888 buffer (owned)
    int pixels_borrowed;    // 1 = caller's buffer, NOT ours to free
    int iw, ih;     // DRAW_IMAGE pixel dims
    double gx1, gy1, gx2, gy2, gr, gfx, gfy;  // gradient geometry
    double grad_line_width;  // 0 → fill; >0 → stroke at this width
    int grad_extend;         // SVG spreadMethod: 0=pad, 1=reflect, 2=repeat
    /* The ELLIPSE a gradientTransform (or a non-square objectBoundingBox)
       produces: semi-axes and tilt. gr keeps the old scalar answer, so a
       command with grx == 0 renders exactly as it always did. */
    double grx, gry, grot;
    char* font_family;       /* owned; raw CSS stack, NULL when unset */
    int n_stops;
    double* stop_off;   // owned: offsets
    double* stop_rgba;  // owned: n_stops*4 colour comps
} CanvasCmd;

typedef struct {
    CanvasCmd* cmds;
    int count;
    int capacity;
    int widget_handle;
    AeClosure* on_move;    // pointer-move hook (canvas-local x,y); null = none
    AeClosure* on_click;   // press   (canvas-local x,y)
    AeClosure* on_release; // release (canvas-local x,y) — completes a drag
    AeClosure* on_right_click;  // secondary click / long press (x,y)
    AeClosure* on_double_click; // double tap (x,y)
    AeClosure* on_key;     // key-down (key name: "Left", "a", "space", …)
    AeClosure* on_key_release; // key-up (same key names; driver-driven for now)
    AeClosure* on_resize;  // allocation change (w,h) — vg re-maps its viewBox
    AeClosure* on_scroll;  // wheel / two-finger scroll (dx,dy); see scrollWheel:
    AeClosure* on_text;    // committed text (UIKeyInput insertText:), canvas_on_text
    AeClosure* on_right_press;   // a pointer's secondary button down (x,y)
    AeClosure* on_right_release; // and up
    AeClosure* on_pointer_delta; // relative motion (dx,dy): a hover, a drag, or GCMouse while locked
    int captured;          // 1 while the scene holds the pointer locked
    int waits_focus;       // doesn't take the keyboard when shown
    double hover_x, hover_y;
    int hover_known;
    int last_w, last_h;    // on_resize fires on CHANGE only, never per-frame
    double* paint_clip_rects;
    int paint_clip_count;
    int paint_clip_capacity;
    // Last-paint metrics for GET /canvas/{id}/debug — the compositor
    // instrumentation. `area` is the summed clip-rect area when the paint
    // was clipped, else the whole allocation, matching gtk4 and win32.
    int last_paint_w, last_paint_h;
    int last_paint_area, last_paint_count;
    // Cumulative full/clipped repaint counts and the last clipped paint's
    // summed area, matching gtk4 and win32 so the Stage-2.5 clip regression
    // reads the same numbers on all three backends.
    int paint_full_count, paint_clip_count_total, last_clip_area;
    int created_w, created_h;  // natural size at creation (for headless snapshot)
    // The canvas rendered offscreen, kept between reads: read_pixel and
    // write_png share it, so a grid of reads renders the canvas once. Valid
    // while the canvas is as it was when rendered: same command count, same
    // `gen` (bumped by clear and redraw, the changes other than appending a
    // command, which moves the count) and size.
    CGContextRef rb_ctx;
    int rb_w, rb_h, rb_count;
    unsigned long rb_gen, gen;
    int gone;              // its view is retired: nothing here is any use
} CanvasState;
static NSRecursiveLock* canvas_rb_lock(void);   // guards the readback bitmaps (below)

static CanvasState* canvas_states = NULL;
static int canvas_state_count = 0;
static int canvas_state_capacity = 0;

extern double floatarr_get_raw(void* arr, int i);

static CanvasState* get_canvas_state(int canvas_id) {
    if (canvas_id < 1 || canvas_id > canvas_state_count) return NULL;
    // An app may hold on to the id of a canvas it took away.
    if (canvas_states[canvas_id - 1].gone) return NULL;
    return &canvas_states[canvas_id - 1];
}

// What one command owns: its text and font stack, its image buffer (unless it
// is borrowed: #102, that one is the caller's) and its gradient stops.
static void canvas_cmd_free(CanvasCmd* c) {
    free(c->text);        c->text = NULL;
    free(c->font_family); c->font_family = NULL;
    if (!c->pixels_borrowed) free(c->pixels);
    c->pixels = NULL;
    free(c->stop_off);    c->stop_off = NULL;
    free(c->stop_rgba);   c->stop_rgba = NULL;
}

static void canvas_add_cmd(int canvas_id, CanvasCmd cmd) {
    CanvasState* cs = get_canvas_state(canvas_id);
    if (!cs) { canvas_cmd_free(&cmd); return; }
    if (cs->count >= cs->capacity) {
        cs->capacity = cs->capacity == 0 ? 64 : cs->capacity * 2;
        cs->cmds = realloc(cs->cmds, sizeof(CanvasCmd) * cs->capacity);
    }
    cs->cmds[cs->count++] = cmd;
}

static void canvas_apply_paint_clip(CGContextRef cg, CanvasState* cs) {
    if (!cg || !cs || cs->paint_clip_count <= 0) return;
    CGContextBeginPath(cg);
    for (int i = 0; i < cs->paint_clip_count; i++) {
        double* r = &cs->paint_clip_rects[i * 4];
        if (r[2] > 0.0 && r[3] > 0.0) {
            CGContextAddRect(cg, CGRectMake(r[0], r[1], r[2], r[3]));
        }
    }
    CGContextClip(cg);
}

/* SVG spreadMethod on CoreGraphics.
   CGGradient has no reflect/repeat: kCGGradientDrawsBefore/AfterEndLocation is
   pad and nothing else, so `extend` was dropped here and every gradient
   rendered as pad -- reflect and repeat silently wrong, while GTK4 (cairo
   CAIRO_EXTEND_*) and win32 both honoured them.

   The fix is to stop asking the gradient to tile and hand it a stop list that
   ALREADY covers the tiles. Given `reps` copies either side of the original
   band, build stops across [-reps, 1+reps] in gradient-parameter space and
   renormalise to 0..1; the caller then stretches the axis (or the radius) by
   the same factor, so tile k lands exactly where the k-th repeat belongs.
   Reflect mirrors odd tiles, which is the whole difference between the two
   modes. Offsets are clamped and kept non-decreasing: CGGradient requires a
   monotonic location array and silently misdraws otherwise.

   Returns the new stop count, or 0 to fall back to the plain path. */
static int aeui_expand_gradient_stops(const CanvasCmd* c, int reps, int reflect,
                                      CGFloat** out_comps, CGFloat** out_locs) {
    int n = c->n_stops;
    if (n <= 0 || reps < 1) return 0;
    int tiles = 2 * reps + 1;
    int total = tiles * n;
    CGFloat* comps = (CGFloat*)malloc(sizeof(CGFloat) * total * 4);
    CGFloat* locs  = (CGFloat*)malloc(sizeof(CGFloat) * total);
    if (!comps || !locs) { free(comps); free(locs); return 0; }
    double span = (double)tiles;
    int w = 0;
    double prev = 0.0;
    for (int t = -reps; t <= reps; t++) {
        int mirrored = reflect && ((t & 1) != 0);
        for (int k = 0; k < n; k++) {
            int si = mirrored ? (n - 1 - k) : k;
            double off = c->stop_off[si];
            if (mirrored) off = 1.0 - off;
            double u = ((double)(t + reps) + off) / span;
            if (u < 0.0) u = 0.0;
            if (u > 1.0) u = 1.0;
            if (u < prev) u = prev;      // CGGradient needs non-decreasing
            prev = u;
            locs[w] = (CGFloat)u;
            comps[w*4+0] = c->stop_rgba[si*4+0];
            comps[w*4+1] = c->stop_rgba[si*4+1];
            comps[w*4+2] = c->stop_rgba[si*4+2];
            comps[w*4+3] = c->stop_rgba[si*4+3];
            w++;
        }
    }
    *out_comps = comps; *out_locs = locs;
    return w;
}

// Resolve a CSS font stack to a UIFont — the UIKit twin of the AppKit
// aeui_resolve_font. font-family is a prioritised list: walk it and take the
// first face UIKit can instantiate, mapping the generic CSS families.
static UIFont* aeui_resolve_font(double size, const char* stack) {
    CGFloat sz = (size > 0 ? size : 16.0);
    if (stack && stack[0]) {
        NSString* all = [NSString stringWithUTF8String:stack];
        for (NSString* raw in [all componentsSeparatedByString:@","]) {
            NSString* name = [raw stringByTrimmingCharactersInSet:
                [NSCharacterSet characterSetWithCharactersInString:@" \t'\""]];
            if ([name length] == 0) continue;
            NSString* lower = [name lowercaseString];
            if ([lower isEqualToString:@"serif"])
                return [UIFont fontWithName:@"TimesNewRomanPSMT" size:sz]
                       ?: [UIFont fontWithName:@"Times New Roman" size:sz]
                       ?: [UIFont systemFontOfSize:sz];
            if ([lower isEqualToString:@"sans-serif"])
                return [UIFont fontWithName:@"Helvetica" size:sz]
                       ?: [UIFont systemFontOfSize:sz];
            if ([lower isEqualToString:@"monospace"])
                return [UIFont fontWithName:@"Menlo" size:sz]
                       ?: [UIFont fontWithName:@"Courier" size:sz]
                       ?: [UIFont monospacedSystemFontOfSize:sz weight:UIFontWeightRegular];
            if ([lower isEqualToString:@"cursive"] ||
                [lower isEqualToString:@"fantasy"])
                return [UIFont systemFontOfSize:sz];
            UIFont* f = [UIFont fontWithName:name size:sz];
            if (f) return f;
        }
    }
    return [UIFont systemFontOfSize:sz];
}

static UIFont* aeui_metrics_font(double size) {
    return [UIFont systemFontOfSize:(size > 0 ? size : 16.0)];
}

@interface AetherCanvasView : UIView
@property (assign) int canvasId;
@property (assign) CGSize aeuiLastSize;
@property (assign) int aeuiPressesDown;   // hardware keys held: text then came from a press
@property (assign) BOOL aeuiFocusable;   // set_focusable: a canvas drawn as a control takes the keyboard focus
@property (assign) BOOL aeuiSecondaryDown; // the touch in progress is a pointer's secondary button
@end

/* Whether [start, end) blends a group with what is under it. The range is then
   drawn apart and laid down whole, so "under it" is what the canvas has drawn,
   on screen as in a pixel read, and never what the view stands on. */
static int canvas_range_blends(CanvasState* cs, int start, int end) {
    for (int i = start; i < end; i++)
        if (cs->cmds[i].type == CANVAS_GROUP_END && cs->cmds[i].iw != AEUI_BLEND_NORMAL) return 1;
    return 0;
}

static CGBlendMode canvas_cg_blend(int mode) {
    /* Core Graphics has the W3C's order but for these two. */
    if (mode == AEUI_BLEND_HARD_LIGHT) return kCGBlendModeHardLight;
    if (mode == AEUI_BLEND_SOFT_LIGHT) return kCGBlendModeSoftLight;
    return (CGBlendMode)(kCGBlendModeNormal + mode);
}

static void canvas_replay_range(CGContextRef cg, CanvasState* cs,
                                int start, int end) {
    if (!cg || !cs) return;
    if (start < 0) start = 0;
    if (end > cs->count) end = cs->count;
    {
    /* INVARIANT: every CGContextSaveGState here has exactly one matching
       restore, and CANVAS_RESET_CLIP restores/re-saves in place. CoreGraphics
       has no reset-clip call, so the pairing IS the mechanism. */
    /* Smoothing in force where this range begins: a partial replay starts
       after the command that set it. */
    int smooth = 1;
    for (int j = start - 1; j >= 0; j--) {
        if (cs->cmds[j].type == CANVAS_IMAGE_SMOOTHING) { smooth = cs->cmds[j].x != 0.0; break; }
    }
    int open = 0;   /* groups the range has begun and not ended */
    int apart = canvas_range_blends(cs, start, end);
    if (apart) CGContextBeginTransparencyLayer(cg, NULL);
    CGContextSaveGState(cg);
    for (int i = start; i < end; i++) {
        CanvasCmd* c = &cs->cmds[i];
        switch (c->type) {
            case CANVAS_IMAGE_SMOOTHING:
                smooth = c->x != 0.0;
                break;
            case CANVAS_BEGIN_PATH:
                CGContextBeginPath(cg);
                break;
            case CANVAS_MOVE_TO:
                CGContextMoveToPoint(cg, c->x, c->y);
                break;
            case CANVAS_LINE_TO:
                CGContextAddLineToPoint(cg, c->x, c->y);
                break;
            case CANVAS_STROKE: {
                CGContextSetRGBStrokeColor(cg, c->r, c->g, c->b, c->a);
                CGContextSetLineWidth(cg, c->x);  // line_width stored in x
                // cap/join ride in iw/ih (0=butt/miter 1=round 2=square/
                // bevel — ui.canvas_stroke_cj's contract). These were
                // HARDCODED round, which the stroker suite's cross-renderer
                // pixel gate caught the first time macOS pixels were real:
                // a round-capped native stroke vs a butt/miter geometric
                // outline agreed on only 77% of samples.
                CGLineCap lc = kCGLineCapButt;
                if (c->iw == 1) lc = kCGLineCapRound;
                if (c->iw == 2) lc = kCGLineCapSquare;
                CGLineJoin lj = kCGLineJoinMiter;
                if (c->ih == 1) lj = kCGLineJoinRound;
                if (c->ih == 2) lj = kCGLineJoinBevel;
                CGContextSetLineCap(cg, lc);
                CGContextSetLineJoin(cg, lj);
                CGContextStrokePath(cg);
                break;
            }
            case CANVAS_GROUP_BEGIN: {
                /* CoreGraphics applies a transparency layer's alpha from the
                   gstate AT BEGIN, but the alpha only arrives with the END
                   command. The buffer is fully built before replay, so look
                   ahead for the matching END and set it now. Depth-counted:
                   a nested group's END must not be mistaken for this one's. */
                double ga = 1.0;
                int gm = AEUI_BLEND_NORMAL;
                int depth = 1;
                for (int j = i + 1; j < end; j++) {
                    if (cs->cmds[j].type == CANVAS_GROUP_BEGIN) depth++;
                    else if (cs->cmds[j].type == CANVAS_GROUP_END) {
                        depth--;
                        if (depth == 0) { ga = cs->cmds[j].x; gm = cs->cmds[j].iw; break; }
                    }
                }
                CGContextSaveGState(cg);
                CGContextSetAlpha(cg, ga);
                CGContextSetBlendMode(cg, canvas_cg_blend(gm));   /* as the alpha: the layer's, not its items' */
                CGContextBeginTransparencyLayer(cg, NULL);
                CGContextSaveGState(cg);
                open++;
                break;
            }
            case CANVAS_GROUP_END:
                /* The alpha was applied at BEGIN; ending the layer composites
                   it once, which is the whole point -- painting each child at
                   the group alpha instead makes overlaps double-darken. */
                if (open <= 0) break;
                open--;
                CGContextRestoreGState(cg);
                CGContextEndTransparencyLayer(cg);
                CGContextRestoreGState(cg);
                break;
            case CANVAS_CLIP_RECT:
                // Intersects the current clip and persists until the scope
                // ends or CANVAS_RESET_CLIP drops it (SVG overflow:hidden).
                CGContextClipToRect(cg, CGRectMake(c->x, c->y, c->w, c->h));
                break;
            case CANVAS_CLIP_PATH:
                if (c->iw) CGContextEOClip(cg);
                else       CGContextClip(cg);
                break;
            case CANVAS_RESET_CLIP:
                // Drop every clip added since this compositing scope began.
                // CoreGraphics cannot widen a clip, so the saved baseline is
                // the only way back; re-save so the next reset still works.
                CGContextRestoreGState(cg);
                CGContextSaveGState(cg);
                break;
            case CANVAS_FILL_RECT:
                CGContextSetRGBFillColor(cg, c->r, c->g, c->b, c->a);
                CGContextFillRect(cg, CGRectMake(c->x, c->y, c->w, c->h));
                break;
            case CANVAS_ARC:
                // CGContextAddArc appends to the current path. w = radius,
                // a0/a1 = start/end angle. clockwise=0 to match cairo's
                // positive-angle direction on a flipped (isFlipped) view.
                CGContextAddArc(cg, c->x, c->y, c->w, c->a0, c->a1, 0);
                break;
            case CANVAS_CLOSE_PATH:
                CGContextClosePath(cg);
                break;
            case CANVAS_FILL:
                CGContextSetRGBFillColor(cg, c->r, c->g, c->b, c->a);
                /* SVG fill-rule; iw carries 1 for evenodd. CoreGraphics has
                   a separate entry point rather than a mode flag. */
                if (c->iw) CGContextEOFillPath(cg);
                else       CGContextFillPath(cg);
                break;
            case CANVAS_STROKE_TEXT: {
                /* SVG stroke on <text>. Was a no-op here, so a glyph whose
                   visible colour comes from its STROKE rendered as the bare
                   fill -- bloglines.svg is <text stroke="white"> with no
                   fill, which takes SVG's default BLACK and came out a solid
                   black B where librsvg draws a white one.

                   AppKit has no "stroke this string" call, but the text
                   attributes do: a POSITIVE NSStrokeWidthAttributeName means
                   stroke-only (negative would mean fill AND stroke). It is
                   expressed as a PERCENTAGE OF FONT SIZE, not points, hence
                   the conversion. Emitted after the fill for the same run, so
                   the outline sits on top -- matching GTK4's
                   cairo_text_path + stroke. */
                if (c->text && c->w > 0) {
                    NSString* s2 = [NSString stringWithUTF8String:c->text];
                    UIColor* col = [UIColor colorWithRed:c->r green:c->g
                                                    blue:c->b alpha:c->a];
                    UIFont* font = aeui_resolve_font(c->w, c->font_family);
                    double pct = (c->h / c->w) * 100.0;
                    if (pct <= 0.0) pct = 1.0;
                    NSDictionary* attrs = @{
                        NSFontAttributeName: font,
                        NSStrokeColorAttributeName: col,
                        NSForegroundColorAttributeName: [UIColor clearColor],
                        NSStrokeWidthAttributeName: @(pct)
                    };
                    CGFloat ascent = [font ascender];
                    CGContextSaveGState(cg);
                    CGContextTranslateCTM(cg, c->x, c->y);
                    if (c->a0 != 0.0) CGContextRotateCTM(cg, c->a0 * M_PI / 180.0);
                    [s2 drawAtPoint:CGPointMake(0, -ascent) withAttributes:attrs];
                    CGContextRestoreGState(cg);
                }
                break;
            }
            case CANVAS_FILL_TEXT: {
                if (c->text) {
                    NSString* s = [NSString stringWithUTF8String:c->text];
                    UIColor* col = [UIColor colorWithRed:c->r green:c->g
                                                    blue:c->b alpha:c->a];
                    UIFont* font = aeui_resolve_font(c->w, c->font_family);
                    NSDictionary* attrs = @{
                        NSFontAttributeName: font,
                        NSForegroundColorAttributeName: col
                    };
                    // cairo's text origin is the baseline; NSString draws
                    // from the top-left, so offset up by the ascender.
                    CGFloat ascent = [font ascender];
                    CGContextSaveGState(cg);
                    CGContextTranslateCTM(cg, c->x, c->y);
                    if (c->a0 != 0.0) CGContextRotateCTM(cg, c->a0 * M_PI / 180.0);
                    [s drawAtPoint:CGPointMake(0, -ascent) withAttributes:attrs];
                    CGContextRestoreGState(cg);
                }
                break;
            }
            case CANVAS_DRAW_IMAGE: {
                if (c->pixels && c->iw > 0 && c->ih > 0) {
                    // RGBA8888, non-premultiplied — CoreGraphics can
                    // consume that directly via kCGImageAlphaLast.
                    CGColorSpaceRef cs2 = CGColorSpaceCreateDeviceRGB();
                    CGDataProviderRef prov = CGDataProviderCreateWithData(
                        NULL, c->pixels, c->iw * c->ih * 4, NULL);
                    CGImageRef img = CGImageCreate(
                        c->iw, c->ih, 8, 32, c->iw * 4, cs2,
                        kCGImageAlphaLast | kCGBitmapByteOrderDefault,
                        prov, NULL, false, kCGRenderingIntentDefault);
                    if (img) {
                        // Dest extent: w/h carry the SCALED size when the
                        // command came from draw_image_scaled (CGContext-
                        // DrawImage scales source to dest natively); zero
                        // means an unscaled draw_image — use pixel dims.
                        // This is what un-stubbed the "AppKit blits 1:1 for
                        // now" limitation: ebiten's set_scale presents a
                        // small logical framebuffer upscaled to the canvas,
                        // which rendered postage-stamp sized here.
                        double ddw = c->w > 0 ? c->w : (double)c->iw;
                        double ddh = c->h > 0 ? c->h : (double)c->ih;
                        // The view isFlipped (top-left origin), so draw
                        // into a rect at (x,y). CGContextDrawImage uses a
                        // bottom-left origin; flip the y within the rect.
                        CGContextSaveGState(cg);
                        CGContextTranslateCTM(cg, c->x, c->y + ddh);
                        CGContextScaleCTM(cg, 1.0, -1.0);
                        // image_rendering "pixelated": nearest, inside
                        // this draw's own save/restore.
                        if (!smooth) CGContextSetInterpolationQuality(cg, kCGInterpolationNone);
                        CGContextDrawImage(cg,
                            CGRectMake(0, 0, ddw, ddh), img);
                        CGContextRestoreGState(cg);
                        CGImageRelease(img);
                    }
                    CGDataProviderRelease(prov);
                    CGColorSpaceRelease(cs2);
                }
                break;
            }
            case CANVAS_FILL_LINEAR:
            case CANVAS_FILL_RADIAL: {
                // Axis/radius actually drawn: stretched when the stops were
                // pre-tiled for reflect/repeat, the originals otherwise.
                double gx1e = c->gx1, gy1e = c->gy1;
                double gx2e = c->gx2, gy2e = c->gy2;
                double gre  = c->gr;
                if (c->n_stops > 0) {
                    CGColorSpaceRef gcs = CGColorSpaceCreateDeviceRGB();
                    CGFloat* comps = NULL; CGFloat* locs = NULL;
                    int ncomp = 0;
                    /* reflect/repeat: pre-tile the stops and stretch the axis
                       by the same factor (see aeui_expand_gradient_stops).
                       `reps` only has to cover what is visible; the clip is
                       already the path being filled, so its bounding box in
                       gradient-parameter units is the honest bound. Clamped:
                       a degenerate axis would otherwise ask for a vast stop
                       array, and past a few hundred tiles nothing is
                       distinguishable anyway. */
                    if (c->grad_extend == 1 || c->grad_extend == 2) {
                        CGRect cb = CGContextGetClipBoundingBox(cg);
                        double reach;
                        if (c->type == CANVAS_FILL_LINEAR) {
                            double ax = c->gx2 - c->gx1, ay = c->gy2 - c->gy1;
                            double len2 = ax*ax + ay*ay;
                            reach = 2.0;
                            if (len2 > 1e-9) {
                                double worst = 0.0;
                                double xs[2] = { CGRectGetMinX(cb), CGRectGetMaxX(cb) };
                                double ys[2] = { CGRectGetMinY(cb), CGRectGetMaxY(cb) };
                                for (int qi = 0; qi < 2; qi++)
                                    for (int qj = 0; qj < 2; qj++) {
                                        double t = ((xs[qi] - c->gx1) * ax
                                                  + (ys[qj] - c->gy1) * ay) / len2;
                                        double d = (t < 0.0) ? -t : (t > 1.0 ? t - 1.0 : 0.0);
                                        if (d > worst) worst = d;
                                    }
                                reach = worst;
                            }
                        } else {
                            double r = c->gr > 0.0 ? c->gr : 1.0;
                            double dx = fmax(fabs(CGRectGetMinX(cb) - c->gx1),
                                             fabs(CGRectGetMaxX(cb) - c->gx1));
                            double dy = fmax(fabs(CGRectGetMinY(cb) - c->gy1),
                                             fabs(CGRectGetMaxY(cb) - c->gy1));
                            reach = sqrt(dx*dx + dy*dy) / r;
                        }
                        int reps = (int)ceil(reach) + 1;
                        if (reps < 1) reps = 1;
                        if (reps > 64) reps = 64;
                        ncomp = aeui_expand_gradient_stops(c, reps,
                                    c->grad_extend == 1, &comps, &locs);
                        if (ncomp > 0) {
                            double span = 2.0 * reps + 1.0;
                            if (c->type == CANVAS_FILL_LINEAR) {
                                double ax = c->gx2 - c->gx1, ay = c->gy2 - c->gy1;
                                gx1e = c->gx1 - ax * reps;
                                gy1e = c->gy1 - ay * reps;
                                gx2e = c->gx1 + ax * (reps + 1);
                                gy2e = c->gy1 + ay * (reps + 1);
                            } else {
                                gre = c->gr * span;
                            }
                        }
                    }
                    if (ncomp <= 0) {
                        comps = (CGFloat*)malloc(sizeof(CGFloat) * c->n_stops * 4);
                        locs  = (CGFloat*)malloc(sizeof(CGFloat) * c->n_stops);
                        for (int si = 0; si < c->n_stops; si++) {
                            comps[si*4+0] = c->stop_rgba[si*4+0];
                            comps[si*4+1] = c->stop_rgba[si*4+1];
                            comps[si*4+2] = c->stop_rgba[si*4+2];
                            comps[si*4+3] = c->stop_rgba[si*4+3];
                            locs[si] = c->stop_off[si];
                        }
                        ncomp = c->n_stops;
                    }
                    CGGradientRef grad = CGGradientCreateWithColorComponents(
                        gcs, comps, locs, ncomp);
                    if (grad) {
                        // Clip to the current path (or its stroked
                        // outline for a gradient stroke), then draw.
                        CGContextSaveGState(cg);
                        if (c->grad_line_width > 0) {
                            CGContextSetLineWidth(cg, c->grad_line_width);
                            CGContextSetLineCap(cg, kCGLineCapRound);
                            CGContextSetLineJoin(cg, kCGLineJoinRound);
                            CGContextReplacePathWithStrokedPath(cg);
                        }
                        CGContextClip(cg);  // uses current path as clip
                        if (c->type == CANVAS_FILL_LINEAR) {
                            CGContextDrawLinearGradient(cg, grad,
                                CGPointMake(gx1e, gy1e),
                                CGPointMake(gx2e, gy2e),
                                kCGGradientDrawsBeforeStartLocation |
                                kCGGradientDrawsAfterEndLocation);
                        } else if (c->grx > 0 && c->gry > 0 &&
                                   (fabs(c->grx - c->gry) > 0.01 ||
                                    fabs(c->grot) > 0.01)) {
                            /* A TRUE ELLIPSE. CGContextDrawRadialGradient
                               only draws circles, but the CTM is ours to
                               bend: translate to the centre, rotate by the
                               tilt, scale the axes, then draw a UNIT circle
                               in that space. Already inside a
                               SaveGState/RestoreGState pair, so the CTM
                               change cannot leak.

                               The focal point is transformed the same way --
                               per axis, de-rotated first -- because it lives
                               in the same space. Collapsing it to one
                               distance is only right for a circle and cost
                               intertwingly.svg +2.90 when GTK4 landed. */
                            double fdx = c->gfx - c->gx1;
                            double fdy = c->gfy - c->gy1;
                            if (fabs(c->grot) > 0.01) {
                                double a = -c->grot * M_PI / 180.0;
                                double ca = cos(a), sa = sin(a);
                                double tx = fdx * ca - fdy * sa;
                                double ty = fdx * sa + fdy * ca;
                                fdx = tx; fdy = ty;
                            }
                            CGContextTranslateCTM(cg, c->gx1, c->gy1);
                            if (fabs(c->grot) > 0.01)
                                CGContextRotateCTM(cg, c->grot * M_PI / 180.0);
                            CGContextScaleCTM(cg, c->grx, c->gry);
                            CGContextDrawRadialGradient(cg, grad,
                                CGPointMake(fdx / c->grx, fdy / c->gry), 0,
                                CGPointMake(0, 0),
                                (c->gr > 0.0) ? (gre / c->gr) : 1.0,
                                kCGGradientDrawsBeforeStartLocation |
                                kCGGradientDrawsAfterEndLocation);
                        } else {
                            CGContextDrawRadialGradient(cg, grad,
                                CGPointMake(c->gfx, c->gfy), 0,
                                CGPointMake(c->gx1, c->gy1), gre,
                                kCGGradientDrawsBeforeStartLocation |
                                kCGGradientDrawsAfterEndLocation);
                        }
                        CGContextRestoreGState(cg);
                        CGGradientRelease(grad);
                    }
                    free(comps);
                    free(locs);
                    CGColorSpaceRelease(gcs);
                }
                break;
            }
            case CANVAS_CLEAR:
                break;
        }
    }
    /* A range that stops inside a group (a backdrop taken while one is being
       drawn) shows what the group has so far. */
    for (; open > 0; open--) {
        CGContextRestoreGState(cg);
        CGContextEndTransparencyLayer(cg);
        CGContextRestoreGState(cg);
    }
    CGContextRestoreGState(cg);
    if (apart) CGContextEndTransparencyLayer(cg);
    }
}

static void canvas_replay(CGContextRef cg, CanvasState* cs) {
    if (!cs) return;
    canvas_replay_range(cg, cs, 0, cs->count);
}

// How many commands the buffer currently holds. Bracket a piece of drawing
// with two reads and the difference is that drawing's contiguous slice.
int aether_ui_canvas_cmd_count_impl(int canvas_id) {
    CanvasState* cs = get_canvas_state(canvas_id);
    return cs ? cs->count : -1;
}


int aether_ui_canvas_render_range_rgba_impl(int canvas_id, int start, int end,
                                            double ox, double oy,
                                            int width, int height,
                                            unsigned char* out, int out_len) {
    CanvasState* cs = get_canvas_state(canvas_id);
    if (!cs || !out || width <= 0 || height <= 0) return 0;
    int need = width * height * 4;
    if (out_len < need) return 0;

    CGColorSpaceRef cspace = CGColorSpaceCreateDeviceRGB();
    CGContextRef cg = CGBitmapContextCreate(
        NULL, (size_t)width, (size_t)height, 8, 0, cspace,
        kCGImageAlphaPremultipliedLast | kCGBitmapByteOrder32Big);
    CGColorSpaceRelease(cspace);
    if (!cg) return 0;

    CGContextTranslateCTM(cg, 0, height);
    CGContextScaleCTM(cg, 1.0, -1.0);
    CGContextTranslateCTM(cg, -ox, -oy);

    UIGraphicsPushContext(cg);
    canvas_replay_range(cg, cs, start, end);
    UIGraphicsPopContext();

    unsigned char* data = (unsigned char*)CGBitmapContextGetData(cg);
    size_t stride = CGBitmapContextGetBytesPerRow(cg);
    if (!data) { CGContextRelease(cg); return 0; }
    for (int y = 0; y < height; y++) {
        unsigned char* row = data + (size_t)y * stride;
        unsigned char* dst = out + (size_t)y * width * 4;
        for (int x = 0; x < width; x++) {
            unsigned int r = row[x * 4 + 0];
            unsigned int g = row[x * 4 + 1];
            unsigned int b = row[x * 4 + 2];
            unsigned int a = row[x * 4 + 3];
            if (a != 0 && a != 255) {
                r = (r * 255 + a / 2) / a;
                g = (g * 255 + a / 2) / a;
                b = (b * 255 + a / 2) / a;
                if (r > 255) r = 255;
                if (g > 255) g = 255;
                if (b > 255) b = 255;
            }
            dst[x * 4 + 0] = (unsigned char)r;
            dst[x * 4 + 1] = (unsigned char)g;
            dst[x * 4 + 2] = (unsigned char)b;
            dst[x * 4 + 3] = (unsigned char)a;
        }
    }
    CGContextRelease(cg);
    return need;
}

@implementation AetherCanvasView
- (void)drawRect:(CGRect)rect {
    CGContextRef cg = UIGraphicsGetCurrentContext();
    CanvasState* cs = get_canvas_state(self.canvasId);
    if (!cg) return;
    if (cs) {
        CGRect b = self.bounds;
        int pw = (int)(b.size.width + 0.5), ph = (int)(b.size.height + 0.5);
        double a = 0.0;
        for (int i = 0; i < cs->paint_clip_count; i++) {
            double* r = &cs->paint_clip_rects[i * 4];
            if (r[2] > 0.0 && r[3] > 0.0) a += r[2] * r[3];
        }
        cs->last_paint_w = pw;
        cs->last_paint_h = ph;
        cs->last_paint_count = cs->count;
        if (cs->paint_clip_count > 0) {
            cs->last_clip_area = (int)(a + 0.5);
            cs->last_paint_area = cs->last_clip_area;
            cs->paint_clip_count_total++;
        } else {
            cs->last_clip_area = 0;
            cs->last_paint_area = pw * ph;
            cs->paint_full_count++;
        }
    }
    // The drawRect context is already the current UIKit context, so text draws
    // correctly without an explicit push here.
    //
    // Start from transparent, every time (inside the paint clip when there is
    // one, so the pixels outside it -- which canvas_redraw did not invalidate
    // -- keep the last frame). The canvas is non-opaque (see canvas_create);
    // without this a command buffer that does not cover the whole view (a vg
    // scene re-mapped to a narrower allocation paints a smaller backdrop) left
    // the previous frame showing around it: on an iPhone, rubiks_cube's first,
    // unscaled frame peeked out below the re-mapped one, since the backing
    // store is reused between draws.
    if (cs && cs->paint_clip_count > 0) {
        CGContextSaveGState(cg);
        canvas_apply_paint_clip(cg, cs);
        CGContextClearRect(cg, rect);
        canvas_replay(cg, cs);
        CGContextRestoreGState(cg);
        cs->paint_clip_count = 0;
    } else {
        CGContextClearRect(cg, rect);
        canvas_replay(cg, cs);
    }
}

// Touch → the same press/move/release closures the AppKit mouse path drives.
// locationInView is already canvas coords (top-left origin, y down).
- (void)fireTouch:(NSSet<UITouch*>*)touches closure:(AeClosure*)c {
    if (!c || !c->fn) return;
    UITouch* t = touches.anyObject;
    if (!t) return;
    CGPoint p = [t locationInView:self];
    ((void(*)(void*, double, double))c->fn)(c->env, p.x, p.y);
}
- (void)touchesBegan:(NSSet<UITouch*>*)touches withEvent:(UIEvent*)event {
    CanvasState* cs = get_canvas_state(self.canvasId);
    if (!cs) return;
    // A pointer's secondary button (iPadOS trackpad or mouse): held, as a
    // desktop's right button is (a game's aim). Not a primary press.
    if (@available(iOS 13.4, *)) {
        if (event.buttonMask & UIEventButtonMaskSecondary) {
            self.aeuiSecondaryDown = YES;
            [self fireTouch:touches closure:cs->on_right_press];
            return;
        }
    }
    // A canvas that hears keys takes the keyboard when touched, as a click
    // focuses one on the desktop backends.
    if ((cs->on_key || cs->on_key_release) && !self.isFirstResponder) [self becomeFirstResponder];
    [self fireTouch:touches closure:cs->on_click];
    // A double tap is the touch double click: UIKit counts taps (the second
    // tap of a pair carries tapCount 2), as AppKit counts clicks.
    UITouch* t = touches.anyObject;
    if (t && t.tapCount == 2) [self fireTouch:touches closure:cs->on_double_click];
}

// The right click: a secondary click from a pointer (iPadOS trackpad/mouse),
// or a long press, the touch spelling of the same request. Both recognisers
// leave the touches to the press/move/release path (cancelsTouchesInView NO).
- (void)aeuiSecondary:(UIGestureRecognizer*)g {
    if (g.state != UIGestureRecognizerStateEnded
        && g.state != UIGestureRecognizerStateBegan) return;
    // A long press fires once, as it begins; a secondary tap as it ends.
    if ([g isKindOfClass:[UILongPressGestureRecognizer class]]
        && g.state != UIGestureRecognizerStateBegan) return;
    if ([g isKindOfClass:[UITapGestureRecognizer class]]
        && g.state != UIGestureRecognizerStateEnded) return;
    CanvasState* cs = get_canvas_state(self.canvasId);
    if (!cs || !cs->on_right_click || !cs->on_right_click->fn) return;
    CGPoint p = [g locationInView:self];
    ((void(*)(void*, double, double))cs->on_right_click->fn)(cs->on_right_click->env, p.x, p.y);
}
- (void)touchesMoved:(NSSet<UITouch*>*)touches withEvent:(UIEvent*)event {
    (void)event;
    CanvasState* cs = get_canvas_state(self.canvasId);
    if (!cs) return;
    UITouch* t = touches.anyObject;
    if (t && cs->on_pointer_delta && cs->on_pointer_delta->fn) {
        CGPoint a = [t previousLocationInView:self], b = [t locationInView:self];
        if (a.x != b.x || a.y != b.y)
            ((void(*)(void*, double, double))cs->on_pointer_delta->fn)(cs->on_pointer_delta->env, b.x - a.x, b.y - a.y);
        cs = get_canvas_state(self.canvasId);
    }
    if (cs) [self fireTouch:touches closure:cs->on_move];
}
- (void)touchesEnded:(NSSet<UITouch*>*)touches withEvent:(UIEvent*)event {
    (void)event;
    CanvasState* cs = get_canvas_state(self.canvasId);
    if (!cs) return;
    if (self.aeuiSecondaryDown) {
        self.aeuiSecondaryDown = NO;
        [self fireTouch:touches closure:cs->on_right_release];
        return;
    }
    [self fireTouch:touches closure:cs->on_release];
}
- (void)touchesCancelled:(NSSet<UITouch*>*)touches withEvent:(UIEvent*)event {
    [self touchesEnded:touches withEvent:event];
}

// A pointer moving over the canvas with no button down (iPadOS): its
// movement as deltas, as a desktop's mouse-moved is.
- (void)aeuiHover:(UIGestureRecognizer*)g {
    CanvasState* cs = get_canvas_state(self.canvasId);
    if (!cs) return;
    CGPoint p = [g locationInView:self];
    if (g.state == UIGestureRecognizerStateChanged && cs->hover_known
        && cs->on_pointer_delta && cs->on_pointer_delta->fn
        && (p.x != cs->hover_x || p.y != cs->hover_y))
        ((void(*)(void*, double, double))cs->on_pointer_delta->fn)(cs->on_pointer_delta->env,
                                                                    p.x - cs->hover_x, p.y - cs->hover_y);
    cs = get_canvas_state(self.canvasId);
    if (!cs) return;
    cs->hover_x = p.x; cs->hover_y = p.y;
    cs->hover_known = g.state == UIGestureRecognizerStateBegan || g.state == UIGestureRecognizerStateChanged;
}

// on_resize on a real allocation change — the vg scene re-maps its viewBox.
- (void)layoutSubviews {
    [super layoutSubviews];
    CGSize sz = self.bounds.size;
    if ((int)lround(sz.width) == (int)lround(self.aeuiLastSize.width)
        && (int)lround(sz.height) == (int)lround(self.aeuiLastSize.height)) return;
    self.aeuiLastSize = sz;
    CanvasState* cs = get_canvas_state(self.canvasId);
    if (!cs || !cs->on_resize || !cs->on_resize->fn) return;
    int w = (int)lround(sz.width), h = (int)lround(sz.height);
    if (w == cs->last_w && h == cs->last_h) return;
    cs->last_w = w; cs->last_h = h;
    AeClosure* c = cs->on_resize;
    dispatch_async(dispatch_get_main_queue(), ^{
        /* DOUBLES, as AppKit/GTK4 pass them (#94) and as the closures declare
           (vg.live's |rw: float, rh: float|). This used to pass intptr_t:
           on arm64 the ints go in x1/x2 while the closure reads d0/d1, so
           every vg scene re-mapped its viewBox to whatever stale floats sat
           in those registers -- on an iPhone the cube kept a 393x393 map in
           a 362x555 canvas (top-aligned, overflowing, never re-centred). */
        ((void(*)(void*, double, double))c->fn)(c->env, (double)w, (double)h);
    });
}

// Keys from a hardware keyboard (iPadOS, the simulator's): a canvas with a
// key handler is a responder, takes the keyboard when it joins a window (as
// GTK's grabs focus on map) or is touched, and hears each press and its
// release by the names the desktop backends give (aeui_press_key_name).
// A key it does not hear goes up the chain, to the window's handler.
- (BOOL)canBecomeFirstResponder {
    if (self.aeuiFocusable) return YES;
    CanvasState* cs = get_canvas_state(self.canvasId);
    return cs && (cs->on_key || cs->on_key_release || cs->on_text);
}
- (void)didMoveToWindow {
    [super didMoveToWindow];
    CanvasState* cs = get_canvas_state(self.canvasId);
    if (cs && cs->waits_focus) return;
    if (self.window && [self canBecomeFirstResponder]) [self becomeFirstResponder];
}
- (BOOL)aeuiPresses:(NSSet<UIPress*>*)presses closure:(AeClosure*)c {
    if (!c || !c->fn) return NO;
    BOOL handled = NO;
    if (@available(iOS 13.4, *)) {
        for (UIPress* press in presses) {
            char name[64];
            if (!aeui_press_key_name(press, name, sizeof(name))) continue;
            ((void(*)(void*, const char*))c->fn)(c->env, name);
            handled = YES;
        }
    }
    return handled;
}
- (void)pressesBegan:(NSSet<UIPress*>*)presses withEvent:(UIPressesEvent*)event {
    CanvasState* cs = get_canvas_state(self.canvasId);
    self.aeuiPressesDown += (int)[presses count];
    BOOL heard = cs && [self aeuiPresses:presses closure:cs->on_key];
    // A canvas taking text passes the press on as well: the text system
    // turns it into insertText: (with the layout and dead keys) only from
    // super's pressesBegan:.
    cs = get_canvas_state(self.canvasId);
    if (!heard || (cs && cs->on_text)) [super pressesBegan:presses withEvent:event];
}
- (void)pressesEnded:(NSSet<UIPress*>*)presses withEvent:(UIPressesEvent*)event {
    CanvasState* cs = get_canvas_state(self.canvasId);
    self.aeuiPressesDown -= (int)[presses count];
    if (self.aeuiPressesDown < 0) self.aeuiPressesDown = 0;
    BOOL heard = cs && [self aeuiPresses:presses closure:cs->on_key_release];
    cs = get_canvas_state(self.canvasId);
    if (!heard || (cs && cs->on_text)) [super pressesEnded:presses withEvent:event];
}
- (void)pressesCancelled:(NSSet<UIPress*>*)presses withEvent:(UIPressesEvent*)event {
    self.aeuiPressesDown -= (int)[presses count];
    if (self.aeuiPressesDown < 0) self.aeuiPressesDown = 0;
    [super pressesCancelled:presses withEvent:event];
}

// Text input (#214). While the canvas has a text handler it is a UIKeyInput,
// so the system's text input -- a hardware keyboard's layout and dead keys,
// the software keyboard, dictation -- inserts into it; without one it stays
// a plain responder, and taking the keyboard does not bring the software
// keyboard up over a game.
- (BOOL)conformsToProtocol:(Protocol*)protocol {
    if (protocol == @protocol(UIKeyInput) || protocol == @protocol(UITextInputTraits)) {
        CanvasState* cs = get_canvas_state(self.canvasId);
        return cs && cs->on_text;
    }
    return [super conformsToProtocol:protocol];
}
- (BOOL)hasText { return YES; }   // so a delete reaches deleteBackward
- (UITextAutocorrectionType)autocorrectionType { return UITextAutocorrectionTypeNo; }
- (UITextAutocapitalizationType)autocapitalizationType { return UITextAutocapitalizationTypeNone; }
- (UITextSpellCheckingType)spellCheckingType { return UITextSpellCheckingTypeNo; }
// A key the software keyboard sends as text or a delete is reported as the
// key too, as a hardware keyboard's press is (which pressesBegan: already did).
static void aeui_canvas_soft_key(int canvas_id, const char* name) {
    CanvasState* cs = get_canvas_state(canvas_id);
    if (!cs || !cs->on_key || !cs->on_key->fn) return;
    ((void(*)(void*, const char*))cs->on_key->fn)(cs->on_key->env, name);
}
- (void)insertText:(NSString*)text {
    CanvasState* cs = get_canvas_state(self.canvasId);
    if (!cs || !text) return;
    NSMutableString* clean = [NSMutableString string];
    __block BOOL newline = NO;
    [text enumerateSubstringsInRange:NSMakeRange(0, [text length])
                             options:NSStringEnumerationByComposedCharacterSequences
                          usingBlock:^(NSString* sub, NSRange r, NSRange er, BOOL* stop) {
        (void)r; (void)er; (void)stop;
        unichar c = [sub characterAtIndex:0];
        if (c == '\n' || c == '\r') { newline = YES; return; }
        if (c < 0x20 || c == 0x7F || (c >= 0xF700 && c <= 0xF8FF)) return;   // control, function keys
        [clean appendString:sub];
    }];
    if ([clean length] && cs->on_text && cs->on_text->fn)
        ((void(*)(void*, const char*))cs->on_text->fn)(cs->on_text->env, [clean UTF8String]);
    if (newline && self.aeuiPressesDown == 0) aeui_canvas_soft_key(self.canvasId, "Return");
}
- (void)deleteBackward {
    if (self.aeuiPressesDown == 0) aeui_canvas_soft_key(self.canvasId, "BackSpace");
}
@end

int aether_ui_canvas_create_impl(int width, int height) {
    AetherCanvasView* v = [[AetherCanvasView alloc]
        initWithFrame:CGRectMake(0, 0, width, height)];
    v.translatesAutoresizingMaskIntoConstraints = NO;
    v.contentMode = UIViewContentModeRedraw;   // re-run drawRect on resize
    // UIView is opaque by default, which promises drawRect fills every pixel;
    // a canvas only paints what its commands cover (NSView is non-opaque, so
    // the AppKit canvas never made that promise). Non-opaque, and drawRect
    // clears what it is about to repaint itself (within the paint clip, if
    // any), so uncovered pixels show the parent, never a stale frame.
    v.opaque = NO;
    v.backgroundColor = nil;
    v.clearsContextBeforeDrawing = NO;
    v.aeuiLastSize = CGSizeZero;
    // Natural size, not a cage: low-priority size constraints + low hugging so
    // the canvas is the slack-taker (its vg scene rescales to fill), exactly as
    // the AppKit backend arranges (priority 150 / hugging 1).
    NSLayoutConstraint* wc = [v.widthAnchor constraintEqualToConstant:width];
    NSLayoutConstraint* hc = [v.heightAnchor constraintEqualToConstant:height];
    wc.priority = 150; hc.priority = 150;
    wc.active = YES;   hc.active = YES;
    [v setContentHuggingPriority:1 forAxis:UILayoutConstraintAxisHorizontal];
    [v setContentHuggingPriority:1 forAxis:UILayoutConstraintAxisVertical];

    if (canvas_state_count >= canvas_state_capacity) {
        canvas_state_capacity = canvas_state_capacity == 0 ? 16 : canvas_state_capacity * 2;
        canvas_states = realloc(canvas_states, sizeof(CanvasState) * canvas_state_capacity);
    }
    CanvasState* cs = &canvas_states[canvas_state_count];
    memset(cs, 0, sizeof(*cs));
    canvas_state_count++;
    int canvas_id = canvas_state_count;
    v.canvasId = canvas_id;
    cs->widget_handle = register_widget_typed((__bridge void*)v, AUI_CANVAS);
    cs->created_w = width;
    cs->created_h = height;
    return canvas_id;
}


/* ---------------------------------------------------------------------------
 * GPU surface (#92) -- not implemented on UIKit yet.
 *
 * iOS has no NSOpenGLView and no GtkGLArea. The equivalent is a CAEAGLLayer or
 * GLKView, and Apple deprecated GL there in favour of Metal harder than on the
 * Mac, so the right iOS answer is probably a Metal-backed view rather than a
 * GL one. That is a design question this issue has not settled, and there is no
 * iOS build of libaether to run it against yet (aether#1385).
 *
 * So available() returns 0 and the rest are honest no-ops: an app asks first
 * and takes its software path, which is a defined answer rather than a
 * viewport that exists and never draws.
 * ------------------------------------------------------------------------- */
/* --- Native view (#193) --------------------------------------------------
 * Not here yet: a UIView backs a CAMetalLayer the same way, and an iOS app that wants
 * one is not a case anybody has asked for yet.
 * The contract is to say so (available = 0) rather than fail to link, so an
 * app asks first and keeps its software path. #193 has the shape a real one
 * takes on this backend.
 */
int   aether_ui_native_view_available_impl(void) { return 0; }
int   aether_ui_native_view_kind_impl(void) { return 0; }
int   aether_ui_native_view_create_impl(int width, int height) {
    (void)width; (void)height;
    return 0;
}
int   aether_ui_native_view_get_widget(int view_id) { (void)view_id; return 0; }
void* aether_ui_native_view_handle_impl(int view_id) { (void)view_id; return NULL; }
void  aether_ui_native_view_on_realize_impl(int view_id, void* boxed_closure) {
    (void)view_id; (void)boxed_closure;
}
void  aether_ui_native_view_on_resize_impl(int view_id, void* boxed_closure) {
    (void)view_id; (void)boxed_closure;
}

/* --- Frame view ---------------------------------------------------------
 * Not here, as a native view is not: an app keeps its canvas.
 */
int   aether_ui_frame_view_available_impl(void) { return 0; }
int   aether_ui_frame_view_create_impl(int width, int height) { (void)width; (void)height; return 0; }
int   aether_ui_frame_view_get_widget(int view_id) { (void)view_id; return 0; }
void  aether_ui_frame_view_on_realize_impl(int view_id, void* boxed_closure) { (void)view_id; (void)boxed_closure; }
void  aether_ui_frame_view_on_resize_impl(int view_id, void* boxed_closure) { (void)view_id; (void)boxed_closure; }
int   aether_ui_frame_view_layouts_impl(int fourcc, void* out, int room) { (void)fourcc; (void)out; (void)room; return 0; }
int   aether_ui_frame_view_show_impl(int view_id, void* frame, int w, int h, int fourcc,
                                     long long layout, const int* planes, int count) {
    (void)view_id; (void)frame; (void)w; (void)h; (void)fourcc; (void)layout; (void)planes; (void)count;
    return 0;
}
void  aether_ui_frame_view_on_done_impl(int view_id, void* boxed_closure) { (void)view_id; (void)boxed_closure; }
int   aether_ui_frame_view_pixels_impl(int view_id, const void* rgba, int w, int h) {
    (void)view_id; (void)rgba; (void)w; (void)h;
    return 0;
}
int   aether_ui_frame_view_shared_impl(int view_id) { (void)view_id; return 0; }
const char* aether_ui_frame_view_error_impl(int view_id) { (void)view_id; return "there are no frame views on this backend"; }

int aether_ui_gpuview_available_impl(void) { return 0; }

int aether_ui_gpuview_create_impl(int width, int height) {
    (void)width; (void)height;
    return 0;
}

int aether_ui_gpuview_get_widget(int gpu_id) { (void)gpu_id; return 0; }

void aether_ui_gpuview_on_realize_impl(int gpu_id, void* boxed_closure) {
    (void)gpu_id; (void)boxed_closure;
}

void aether_ui_gpuview_on_render_impl(int gpu_id, void* boxed_closure) {
    (void)gpu_id; (void)boxed_closure;
}

void aether_ui_gpuview_on_resize_impl(int gpu_id, void* boxed_closure) {
    (void)gpu_id; (void)boxed_closure;
}

void aether_ui_gpuview_request_render_impl(int gpu_id) { (void)gpu_id; }

int aether_ui_gpuview_read_pixel_impl(int gpu_id, int px, int py) {
    (void)gpu_id; (void)px; (void)py;
    return -1;
}

int aether_ui_canvas_get_widget(int canvas_id) {
    CanvasState* cs = get_canvas_state(canvas_id);
    return cs ? cs->widget_handle : 0;
}

void aether_ui_canvas_on_resize_impl(int canvas_id, void* boxed_closure) {
    CanvasState* cs = get_canvas_state(canvas_id);
    if (!cs || !boxed_closure) return;
    cs->on_resize = (AeClosure*)boxed_closure;
}

void aether_ui_canvas_on_click_impl(int canvas_id, void* boxed_closure) {
    CanvasState* cs = get_canvas_state(canvas_id);
    if (!cs || !boxed_closure) return;
    cs->on_click = (AeClosure*)boxed_closure;
}

void aether_ui_canvas_on_right_press_impl(int canvas_id, void* boxed_closure) {
    CanvasState* cs = get_canvas_state(canvas_id);
    if (cs && boxed_closure) cs->on_right_press = (AeClosure*)boxed_closure;
}

void aether_ui_canvas_on_right_release_impl(int canvas_id, void* boxed_closure) {
    CanvasState* cs = get_canvas_state(canvas_id);
    if (cs && boxed_closure) cs->on_right_release = (AeClosure*)boxed_closure;
}

void aether_ui_canvas_on_pointer_delta_impl(int canvas_id, void* boxed_closure) {
    CanvasState* cs = get_canvas_state(canvas_id);
    if (!cs || !boxed_closure) return;
    int fresh = cs->on_pointer_delta == NULL;
    cs->on_pointer_delta = (AeClosure*)boxed_closure;
    AetherCanvasView* v = (__bridge AetherCanvasView*)aether_ui_get_widget(cs->widget_handle);
    if (!fresh || !v) return;
    if (@available(iOS 13.0, *)) {
        UIHoverGestureRecognizer* h = [[UIHoverGestureRecognizer alloc] initWithTarget:v action:@selector(aeuiHover:)];
        [v addGestureRecognizer:h];
    }
}

/* GameController's mouse, looked up at run time so the backend links no new
   framework: while the pointer is locked it is the only source of movement
   (the locked pointer sends the views nothing). Its deltaY grows UP. */
@protocol AeuiGCMouseInput <NSObject>
- (void)setMouseMovedHandler:(void (^)(id input, float dx, float dy))handler;
@end
@protocol AeuiGCMouse <NSObject>
+ (id<AeuiGCMouse>)current;
- (id<AeuiGCMouseInput>)mouseInput;
@end

static int aeui_locked_canvas = 0;

static void aeui_watch_gc_mouse(void) {
    static int loaded = 0;
    if (!loaded) {
        loaded = 1;
        dlopen("/System/Library/Frameworks/GameController.framework/GameController", RTLD_LAZY);
    }
    Class gc = NSClassFromString(@"GCMouse");
    id<AeuiGCMouse> mouse = gc ? [(id<AeuiGCMouse>)(id)gc current] : nil;
    id<AeuiGCMouseInput> input = mouse ? [mouse mouseInput] : nil;
    if (!input) return;
    [input setMouseMovedHandler:^(id in, float dx, float dy) {
        (void)in;
        dispatch_async(dispatch_get_main_queue(), ^{
            CanvasState* cs = get_canvas_state(aeui_locked_canvas);
            if (!cs || !cs->captured || !cs->on_pointer_delta || !cs->on_pointer_delta->fn) return;
            ((void(*)(void*, double, double))cs->on_pointer_delta->fn)(cs->on_pointer_delta->env, dx, -dy);
        });
    }];
}

// Captured: the scene asked to lock the pointer (prefersPointerLocked). The
// lock is the system's to grant -- an iPad scene full-screen and in front,
// with a pointer -- and arrives a moment later, so the answer now is what
// the scene's pointerLockState says, and `captured` follows its changes.
// An iPhone, or an iPad in Split View, answers 0.
int aether_ui_canvas_capture_pointer_impl(int canvas_id, int on) {
    CanvasState* cs = get_canvas_state(canvas_id);
    if (!cs) return 0;
    UIView* v = (__bridge UIView*)aether_ui_get_widget(cs->widget_handle);
    UIWindow* w = v.window;
    if (![w.rootViewController isKindOfClass:[AeuiRootVC class]]) return 0;
    AeuiRootVC* vc = (AeuiRootVC*)w.rootViewController;
    if (@available(iOS 14.0, *)) {
        vc.aeuiLockPointer = on ? YES : NO;
        [vc setNeedsUpdateOfPrefersPointerLocked];
        if (!on) {
            cs->captured = 0;
            if (aeui_locked_canvas == canvas_id) aeui_locked_canvas = 0;
            return 0;
        }
        aeui_locked_canvas = canvas_id;
        aeui_watch_gc_mouse();
        UIWindowScene* scene = w.windowScene;
        static int watching = 0;
        if (!watching && scene) {
            watching = 1;
            [[NSNotificationCenter defaultCenter] addObserverForName:UIPointerLockStateDidChangeNotification
                object:nil queue:nil usingBlock:^(NSNotification* n) {
                    UIPointerLockState* st = n.object;
                    CanvasState* lc = get_canvas_state(aeui_locked_canvas);
                    if (lc) lc->captured = st.locked ? 1 : 0;
                }];
        }
        cs->captured = scene.pointerLockState.locked ? 1 : 0;
        return cs->captured;
    }
    return 0;
}

int aether_ui_canvas_pointer_captured_impl(int canvas_id) {
    CanvasState* cs = get_canvas_state(canvas_id);
    return cs ? cs->captured : 0;
}

void aether_ui_canvas_on_right_click_impl(int canvas_id, void* boxed_closure) {
    CanvasState* cs = get_canvas_state(canvas_id);
    if (!cs || !boxed_closure) return;
    int fresh = cs->on_right_click == NULL;
    cs->on_right_click = (AeClosure*)boxed_closure;
    AetherCanvasView* v = (__bridge AetherCanvasView*)aether_ui_get_widget(cs->widget_handle);
    if (!fresh || !v) return;   // the recognisers read the closure live
    UILongPressGestureRecognizer* lp = [[UILongPressGestureRecognizer alloc]
        initWithTarget:v action:@selector(aeuiSecondary:)];
    lp.cancelsTouchesInView = NO;
    [v addGestureRecognizer:lp];
    if (@available(iOS 13.4, *)) {
        UITapGestureRecognizer* sec = [[UITapGestureRecognizer alloc]
            initWithTarget:v action:@selector(aeuiSecondary:)];
        sec.buttonMaskRequired = UIEventButtonMaskSecondary;
        sec.cancelsTouchesInView = NO;
        [v addGestureRecognizer:sec];
    }
}

// --- on_secondary_click: a long press (or an iPad pointer's secondary
// click) on any widget, the closure kept in aether_ui_secondary.h. Every
// recogniser on the way up sees the touch, so the deepest taker wins: a
// widget fires only when nothing between the touched view and it takes
// the press itself (its own on_secondary_click, or a canvas's right click).
#include "aether_ui_secondary.h"

@interface AeuiSecondaryTarget : NSObject
@property (assign) int handle;
- (void)fired:(UIGestureRecognizer*)g;
- (void)middle:(UIGestureRecognizer*)g;
- (void)nav:(UIGestureRecognizer*)g;
@end

@implementation AeuiSecondaryTarget
- (void)fired:(UIGestureRecognizer*)g {
    if ([g isKindOfClass:[UILongPressGestureRecognizer class]] && g.state != UIGestureRecognizerStateBegan) return;
    UIView* v = g.view;
    CGPoint p = [g locationInView:v];
    for (UIView* k = [v hitTest:p withEvent:nil]; k && k != v; k = k.superview) {
        if ([k isKindOfClass:[AetherCanvasView class]]) {
            CanvasState* cs = get_canvas_state(((AetherCanvasView*)k).canvasId);
            if (cs && cs->on_right_click) return;
        }
        int kh = aether_ui_handle_for_widget((__bridge void*)k);
        if (kh && aeui_secondary_of(kh)) return;
    }
    aeui_secondary_fire(self.handle, p.x, p.y);
}
- (void)middle:(UIGestureRecognizer*)g {
    UIView* v = g.view;
    CGPoint p = [g locationInView:v];
    for (UIView* k = [v hitTest:p withEvent:nil]; k && k != v; k = k.superview) {
        int kh = aether_ui_handle_for_widget((__bridge void*)k);
        if (kh && aeui_middle_of(kh)) return;
    }
    aeui_middle_fire(self.handle, p.x, p.y);
}
- (void)nav:(UIGestureRecognizer*)g { (void)g; (void)aether_ui_window_nav(1, self.handle); }
@end

static void aeui_other_button(UIView* v, int number, AeuiSecondaryTarget* t, SEL what) {
    aeui_own_helper(v, t);
    if (@available(iOS 13.4, *)) {
        UITapGestureRecognizer* tap = [[UITapGestureRecognizer alloc] initWithTarget:t action:what];
        tap.buttonMaskRequired = UIEventButtonMaskForButtonNumber(number);
        tap.cancelsTouchesInView = NO;
        [v addGestureRecognizer:tap];
    }
}
// An iPad mouse's middle button.
static void aeui_middle_attach(int handle) {
    UIView* v = (__bridge UIView*)aether_ui_get_widget(handle);
    if (!v) return;
    AeuiSecondaryTarget* t = [[AeuiSecondaryTarget alloc] init];
    t.handle = handle;
    v.userInteractionEnabled = YES;
    aeui_other_button(v, 3, t, @selector(middle:));
}
// Its back and forward buttons, anywhere in the window.
static void aeui_window_hears_nav(UIWindow* w) {
    for (int i = 0; i < 2; i++) {
        AeuiSecondaryTarget* t = [[AeuiSecondaryTarget alloc] init];
        t.handle = i ? 1 : -1;
        aeui_other_button(w, 4 + i, t, @selector(nav:));
    }
}

static void aeui_secondary_attach(int handle) {
    UIView* v = (__bridge UIView*)aether_ui_get_widget(handle);
    if (!v) return;
    AeuiSecondaryTarget* t = [[AeuiSecondaryTarget alloc] init];
    t.handle = handle;
    aeui_own_helper(v, t);
    v.userInteractionEnabled = YES;
    UILongPressGestureRecognizer* lp = [[UILongPressGestureRecognizer alloc]
        initWithTarget:t action:@selector(fired:)];
    lp.cancelsTouchesInView = NO;
    [v addGestureRecognizer:lp];
    if (@available(iOS 13.4, *)) {
        UITapGestureRecognizer* sec = [[UITapGestureRecognizer alloc]
            initWithTarget:t action:@selector(fired:)];
        sec.buttonMaskRequired = UIEventButtonMaskSecondary;
        sec.cancelsTouchesInView = NO;
        [v addGestureRecognizer:sec];
    }
}

void aether_ui_canvas_on_double_click_impl(int canvas_id, void* boxed_closure) {
    CanvasState* cs = get_canvas_state(canvas_id);
    if (!cs || !boxed_closure) return;
    cs->on_double_click = (AeClosure*)boxed_closure;
}


void aether_ui_canvas_on_move_impl(int canvas_id, void* boxed_closure) {
    CanvasState* cs = get_canvas_state(canvas_id);
    if (!cs || !boxed_closure) return;
    cs->on_move = (AeClosure*)boxed_closure;  // delivered by touchesMoved:
}

// Keyboard input on a canvas. No-op stub for now — the AppKit bridge would
// route NSView keyDown: → key-name string into the closure (mirrors the GTK4
// GtkEventControllerKey path). The Linux backend is the reference impl.
// A canvas given a key handler takes the keyboard now if it is on screen
// (else when it joins a window: didMoveToWindow).
static void aeui_canvas_want_keys(CanvasState* cs) {
    UIView* v = (__bridge UIView*)aether_ui_get_widget(cs->widget_handle);
    if (v && v.window && !v.isFirstResponder && !cs->waits_focus) [v becomeFirstResponder];
}
void aether_ui_canvas_waits_for_focus_impl(int canvas_id) {
    CanvasState* cs = get_canvas_state(canvas_id);
    if (cs) cs->waits_focus = 1;
}
void aether_ui_canvas_on_key_impl(int canvas_id, void* boxed_closure) {
    CanvasState* cs = get_canvas_state(canvas_id);
    if (!cs || !boxed_closure) return;
    cs->on_key = (AeClosure*)boxed_closure;
    aeui_canvas_want_keys(cs);
}

// Key-up on a canvas: pressesEnded: on AetherCanvasView, and POST
// /canvas/{id}/keyup from the driver.
void aether_ui_canvas_on_key_release_impl(int canvas_id, void* boxed_closure) {
    CanvasState* cs = get_canvas_state(canvas_id);
    if (!cs || !boxed_closure) return;
    cs->on_key_release = (AeClosure*)boxed_closure;
    aeui_canvas_want_keys(cs);
}

// Text input on a canvas (#214): the canvas becomes a UIKeyInput (see
// -[AetherCanvasView conformsToProtocol:]), so text arrives in insertText:.
void aether_ui_canvas_on_text_impl(int canvas_id, void* boxed_closure) {
    CanvasState* cs = get_canvas_state(canvas_id);
    if (!cs || !boxed_closure) return;
    int had = cs->on_text != NULL;
    cs->on_text = (AeClosure*)boxed_closure;
    UIView* v = (__bridge UIView*)aether_ui_get_widget(cs->widget_handle);
    // Already the first responder as a key canvas: take the keyboard again,
    // now as a text input, so the system sees the new protocol.
    if (!had && v && v.isFirstResponder) { [v resignFirstResponder]; [v becomeFirstResponder]; }
    else aeui_canvas_want_keys(cs);
}

/* canvas scroll: GTK4-only for now (a zoom-capable canvas needs a real
   scroll controller). Stubbed so the ABI stays uniform across backends. */
/* Gesture probe: GTK4-only diagnostic. Stubbed for ABI uniformity. */
void aether_ui_canvas_gesture_probe_impl(int canvas_id, void* boxed_closure) {
    (void)canvas_id; (void)boxed_closure;
}

void aether_ui_canvas_on_scroll_impl(int canvas_id, void* boxed_closure) {
    CanvasState* cs = get_canvas_state(canvas_id);
    if (!cs || !boxed_closure) return;
    cs->on_scroll = (AeClosure*)boxed_closure;
}

void aether_ui_canvas_on_release_impl(int canvas_id, void* boxed_closure) {
    CanvasState* cs = get_canvas_state(canvas_id);
    if (!cs || !boxed_closure) return;
    cs->on_release = (AeClosure*)boxed_closure;
}

void aether_ui_canvas_begin_path_impl(int canvas_id) {
    canvas_add_cmd(canvas_id, (CanvasCmd){ .type = CANVAS_BEGIN_PATH });
}

void aether_ui_canvas_move_to_impl(int canvas_id, double x, double y) {
    canvas_add_cmd(canvas_id, (CanvasCmd){ .type = CANVAS_MOVE_TO, .x = x, .y = y });
}

void aether_ui_canvas_line_to_impl(int canvas_id, double x, double y) {
    canvas_add_cmd(canvas_id, (CanvasCmd){ .type = CANVAS_LINE_TO, .x = x, .y = y });
}

void aether_ui_canvas_stroke_impl(int canvas_id, double r, double g, double b,
                                  double a, double line_width, int cap, int join) {
    canvas_add_cmd(canvas_id, (CanvasCmd){
        .type = CANVAS_STROKE, .r = r, .g = g, .b = b, .a = a, .x = line_width,
        .iw = cap, .ih = join
    });
}

void aether_ui_canvas_fill_rect_impl(int canvas_id, double x, double y,
                                     double w, double h,
                                     double r, double g, double b, double a) {
    canvas_add_cmd(canvas_id, (CanvasCmd){
        .type = CANVAS_FILL_RECT, .x = x, .y = y, .w = w, .h = h,
        .r = r, .g = g, .b = b, .a = a
    });
}

// Viewport clip — no-op on AppKit for now (GTK-verified feature; AppKit can
// add a CGContextClip path later).
void aether_ui_canvas_image_smoothing_impl(int canvas_id, int on) {
    canvas_add_cmd(canvas_id, (CanvasCmd){ .type = CANVAS_IMAGE_SMOOTHING, .x = on ? 1.0 : 0.0 });
}

void aether_ui_canvas_group_begin_impl(int canvas_id) {
    canvas_add_cmd(canvas_id, (CanvasCmd){ .type = CANVAS_GROUP_BEGIN });
}
void aether_ui_canvas_group_end_impl(int canvas_id, double alpha) {
    // Alpha rides in x, matching the GTK4 record (cairo_paint_with_alpha(c->x)).
    canvas_add_cmd(canvas_id, (CanvasCmd){ .type = CANVAS_GROUP_END, .x = alpha });
}
void aether_ui_canvas_group_end_blend_impl(int canvas_id, double alpha, int mode) {
    if (mode < AEUI_BLEND_NORMAL || mode > AEUI_BLEND_EXCLUSION) mode = AEUI_BLEND_NORMAL;
    canvas_add_cmd(canvas_id, (CanvasCmd){ .type = CANVAS_GROUP_END, .x = alpha, .iw = mode });
}

void aether_ui_canvas_clip_rect_impl(int canvas_id, double x, double y,
                                     double w, double h) {
    canvas_add_cmd(canvas_id, (CanvasCmd){
        .type = CANVAS_CLIP_RECT, .x = x, .y = y, .w = w, .h = h });
}

void aether_ui_canvas_set_clip_rects_impl(int canvas_id, void* rects, int n) {
    CanvasState* cs = get_canvas_state(canvas_id);
    if (!cs || !rects || n <= 0) {
        if (cs) cs->paint_clip_count = 0;
        return;
    }
    if (n > cs->paint_clip_capacity) {
        cs->paint_clip_capacity = n;
        cs->paint_clip_rects = realloc(cs->paint_clip_rects, sizeof(double) * n * 4);
    }
    if (!cs->paint_clip_rects) {
        cs->paint_clip_count = 0;
        cs->paint_clip_capacity = 0;
        return;
    }
    for (int i = 0; i < n * 4; i++) {
        cs->paint_clip_rects[i] = floatarr_get_raw(rects, i);
    }
    cs->paint_clip_count = n;
}

// Intersect the clip with the current path, consuming it (vg clip-path).
void aether_ui_canvas_clip_path_impl(int canvas_id, int even_odd) {
    canvas_add_cmd(canvas_id, (CanvasCmd){
        .type = CANVAS_CLIP_PATH, .iw = even_odd ? 1 : 0 });
}

void aether_ui_canvas_reset_clip_impl(int canvas_id) {
    canvas_add_cmd(canvas_id, (CanvasCmd){ .type = CANVAS_RESET_CLIP });
}

void aether_ui_canvas_arc_impl(int canvas_id, double cx, double cy, double radius,
                                double start_angle, double end_angle) {
    canvas_add_cmd(canvas_id, (CanvasCmd){
        .type = CANVAS_ARC, .x = cx, .y = cy, .w = radius,
        .a0 = start_angle, .a1 = end_angle
    });
}

void aether_ui_canvas_close_path_impl(int canvas_id) {
    canvas_add_cmd(canvas_id, (CanvasCmd){ .type = CANVAS_CLOSE_PATH });
}

void aether_ui_canvas_fill_impl(int canvas_id, double r, double g, double b, double a,
                                int even_odd) {
    canvas_add_cmd(canvas_id, (CanvasCmd){
        .type = CANVAS_FILL, .r = r, .g = g, .b = b, .a = a, .iw = even_odd
    });
}

void aether_ui_canvas_fill_text_impl(int canvas_id, const char* text,
                                      double x, double y, double font_size,
                                      int font_flags, const char* font_family,
                                      double r, double g, double b, double a) {
    canvas_add_cmd(canvas_id, (CanvasCmd){
        .type = CANVAS_FILL_TEXT, .x = x, .y = y, .w = font_size,
        .iw = font_flags,
        .r = r, .g = g, .b = b, .a = a,
        .font_family = (font_family && font_family[0]) ? strdup(font_family) : NULL,
        .text = text ? strdup(text) : NULL
    });
}

// Stroke (outline) text — STUB. AppKit outline is CGContextSetTextDrawingMode
// (kCGTextStroke) or a CGPath from CTFont; deferred to when we're next on the
// Mac mini. No-op keeps the ABI linkable (the GTK4 backend is real).
void aether_ui_canvas_stroke_text_impl(int canvas_id, const char* text,
                                        double x, double y, double font_size,
                                        double line_width, int font_flags,
                                        const char* font_family,
                                        double r, double g, double b, double a) {
    canvas_add_cmd(canvas_id, (CanvasCmd){
        .type = CANVAS_STROKE_TEXT, .x = x, .y = y, .w = font_size,
        .h = line_width, .iw = font_flags,
        .r = r, .g = g, .b = b, .a = a,
        .font_family = (font_family && font_family[0]) ? strdup(font_family) : NULL,
        .text = text ? strdup(text) : NULL
    });
}

// Turns the text command just added: its angle rides in a0, unused by text.
void aether_ui_canvas_turn_text_impl(int canvas_id, double degrees) {
    CanvasState* cs = get_canvas_state(canvas_id);
    if (!cs || cs->count < 1) return;
    CanvasCmd* c = &cs->cmds[cs->count - 1];
    if (c->type == CANVAS_FILL_TEXT || c->type == CANVAS_STROKE_TEXT) c->a0 = degrees;
}

double aether_ui_text_measure(double size, const char* text) {
    if (!text || !text[0]) return 0.0;
    NSString* s = [NSString stringWithUTF8String:text];
    if (!s) return 0.0;
    return (double)[s sizeWithAttributes:@{
        NSFontAttributeName: aeui_metrics_font(size)
    }].width;
}
// In the face CANVAS_FILL_TEXT draws with; as there, the family alone picks it.
double aether_ui_canvas_text_width_impl(double font_size, const char* text,
                                        int font_flags, const char* font_family) {
    (void)font_flags;
    if (!text || !text[0] || font_size <= 0) return 0.0;
    NSString* s = [NSString stringWithUTF8String:text];
    if (!s) return 0.0;
    return (double)[s sizeWithAttributes:@{
        NSFontAttributeName: aeui_resolve_font(font_size, font_family)
    }].width;
}
const char* aether_ui_font_file_impl(const char* font_family, int font_flags,
                                     int* face_index) {
    if ((!font_family || !font_family[0]) && (font_flags & 1)) font_family = "monospace";
    @autoreleasepool {   // may be asked for off the main thread
        return aeui_ct_font_file((__bridge CTFontRef)aeui_resolve_font(16.0, font_family),
                                 font_flags, face_index);
    }
}
double aether_ui_font_ascent(double size)  { return (double)[aeui_metrics_font(size) ascender]; }
double aether_ui_font_descent(double size) { return (double)-[aeui_metrics_font(size) descender]; }
double aether_ui_font_height(double size)  { return (double)[aeui_metrics_font(size) lineHeight]; }

void aether_ui_canvas_draw_image_impl(int canvas_id, double x, double y,
                                       int iw, int ih,
                                       const unsigned char* rgba, int byte_len) {
    if (iw <= 0 || ih <= 0 || !rgba) return;
    if (byte_len < iw * ih * 4) return;
    unsigned char* owned = (unsigned char*)malloc(iw * ih * 4);
    if (!owned) return;
    memcpy(owned, rgba, iw * ih * 4);
    canvas_add_cmd(canvas_id, (CanvasCmd){
        .type = CANVAS_DRAW_IMAGE, .x = x, .y = y,
        .pixels = owned, .iw = iw, .ih = ih
    });
}

// Scaled draw — REAL now (was a 1:1 stub that ignored dw/dh, which made
// every upscaled presentation — the Ebiten port's set_scale framebuffer,
// video_frame's fitted region — render at source-pixel size on this
// backend only). The command carries the dest extent in w/h and the
// executor hands CGContextDrawImage a dest rect of that size; CG scales
// natively, same as GTK4's cairo path and win32's StretchBlt.
void aether_ui_canvas_draw_image_scaled_impl(int canvas_id, double x, double y,
                                       double dw, double dh, int iw, int ih,
                                       const unsigned char* rgba, int byte_len) {
    if (iw <= 0 || ih <= 0 || !rgba) return;
    if (byte_len < iw * ih * 4) return;
    unsigned char* owned = (unsigned char*)malloc(iw * ih * 4);
    if (!owned) return;
    memcpy(owned, rgba, iw * ih * 4);
    canvas_add_cmd(canvas_id, (CanvasCmd){
        .type = CANVAS_DRAW_IMAGE, .x = x, .y = y,
        .w = dw, .h = dh,
        .pixels = owned, .iw = iw, .ih = ih
    });
}

/* Explicit size, and reading back what a widget ACTUALLY got.
 *
 * The constraint is created once and updated afterwards, so repeated calls do
 * not pile up conflicting constraints on the same view. Priority is just below
 * required, leaving a user's own constraint able to win. */
static const char kAeWidthKey;
static const char kAeHeightKey;
static const char kAeMinWidthKey;
static const char kAeMinHeightKey;

/* A FLOOR, not a pin (#136): greater-than-or-equal, so the view opens at least
 * this big and anything that wants it bigger is free to make it so. An
 * equal-to constraint states the size exactly and nothing can move it. */
static void aeui_floor_size(UIView* v, const void* key, int px, int vertical) {
    if (!v) return;
    NSLayoutConstraint* c = objc_getAssociatedObject(v, key);
    if (c) {
        c.constant = (CGFloat)px;
    } else {
        [v setTranslatesAutoresizingMaskIntoConstraints:NO];
        c = vertical
            ? [[v heightAnchor] constraintGreaterThanOrEqualToConstant:(CGFloat)px]
            : [[v widthAnchor]  constraintGreaterThanOrEqualToConstant:(CGFloat)px];
        c.priority = UILayoutPriorityDefaultHigh + 1;   /* 751 */
        c.active = YES;
        objc_setAssociatedObject(v, key, c, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
    }
    [v setNeedsLayout];
    UIView* root = [v superview] ?: v;
    [root layoutIfNeeded];
}

static void aeui_pin_size(UIView* v, const void* key, int px, int vertical) {
    if (!v) return;
    NSLayoutConstraint* c = objc_getAssociatedObject(v, key);
    if (c) {
        c.constant = (CGFloat)px;
    } else {
        [v setTranslatesAutoresizingMaskIntoConstraints:NO];
        c = vertical
            ? [[v heightAnchor] constraintEqualToConstant:(CGFloat)px]
            : [[v widthAnchor]  constraintEqualToConstant:(CGFloat)px];
        c.priority = UILayoutPriorityDefaultHigh + 1;   /* 751 */
        c.active = YES;
        objc_setAssociatedObject(v, key, c, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
    }
    [v setNeedsLayout];
    UIView* root = [v superview] ?: v;
    [root layoutIfNeeded];
}

void aether_ui_set_width_impl(int handle, int px) {
    aeui_pin_size((__bridge UIView*)aether_ui_get_widget(handle),
                  &kAeWidthKey, px, 0);
}

void aether_ui_set_height_impl(int handle, int px) {
    aeui_pin_size((__bridge UIView*)aether_ui_get_widget(handle),
                  &kAeHeightKey, px, 1);
}

void aether_ui_set_min_width_impl(int handle, int px) {
    aeui_floor_size((__bridge UIView*)aether_ui_get_widget(handle),
                    &kAeMinWidthKey, px, 0);
}

void aether_ui_set_min_height_impl(int handle, int px) {
    aeui_floor_size((__bridge UIView*)aether_ui_get_widget(handle),
                    &kAeMinHeightKey, px, 1);
}

/* The floor as REQUESTED, answerable before any layout pass unlike get_width. */
static int aeui_floor_of(UIView* v, const void* key) {
    if (!v) return 0;
    NSLayoutConstraint* c = objc_getAssociatedObject(v, key);
    return c ? (int)lround(c.constant) : 0;
}

int aether_ui_get_min_width_impl(int handle) {
    return aeui_floor_of((__bridge UIView*)aether_ui_get_widget(handle),
                         &kAeMinWidthKey);
}

int aether_ui_get_min_height_impl(int handle) {
    return aeui_floor_of((__bridge UIView*)aether_ui_get_widget(handle),
                         &kAeMinHeightKey);
}

/* CRITICAL (aether-ui #101): round the frame's EDGES, never its size. Auto
 * Layout places views on fractional boundaries so a row of flexible children
 * tiles its parent exactly; rounding each size on its own makes the reported
 * parts sum to more than the whole, and the last child reads as hanging past
 * the parent. Rounding the edges keeps adjacent children tiling. */
static int aeui_round_extent(CGFloat lo, CGFloat hi) {
    long a = (long)floor((double)lo + 0.5);
    long b = (long)floor((double)hi + 0.5);
    return (int)(b - a);
}

int aether_ui_get_width_impl(int handle) {
    UIView* v = (__bridge UIView*)aether_ui_get_widget(handle);
    if (!v) return 0;
    CGRect f = [v frame];
    return aeui_round_extent(CGRectGetMinX(f), CGRectGetMaxX(f));
}

int aether_ui_get_height_impl(int handle) {
    UIView* v = (__bridge UIView*)aether_ui_get_widget(handle);
    if (!v) return 0;
    CGRect f = [v frame];
    return aeui_round_extent(CGRectGetMinY(f), CGRectGetMaxY(f));
}

/* The modifier keys held right now, as the shared bitmask (1 shift, 2 ctrl,
 * 4 alt, 8 super/command).
 *
 * Always 0 on iOS, and that is the honest answer rather than a gap: a touch
 * carries no modifiers, and UIKit has no pollable global modifier state. A
 * hardware keyboard's modifiers arrive attached to the key event itself
 * (UIKey.modifierFlags), which is a different question from "what is held
 * right now". Defined so a cross-platform app that reads modifiers in a click
 * handler still links and behaves as an unmodified click, rather than failing
 * to build for iOS. */
int aether_ui_modifiers_impl(void) {
    int o = aether_ui_modifiers_override();
    if (o >= 0) return o;  /* the driver's, for one action */
    return 0;
}

/* iOS has no programmatic quit: terminating your own app is grounds for App
 * Store rejection, and the platform expects the user to leave via the home
 * gesture. A documented no-op, so a cross-platform app that offers a Quit item
 * still LINKS here and simply does nothing, rather than failing to build for
 * iOS or silently getting a different ABI from the other three backends. */
void aether_ui_app_quit_impl(void) {
}

/* Borrowed variants: the caller keeps ownership of the pixels and promises
 * they outlive the frame, so a per-frame blit does not copy the whole
 * framebuffer every time. Same contract as the other three backends. */
void aether_ui_canvas_draw_image_borrowed_impl(int canvas_id, double x, double y,
                                               int iw, int ih,
                                               const unsigned char* rgba, int byte_len) {
    if (iw <= 0 || ih <= 0 || !rgba) return;
    if (byte_len < iw * ih * 4) return;
    canvas_add_cmd(canvas_id, (CanvasCmd){
        .type = CANVAS_DRAW_IMAGE, .x = x, .y = y,
        .pixels = (unsigned char*)rgba, .pixels_borrowed = 1,
        .iw = iw, .ih = ih
    });
}

void aether_ui_canvas_draw_image_scaled_borrowed_impl(int canvas_id, double x, double y,
                                                      double dw, double dh, int iw, int ih,
                                                      const unsigned char* rgba, int byte_len) {
    if (iw <= 0 || ih <= 0 || !rgba) return;
    if (byte_len < iw * ih * 4) return;
    canvas_add_cmd(canvas_id, (CanvasCmd){
        .type = CANVAS_DRAW_IMAGE, .x = x, .y = y, .w = dw, .h = dh,
        .pixels = (unsigned char*)rgba, .pixels_borrowed = 1,
        .iw = iw, .ih = ih
    });
}

/* The stops are read with floatarr_get_raw, the checked accessor, which
   std.floatarr exports on every release. floatarr_get_unchecked is
   `static inline` from Aether 0.708 (aether_arr_inline.h, aether#2169) and
   no longer exported, so declaring it extern here stopped every program
   that links the toolkit from linking (#198). A gradient has a handful of
   stops; the bounds check costs nothing here, and this links against old
   and new runtimes alike without depending on where the inline header
   sits on the include path. */

static void macos_copy_stops(CanvasCmd* c, int n_stops,
                              void* offsets, void* rgba) {
    c->n_stops = n_stops;
    c->stop_off = (double*)malloc(sizeof(double) * (n_stops > 0 ? n_stops : 1));
    c->stop_rgba = (double*)malloc(sizeof(double) * (n_stops > 0 ? n_stops*4 : 1));
    for (int i = 0; i < n_stops; i++) {
        c->stop_off[i] = floatarr_get_raw(offsets, i);
        c->stop_rgba[i*4+0] = floatarr_get_raw(rgba, i*4+0);
        c->stop_rgba[i*4+1] = floatarr_get_raw(rgba, i*4+1);
        c->stop_rgba[i*4+2] = floatarr_get_raw(rgba, i*4+2);
        c->stop_rgba[i*4+3] = floatarr_get_raw(rgba, i*4+3);
    }
}

void aether_ui_canvas_fill_linear_gradient_impl(int canvas_id,
        double x1, double y1, double x2, double y2,
        int n_stops, void* offsets, void* rgba, double line_width, int extend,
        int cap, int join) {
    CanvasCmd cmd = { .type = CANVAS_FILL_LINEAR,
                      .gx1 = x1, .gy1 = y1, .gx2 = x2, .gy2 = y2,
                      .grad_line_width = line_width, .grad_extend = extend,
                      .iw = cap, .ih = join };
    macos_copy_stops(&cmd, n_stops, offsets, rgba);
    canvas_add_cmd(canvas_id, cmd);
}

void aether_ui_canvas_fill_radial_gradient_impl(int canvas_id,
        double cx, double cy, double radius, double fx, double fy,
        int n_stops, void* offsets, void* rgba, double line_width, int extend,
        int cap, int join, double rx, double ry, double rot_deg) {
    CanvasCmd cmd = { .type = CANVAS_FILL_RADIAL,
                      .gx1 = cx, .gy1 = cy, .gr = radius, .gfx = fx, .gfy = fy,
                      .grad_line_width = line_width, .grad_extend = extend,
                      .iw = cap, .ih = join,
                      .grx = rx, .gry = ry, .grot = rot_deg };
    macos_copy_stops(&cmd, n_stops, offsets, rgba);
    canvas_add_cmd(canvas_id, cmd);
}

// The canvas's view is retired: what was kept to paint it goes too, and a
// pointer it holds is let go. The slot stays, marked, as ids are not reused.
static void canvas_gone(int canvas_id) {
    if (aeui_locked_canvas == canvas_id) aether_ui_canvas_capture_pointer_impl(canvas_id, 0);
    CanvasState* cs = get_canvas_state(canvas_id);
    if (!cs) return;
    [canvas_rb_lock() lock];
    for (int i = 0; i < cs->count; i++) canvas_cmd_free(&cs->cmds[i]);
    free(cs->cmds);
    free(cs->paint_clip_rects);
    if (cs->rb_ctx) CGContextRelease(cs->rb_ctx);
    memset(cs, 0, sizeof(*cs));
    cs->gone = 1;
    [canvas_rb_lock() unlock];
}

void aether_ui_canvas_clear_impl(int canvas_id) {
    CanvasState* cs = get_canvas_state(canvas_id);
    if (!cs) return;
    for (int i = 0; i < cs->count; i++) canvas_cmd_free(&cs->cmds[i]);
    cs->count = 0;
    // The readback bitmap is of the canvas as it was (a reader on another
    // thread may be inside canvas_rb_get: hence the lock).
    [canvas_rb_lock() lock];
    cs->gen++;
    if (cs->rb_ctx) { CGContextRelease(cs->rb_ctx); cs->rb_ctx = NULL; }
    [canvas_rb_lock() unlock];
    UIView* v = (__bridge UIView*)aether_ui_get_widget(cs->widget_handle);
    if (v) [v setNeedsDisplay];
}

void aether_ui_canvas_redraw_impl(int canvas_id) {
    CanvasState* cs = get_canvas_state(canvas_id);
    if (!cs) return;
    // An app that says "redraw" says the canvas changed (a borrowed image
    // buffer it rewrote in place, say): the next read renders it again.
    cs->gen++;
    UIView* v = (__bridge UIView*)aether_ui_get_widget(cs->widget_handle);
    if (!v) return;
    // A one-shot paint clip (canvas_set_clip_rects) repaints only its rects:
    // invalidate just those, so UIKit keeps the rest of the last frame (a full
    // setNeedsDisplay hands drawRect a cleared whole view).
    if (cs->paint_clip_count > 0 && cs->paint_clip_rects) {
        for (int i = 0; i < cs->paint_clip_count; i++) {
            double* r = &cs->paint_clip_rects[i * 4];
            if (r[2] > 0.0 && r[3] > 0.0)
                [v setNeedsDisplayInRect:CGRectMake(r[0], r[1], r[2], r[3])];
        }
        return;
    }
    [v setNeedsDisplay];
}

// The canvas rendered offscreen at width x height, kept per canvas and reused
// while the canvas is unchanged (CanvasState.rb_*), so reading a grid of pixels
// replays the command buffer once instead of once per pixel. Every way of
// changing a canvas passes through canvas_add_cmd (the count moves),
// canvas_clear or canvas_redraw (gen moves); the size is part of the key.
// Returns the bitmap context with the lock held; the caller calls
// canvas_rb_unlock() when done with it.
static NSRecursiveLock* canvas_rb_lock(void) {
    static NSRecursiveLock* l;
    static dispatch_once_t once;
    dispatch_once(&once, ^{ l = [[NSRecursiveLock alloc] init]; });
    return l;
}

static void canvas_rb_unlock(void) { [canvas_rb_lock() unlock]; }

static CGContextRef canvas_rb_get(CanvasState* cs, int width, int height) {
    [canvas_rb_lock() lock];
    if (cs->rb_ctx && cs->rb_gen == cs->gen && cs->rb_count == cs->count
        && cs->rb_w == width && cs->rb_h == height)
        return cs->rb_ctx;
    if (cs->rb_ctx) { CGContextRelease(cs->rb_ctx); cs->rb_ctx = NULL; }
    // Let CoreGraphics own the backing store (NULL data, auto stride): iOS
    // rejects CGBitmapContextCreate with a caller-supplied buffer for this
    // pixel format and returns NULL, unlike macOS; read back via GetData.
    CGColorSpaceRef cspace = CGColorSpaceCreateDeviceRGB();
    CGContextRef cg = CGBitmapContextCreate(
        NULL, (size_t)width, (size_t)height, 8, 0, cspace,
        kCGImageAlphaPremultipliedLast | kCGBitmapByteOrder32Big);
    CGColorSpaceRelease(cspace);
    if (!cg) { canvas_rb_unlock(); return NULL; }
    // Canvas coords are y-down; the bitmap is y-up (see canvas_write_png).
    CGContextTranslateCTM(cg, 0, height);
    CGContextScaleCTM(cg, 1.0, -1.0);
    // Text draws into the CURRENT UIKit context, so back it with this bitmap
    // for the replay (the AppKit backend does the same via NSGraphicsContext).
    UIGraphicsPushContext(cg);
    canvas_replay(cg, cs);
    UIGraphicsPopContext();
    cs->rb_ctx = cg;
    cs->rb_w = width; cs->rb_h = height;
    cs->rb_count = cs->count; cs->rb_gen = cs->gen;
    return cg;
}

int aether_ui_canvas_read_pixel_impl(int canvas_id, int px, int py,
                                     int width, int height) {
    // One pixel of the canvas rendered into a CGBitmapContext, the same
    // headless route canvas_write_png takes (and the same contract as GTK4's
    // cairo replay). The bitmap is kept between reads (canvas_rb_get).
    if (px < 0 || py < 0 || px >= width || py >= height) return -1;
    CanvasState* cs = get_canvas_state(canvas_id);
    if (!cs) return -1;
    __block int result = -1;
    void (^work)(void) = ^{
        CGContextRef cg = canvas_rb_get(cs, width, height);
        if (!cg) return;
        unsigned char* data = (unsigned char*)CGBitmapContextGetData(cg);
        size_t stride = CGBitmapContextGetBytesPerRow(cg);
        if (data) {
            // RGBA8 big-endian: byte order in memory is R,G,B,A.
            unsigned char* p8 = data + (size_t)py * stride + (size_t)px * 4;
            result = ((int)p8[3] << 24) | ((int)p8[0] << 16)
                   | ((int)p8[1] << 8) | (int)p8[2];
        }
        canvas_rb_unlock();
    };
    if ([NSThread isMainThread]) work();
    else dispatch_sync(dispatch_get_main_queue(), work);
    return result;
}

int aether_ui_canvas_write_png_impl(int canvas_id, const char* path,
                                     int width, int height) {
    CanvasState* cs = get_canvas_state(canvas_id);
    if (!cs || !path || width <= 0 || height <= 0) return 0;
    // The same rendered bitmap read_pixel reads; the image is a snapshot of it.
    CGContextRef cg = canvas_rb_get(cs, width, height);
    if (!cg) return 0;
    CGImageRef img = CGBitmapContextCreateImage(cg);
    canvas_rb_unlock();
    if (!img) return 0;
    NSString* p = [NSString stringWithUTF8String:path];
    NSURL* url = [NSURL fileURLWithPath:p];
    CGImageDestinationRef dest = CGImageDestinationCreateWithURL(
        (__bridge CFURLRef)url, (__bridge CFStringRef)@"public.png", 1, NULL);
    if (!dest) { CGImageRelease(img); return 0; }
    CGImageDestinationAddImage(dest, img, NULL);
    BOOL ok = CGImageDestinationFinalize(dest);
    CFRelease(dest);
    CGImageRelease(img);
    return ok ? 1 : 0;
}

// Headless one-shot snapshot: write every canvas to <dir>/canvas_<id>.png at
// its natural (creation) size, through the offscreen write_png path. Lets an
// app's rendered scene be captured with no window/driver/display — used by
// aether_ui_app_run_raw when AETHER_UI_SNAPSHOT_DIR is set.
// Deliver each canvas its natural size through on_resize, and lay the view out
// at that size, so a vg scene that maps its viewBox to the allocation has a
// non-degenerate one before the first headless frame.
static void aeui_prime_canvases(void) {
    for (int id = 1; id <= canvas_state_count; id++) {
        CanvasState* cs = get_canvas_state(id);
        if (!cs) continue;
        int w = cs->created_w > 0 ? cs->created_w : 512;
        int h = cs->created_h > 0 ? cs->created_h : 512;
        UIView* v = (__bridge UIView*)aether_ui_get_widget(cs->widget_handle);
        if (v) { v.frame = CGRectMake(0, 0, w, h); [v layoutIfNeeded]; }
        if (cs->on_resize && cs->on_resize->fn)
            ((void(*)(void*, double, double))cs->on_resize->fn)(   /* doubles: #94 */
                cs->on_resize->env, (double)w, (double)h);
    }
}

static void aeui_snapshot_canvases(const char* dir) {
    for (int id = 1; id <= canvas_state_count; id++) {
        CanvasState* cs = get_canvas_state(id);
        if (!cs) continue;
        int w = cs->created_w > 0 ? cs->created_w : 512;
        int h = cs->created_h > 0 ? cs->created_h : 512;
        char path[1024];
        snprintf(path, sizeof(path), "%s/canvas_%d.png", dir, id);
        aether_ui_canvas_write_png_impl(id, path, w, h);
    }
}

void aether_ui_canvas_draw_image_impl_ptr(int canvas_id, double x, double y,
                                          int iw, int ih,
                                          const unsigned char* rgba, int byte_len) {
    aether_ui_canvas_draw_image_impl(canvas_id, x, y, iw, ih, rgba, byte_len);
}

/* ptr-typed twin of the scaled blit, mirroring draw_image_impl_ptr: the
   Aether type system distinguishes string vs ptr, C does not. */
void aether_ui_canvas_draw_image_scaled_impl_ptr(int canvas_id, double x, double y,
                                                 double dw, double dh, int iw, int ih,
                                                 const unsigned char* rgba, int byte_len) {
    aether_ui_canvas_draw_image_scaled_impl(canvas_id, x, y, dw, dh, iw, ih, rgba, byte_len);
}

// No retained paint surface on this backend yet (Stage 2.5b), so there is
// nothing to sample. -1 = "cannot answer", distinct from 0 = "painted
// nothing".
int aether_ui_canvas_painted_pixels_impl(int canvas_id) {
    (void)canvas_id;
    return -1;
}

// --- Timers — NSTimer on the main run loop, firing the closure each tick ----
// This is what drives vg.live's refresh loop (scene_set_refreshing) and any
// app animation; without it a refreshing scene never repaints. 1-based ids into
// a keep-alive array; cancel invalidates in place.
static NSMutableArray<NSTimer*>* g_timers = nil;

int aether_ui_timer_create_impl(int interval_ms, void* boxed_closure) {
    if (!boxed_closure) return 0;
    if (!g_timers) g_timers = [NSMutableArray array];
    AeClosure* c = (AeClosure*)boxed_closure;
    NSTimeInterval iv = (interval_ms > 0 ? interval_ms : 1) / 1000.0;
    NSTimer* t = [NSTimer scheduledTimerWithTimeInterval:iv repeats:YES
        block:^(NSTimer* timer) {
            (void)timer;
            if (c && c->fn) ((void(*)(void*))c->fn)(c->env);
        }];
    [g_timers addObject:t];
    return (int)g_timers.count;   // 1-based id
}

void aether_ui_timer_cancel_impl(int timer_id) {
    if (!g_timers || timer_id < 1 || timer_id > (int)g_timers.count) return;
    NSTimer* t = g_timers[timer_id - 1];
    if ((id)t != [NSNull null]) [t invalidate];
}

// --- Frame clock — CADisplayLink (aether_ui_backend.h, "One-shot timer and
// the frame clock"). On the main run loop in the common modes, so it keeps
// ticking while a scroll view tracks a finger. iOS pauses a display link while
// the app is in the background; the shared fallback drives frames from a
// timer then, as on the desktop. ProMotion screens report up to 120 Hz in
// maximumFramesPerSecond; without a preferredFrameRateRange the link runs at
// the display's default rate.
static CADisplayLink* g_frame_link = nil;

@interface AetherFrameTarget : NSObject
- (void)tick:(CADisplayLink*)link;
@end

@implementation AetherFrameTarget
- (void)tick:(CADisplayLink*)link {
    if (link != g_frame_link) return;
    aether_ui_frame_dispatch(link.timestamp * 1000.0, CACurrentMediaTime() * 1000.0);
}
@end

int aether_ui_frame_clock_start_impl(void) {
    if (g_frame_link) return 1;
    CADisplayLink* l = [CADisplayLink displayLinkWithTarget:[[AetherFrameTarget alloc] init]
                                                   selector:@selector(tick:)];
    if (!l) return 0;
    [l addToRunLoop:[NSRunLoop mainRunLoop] forMode:NSRunLoopCommonModes];
    g_frame_link = l;
    return 1;
}

void aether_ui_frame_clock_stop_impl(void) {
    if (!g_frame_link) return;
    [g_frame_link invalidate];   // safe from inside its own tick
    g_frame_link = nil;
}

const char* aether_ui_frame_clock_name_impl(void) { return "cadisplaylink"; }

int aether_ui_frame_clock_hz_impl(void) {
    NSInteger hz = [UIScreen mainScreen].maximumFramesPerSecond;
    return hz >= 1 ? (int)hz : 60;
}

// --- Native list (NSTableView-backed on AppKit) -----------------------------
// The AppKit backend added a native windowed list; the UIKit equivalent is a
// UITableView/UICollectionView with cell reuse, a later pass. Report NOT
// available so apps fall back to the portable stack/scroll vlist, and stub the
// rest so the ABI links.
int aether_ui_native_list_available_impl(void) { return 0; }
int aether_ui_native_list_create_impl(int horizontal, int window_rows) {
    (void)horizontal; (void)window_rows; return 0;
}
void aether_ui_native_list_set_row_builder_impl(int handle, void* builder) {
    (void)handle; (void)builder;
}
void aether_ui_native_list_set_count_impl(int handle, int count) {
    (void)handle; (void)count;
}
void aether_ui_native_list_scroll_to_impl(int handle, int index) {
    (void)handle; (void)index;
}
int aether_ui_native_list_first_visible_impl(int handle) { (void)handle; return 0; }


// ===========================================================================
// Pass 6 — styling, layout setters, CSS classes, widget introspection, system.
// UIView.layer for visual styling; UIStackView for alignment/distribution;
// per-widget CSS-class + type from the registry; UIPasteboard/UIApplication/
// UITraitCollection for system bits. Mirrors the AppKit backend section-for-
// section where a direct UIKit equivalent exists.
// ===========================================================================

static UIColor* aeui_color(double r, double g, double b, double a) {
    return [UIColor colorWithRed:r green:g blue:b alpha:a];
}

// Current font of a text-bearing view (label/button/field/textview), or nil.
static UIFont* aeui_view_font(UIView* v) {
    if ([v isKindOfClass:[UILabel class]])     return ((UILabel*)v).font;
    if ([v isKindOfClass:[UIButton class]])    return ((UIButton*)v).titleLabel.font;
    if ([v isKindOfClass:[UITextField class]]) return ((UITextField*)v).font;
    if ([v isKindOfClass:[UITextView class]])  return ((UITextView*)v).font;
    return nil;
}
static void aeui_set_view_font(UIView* v, UIFont* f) {
    if (!f) return;
    if ([v isKindOfClass:[UILabel class]])     ((UILabel*)v).font = f;
    else if ([v isKindOfClass:[UIButton class]])    ((UIButton*)v).titleLabel.font = f;
    else if ([v isKindOfClass:[UITextField class]]) ((UITextField*)v).font = f;
    else if ([v isKindOfClass:[UITextView class]])  ((UITextView*)v).font = f;
}

// --- Visual styling (UIView.layer) ------------------------------------------
void aether_ui_set_bg_color(int handle, double r, double g, double b, double a) {
    UIView* v = (__bridge UIView*)aether_ui_get_widget(handle);
    if (!v) return;
    v.backgroundColor = aeui_color(r, g, b, a);
    objc_setAssociatedObject(v, "aeui_styled_bg",   // styled_* readback (packed RGB)
        @((((int)(r*255)&255)<<16) | (((int)(g*255)&255)<<8) | ((int)(b*255)&255)),
        OBJC_ASSOCIATION_RETAIN_NONATOMIC);
}
void aether_ui_set_bg_color_ctx(void* ctx, double r, double g, double b, double a) {
    aether_ui_set_bg_color((int)(intptr_t)ctx, r, g, b, a);
}
void aether_ui_set_corner_radius(int handle, double radius) {
    UIView* v = (__bridge UIView*)aether_ui_get_widget(handle);
    if (!v) return;
    v.layer.cornerRadius = radius;
    v.clipsToBounds = YES;
}
void aether_ui_set_corner_radius_ctx(void* ctx, double radius) {
    aether_ui_set_corner_radius((int)(intptr_t)ctx, radius);
}

// A UIButtonTypeSystem button is flat already: a tinted title on the
// ground, no frame. Flat takes off any face a style gave it; the frame a
// desktop backend puts back for 0 has no counterpart here.
void aether_ui_button_set_flat(int handle, int on) {
    UIView* v = (__bridge UIView*)aether_ui_get_widget(handle);
    if (!v || ![v isKindOfClass:[UIButton class]]) return;
    if (on) { v.backgroundColor = nil; v.layer.borderWidth = 0; }
}
void aether_ui_button_set_flat_ctx(void* ctx, int on) {
    aether_ui_button_set_flat((int)(intptr_t)ctx, on);
}

static const char kTextOverride;   // a caption the display replaced

// The disclosure: the chevron symbol a UITableView's outline rows show,
// tinted by the theme. The title is cleared so the glyph does not sit
// beside the chevron, and kept on the view (aeuiTextOverride) because the
// driver and VoiceOver read it.
void aether_ui_button_set_disclosure(int handle, int expanded) {
    UIView* v = (__bridge UIView*)aether_ui_get_widget(handle);
    if (!v || ![v isKindOfClass:[UIButton class]]) return;
    UIButton* b = (UIButton*)v;
    UIImage* img = [UIImage systemImageNamed:(expanded ? @"chevron.down" : @"chevron.right")];
    if (!img) return;   // no symbol: the caption stays what it was
    NSString* kept = [b currentTitle];
    if (kept) {
        objc_setAssociatedObject(b, &kTextOverride, kept,
                                 OBJC_ASSOCIATION_RETAIN_NONATOMIC);
        [b setAccessibilityLabel:kept];
    }
    [b setImage:img forState:UIControlStateNormal];
    [b setTitle:@"" forState:UIControlStateNormal];
}
void aether_ui_button_set_disclosure_ctx(void* ctx, int expanded) {
    aether_ui_button_set_disclosure((int)(intptr_t)ctx, expanded);
}
void aether_ui_set_opacity(int handle, double opacity) {
    UIView* v = (__bridge UIView*)aether_ui_get_widget(handle);
    if (!v) return;
    v.alpha = opacity;
    objc_setAssociatedObject(v, "aeui_styled_opacity", @((int)(opacity * 100) + 1),
                             OBJC_ASSOCIATION_RETAIN_NONATOMIC);
}
void aether_ui_set_opacity_ctx(void* ctx, double opacity) {
    aether_ui_set_opacity((int)(intptr_t)ctx, opacity);
}
void aether_ui_set_border(int handle, double width, double r, double g, double b) {
    UIView* v = (__bridge UIView*)aether_ui_get_widget(handle);
    if (!v) return;
    v.layer.borderWidth = width;
    if (width > 0.0) v.layer.borderColor = aeui_color(r, g, b, 1.0).CGColor;
    objc_setAssociatedObject(v, "aeui-styled-border",
        @(((int)width << 24) | 0x40000000
          | (((int)(r*255)&255)<<16) | (((int)(g*255)&255)<<8) | ((int)(b*255)&255)),
        OBJC_ASSOCIATION_RETAIN_NONATOMIC);
}
void aether_ui_set_bg_gradient(int handle, double r1, double g1, double b1,
                               double r2, double g2, double b2, int vertical) {
    UIView* v = (__bridge UIView*)aether_ui_get_widget(handle);
    if (!v) return;
    CAGradientLayer* grad = [CAGradientLayer layer];
    grad.frame = v.bounds;
    grad.colors = @[ (id)aeui_color(r1, g1, b1, 1.0).CGColor,
                     (id)aeui_color(r2, g2, b2, 1.0).CGColor ];
    if (vertical) { grad.startPoint = CGPointMake(0.5, 0.0); grad.endPoint = CGPointMake(0.5, 1.0); }
    else          { grad.startPoint = CGPointMake(0.0, 0.5); grad.endPoint = CGPointMake(1.0, 0.5); }
    // NOTE: CALayer has no autoresizingMask on iOS; the gradient is sized to the
    // view's current bounds and does not track later resizes (pass-N refinement
    // would update grad.frame in a layoutSubviews override).
    [v.layer insertSublayer:grad atIndex:0];
}

// --- Text colour + fonts ----------------------------------------------------
void aether_ui_set_text_color(int handle, double r, double g, double b) {
    UIView* v = (__bridge UIView*)aether_ui_get_widget(handle);
    if (!v) return;
    UIColor* c = aeui_color(r, g, b, 1.0);
    if ([v isKindOfClass:[UILabel class]])          ((UILabel*)v).textColor = c;
    else if ([v isKindOfClass:[UIButton class]])    [(UIButton*)v setTitleColor:c forState:UIControlStateNormal];
    else if ([v isKindOfClass:[UITextField class]]) ((UITextField*)v).textColor = c;
    else if ([v isKindOfClass:[UITextView class]])  ((UITextView*)v).textColor = c;
    aeui_view_redecorate(v);
    objc_setAssociatedObject(v, "aeui_styled_fg",
        @((((int)(r*255)&255)<<16) | (((int)(g*255)&255)<<8) | ((int)(b*255)&255)),
        OBJC_ASSOCIATION_RETAIN_NONATOMIC);
}
void aether_ui_set_text_color_ctx(void* ctx, double r, double g, double b) {
    aether_ui_set_text_color((int)(intptr_t)ctx, r, g, b);
}
void aether_ui_set_font_size(int handle, double size) {
    UIView* v = (__bridge UIView*)aether_ui_get_widget(handle);
    UIFont* f = aeui_view_font(v);
    // 0 is the platform's own size for the kind of view.
    if (size <= 0) size = [v isKindOfClass:[UILabel class]] ? [UIFont labelFontSize] : [UIFont systemFontSize];
    if (f) aeui_set_view_font(v, [f fontWithSize:size]);
    aeui_view_redecorate(v);
}
void aether_ui_set_font_size_ctx(void* ctx, double size) {
    aether_ui_set_font_size((int)(intptr_t)ctx, size);
}
void aether_ui_set_font_bold(int handle, int bold) {
    UIView* v = (__bridge UIView*)aether_ui_get_widget(handle);
    UIFont* f = aeui_view_font(v);
    if (!f) return;
    UIFontDescriptor* d = f.fontDescriptor;
    UIFontDescriptorSymbolicTraits tr = d.symbolicTraits;
    if (bold) tr |= UIFontDescriptorTraitBold; else tr &= ~UIFontDescriptorTraitBold;
    UIFontDescriptor* nd = [d fontDescriptorWithSymbolicTraits:tr];
    if (nd) aeui_set_view_font(v, [UIFont fontWithDescriptor:nd size:f.pointSize]);
    objc_setAssociatedObject(v, "aeui_styled_weight", @(bold ? 1 : 0),
                             OBJC_ASSOCIATION_RETAIN_NONATOMIC);
    aeui_view_redecorate(v);
}

void aether_ui_set_font_italic(int handle, int italic) {
    UIView* v = (__bridge UIView*)aether_ui_get_widget(handle);
    if (![v isKindOfClass:[UILabel class]]) return;
    UIFont* f = aeui_view_font(v);
    if (!f) return;
    UIFontDescriptor* d = f.fontDescriptor;
    UIFontDescriptorSymbolicTraits tr = d.symbolicTraits;
    if (italic) tr |= UIFontDescriptorTraitItalic; else tr &= ~UIFontDescriptorTraitItalic;
    UIFontDescriptor* nd = [d fontDescriptorWithSymbolicTraits:tr];
    if (nd) aeui_set_view_font(v, [UIFont fontWithDescriptor:nd size:f.pointSize]);
    NSNumber* ts = objc_getAssociatedObject(v, "aeui_text_style");
    int t = ((ts ? ts.intValue : 0) & ~1) | (italic ? 1 : 0) | 8;
    objc_setAssociatedObject(v, "aeui_text_style", @(t), OBJC_ASSOCIATION_RETAIN_NONATOMIC);
    aeui_view_redecorate(v);
}

void aether_ui_set_text_decoration(int handle, int underline, int strike) {
    UIView* v = (__bridge UIView*)aether_ui_get_widget(handle);
    if (![v isKindOfClass:[UILabel class]]) return;
    NSNumber* ts = objc_getAssociatedObject(v, "aeui_text_style");
    int t = ((ts ? ts.intValue : 0) & ~6) | (underline ? 2 : 0) | (strike ? 4 : 0) | 8;
    objc_setAssociatedObject(v, "aeui_text_style", @(t), OBJC_ASSOCIATION_RETAIN_NONATOMIC);
    aeui_view_redecorate(v);
}

int aether_ui_styled_text_style_impl(int handle) {
    UIView* v = (__bridge UIView*)aether_ui_get_widget(handle);
    if (!v) return -1;
    NSNumber* ts = objc_getAssociatedObject(v, "aeui_text_style");
    if (!ts) return -1;
    int t = ts.intValue;
    // The lines as the label has them, not as they were asked for.
    if ([v isKindOfClass:[UILabel class]] && ((UILabel*)v).attributedText.length) {
        NSDictionary* at = [((UILabel*)v).attributedText attributesAtIndex:0 effectiveRange:NULL];
        t &= ~6;
        if ([at[NSUnderlineStyleAttributeName] intValue]) t |= 2;
        if ([at[NSStrikethroughStyleAttributeName] intValue]) t |= 4;
    }
    return t;
}

void aether_ui_text_set_decor(int handle, int top, int top_rgb, int right, int right_rgb,
                              int bottom, int bottom_rgb, int left, int left_rgb,
                              double bar, int bar_rgb, int corner_rgb) {
    UIView* v = (__bridge UIView*)aether_ui_get_widget(handle);
    if (![v isKindOfClass:[AetherUILabel class]]) return;
    AeuiLabelDecor* d = [(AetherUILabel*)v aeuiDecor];
    int ev[8] = {top, top_rgb, right, right_rgb, bottom, bottom_rgb, left, left_rgb};
    memcpy(d->e, ev, sizeof(ev));
    if (bar > 1.0) bar = 1.0;
    if (bar < -1.0) bar = -1.0;
    d->bar = bar;
    d->bar_rgb = bar_rgb;
    d->corner = corner_rgb;
    int any = bar != 0.0 || corner_rgb >= 0;
    for (int k = 0; k < 4; k++) if (ev[k * 2] > 0) any = 1;
    d->any = any;
    [v setNeedsDisplay];
}

int aether_ui_text_decor_get_impl(int handle, int* edges, double* bar, int* bar_rgb, int* corner_rgb) {
    UIView* v = (__bridge UIView*)aether_ui_get_widget(handle);
    if (![v isKindOfClass:[AetherUILabel class]]) return 0;
    AeuiLabelDecor* d = [(AetherUILabel*)v aeuiDecor];
    if (!d->any) return 0;
    memcpy(edges, d->e, sizeof(d->e));
    *bar = d->bar;
    *bar_rgb = d->bar_rgb;
    *corner_rgb = d->corner;
    return 1;
}
void aether_ui_set_font_bold_ctx(void* ctx, int bold) {
    aether_ui_set_font_bold((int)(intptr_t)ctx, bold);
}
void aether_ui_set_font_family(int handle, const char* family) {
    UIView* v = (__bridge UIView*)aether_ui_get_widget(handle);
    UIFont* f = aeui_view_font(v);
    if (!f || !family) return;
    // An empty family takes the widget's own back (the system font, its size
    // and weight kept).
    if (!family[0]) {
        BOOL bold = (f.fontDescriptor.symbolicTraits & UIFontDescriptorTraitBold) != 0;
        aeui_set_view_font(v, [UIFont systemFontOfSize:f.pointSize weight:bold ? UIFontWeightBold : UIFontWeightRegular]);
        objc_setAssociatedObject(v, "aeui_styled_family", nil, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
        return;
    }
    UIFont* nf = [UIFont fontWithName:[NSString stringWithUTF8String:family] size:f.pointSize];
    if (nf) aeui_set_view_font(v, nf);
    objc_setAssociatedObject(v, "aeui_styled_family",
        [NSString stringWithUTF8String:family], OBJC_ASSOCIATION_RETAIN_NONATOMIC);
}
// text_measure: the string set in the label's own font.
int aether_ui_text_measure_impl(int handle, const char* text) {
    UIView* v = (__bridge UIView*)aether_ui_get_widget(handle);
    if (![v isKindOfClass:[UILabel class]]) return 0;
    UIFont* f = ((UILabel*)v).font ?: [UIFont systemFontOfSize:[UIFont labelFontSize]];
    NSString* s = [NSString stringWithUTF8String:text ? text : ""] ?: @"";
    return (int)ceil([s sizeWithAttributes:@{NSFontAttributeName: f}].width);
}

int aether_ui_text_measure_height_impl(int handle, const char* text, int width) {
    UIView* v = (__bridge UIView*)aether_ui_get_widget(handle);
    if (![v isKindOfClass:[UILabel class]]) return 0;
    UIFont* f = ((UILabel*)v).font ?: [UIFont systemFontOfSize:[UIFont labelFontSize]];
    NSString* s = [NSString stringWithUTF8String:text ? text : ""] ?: @"";
    if ([s length] == 0) s = @" ";
    CGFloat wmax = width > 0 ? (CGFloat)width : CGFLOAT_MAX;
    CGRect r = [s boundingRectWithSize:CGSizeMake(wmax, CGFLOAT_MAX)
                               options:NSStringDrawingUsesLineFragmentOrigin
                            attributes:@{NSFontAttributeName: f} context:nil];
    return (int)ceil(r.size.height);
}

void aether_ui_text_set_string(int handle, const char* text) {
    UIView* v = (__bridge UIView*)aether_ui_get_widget(handle);
    NSString* s = [NSString stringWithUTF8String:text ? text : ""];
    if ([v isKindOfClass:[UILabel class]]) {
        ((UILabel*)v).text = s;
        aeui_uilabel_redecorate((UILabel*)v);
    }
    else if ([v isKindOfClass:[UIButton class]])    [(UIButton*)v setTitle:s forState:UIControlStateNormal];
    else if ([v isKindOfClass:[UITextField class]]) ((UITextField*)v).text = s;
    else if ([v isKindOfClass:[UITextView class]])  ((UITextView*)v).text = s;
}

// --- Stack alignment / distribution -----------------------------------------
// The DSL passes a small enum; clamp into UIKit's ranges. Exact cross-backend
// parity of the numeric values is approximate (AppKit's NSStackView enums
// differ) — refined per-app as specs pin it.
void aether_ui_set_alignment(int handle, int alignment) {
    UIView* v = (__bridge UIView*)aether_ui_get_widget(handle);
    if (v && [v isKindOfClass:[UIStackView class]]) {
        if (alignment < 0) alignment = 0;
        if (alignment > (int)UIStackViewAlignmentTrailing) alignment = (int)UIStackViewAlignmentFill;
        ((UIStackView*)v).alignment = (UIStackViewAlignment)alignment;
    } else if (v && [v isKindOfClass:[UILabel class]]) {
        ((UILabel*)v).textAlignment = alignment == 1 ? NSTextAlignmentCenter
                                    : alignment == 2 ? NSTextAlignmentRight
                                                     : NSTextAlignmentLeft;
    }
}
void aether_ui_set_distribution(int handle, int distribution) {
    UIView* v = (__bridge UIView*)aether_ui_get_widget(handle);
    if (v && [v isKindOfClass:[UIStackView class]]) {
        if (distribution < 0) distribution = 0;
        if (distribution > (int)UIStackViewDistributionEqualCentering) distribution = 0;
        ((UIStackView*)v).distribution = (UIStackViewDistribution)distribution;
    }
}

// --- Size / margins / match-parent ------------------------------------------
// A second width()/height() moves the constraint the first one made rather
// than adding a rival: two required == on one axis conflict and UIKit breaks
// whichever it likes (a widened grid column kept its old width).
static void aeui_own_size(UIView* v, int vertical, int px) {
    NSString* ident = vertical ? @"aeui-height" : @"aeui-width";
    NSLayoutAttribute attr = vertical ? NSLayoutAttributeHeight : NSLayoutAttributeWidth;
    for (NSLayoutConstraint* c in v.constraints) {
        if (c.firstItem == v && c.firstAttribute == attr && c.secondItem == nil
            && c.isActive && [c.identifier isEqualToString:ident]) {
            c.constant = px;
            return;
        }
    }
    NSLayoutConstraint* c = vertical ? [v.heightAnchor constraintEqualToConstant:px]
                                     : [v.widthAnchor constraintEqualToConstant:px];
    c.identifier = ident;
    c.active = YES;
}
void aether_ui_set_width(int handle, int width) {
    UIView* v = (__bridge UIView*)aether_ui_get_widget(handle);
    if (v && width > 0) aeui_own_size(v, 0, width);
}
void aether_ui_set_height(int handle, int height) {
    UIView* v = (__bridge UIView*)aether_ui_get_widget(handle);
    if (v && height > 0) aeui_own_size(v, 1, height);
}
static void aeui_apply_margins(UIView* v, int top, int right, int bottom, int left) {
    if (!v) return;
    v.layoutMargins = UIEdgeInsetsMake(top, left, bottom, right);
    if ([v isKindOfClass:[UIStackView class]])
        ((UIStackView*)v).layoutMarginsRelativeArrangement = YES;
}
void aether_ui_set_margin(int handle, int top, int right, int bottom, int left) {
    aeui_apply_margins((__bridge UIView*)aether_ui_get_widget(handle), top, right, bottom, left);
}
void aether_ui_set_margin_ctx(void* ctx, int top, int right, int bottom, int left) {
    aeui_apply_margins((__bridge UIView*)aether_ui_get_widget((int)(intptr_t)ctx),
                       top, right, bottom, left);
}
void aether_ui_set_edge_insets(int handle, double top, double right, double bottom, double left) {
    aeui_apply_margins((__bridge UIView*)aether_ui_get_widget(handle),
                       (int)top, (int)right, (int)bottom, (int)left);
}
void aether_ui_match_parent_width(int handle) {
    UIView* v = (__bridge UIView*)aether_ui_get_widget(handle);
    if (v && v.superview) [v.widthAnchor constraintEqualToAnchor:v.superview.widthAnchor].active = YES;
}
void aether_ui_match_parent_height(int handle) {
    UIView* v = (__bridge UIView*)aether_ui_get_widget(handle);
    if (v && v.superview) [v.heightAnchor constraintEqualToAnchor:v.superview.heightAnchor].active = YES;
}

// --- RTL, tooltip (→ a11y hint on iOS) --------------------------------------
void aether_ui_set_rtl(int handle, int on) {
    UIView* v = (__bridge UIView*)aether_ui_get_widget(handle);
    if (v) v.semanticContentAttribute = on ? UISemanticContentAttributeForceRightToLeft
                                            : UISemanticContentAttributeForceLeftToRight;
}
void aether_ui_set_tooltip(int handle, const char* text) {
    UIView* v = (__bridge UIView*)aether_ui_get_widget(handle);
    if (!v) return;
    v.accessibilityHint = (text && text[0]) ? [NSString stringWithUTF8String:text] : nil;
    aeui_tooltip_note(handle, text);
}
void aether_ui_set_tooltip_ctx(void* ctx, const char* text) {
    aether_ui_set_tooltip((int)(intptr_t)ctx, text);
}

// --- Flex weight — a weighted child soaks up slack --------------------------
void aether_ui_widget_weight_impl(int handle, int n) {
    UIView* v = (__bridge UIView*)aether_ui_get_widget(handle);
    if (!v) return;
    UILayoutPriority p = n > 0 ? (UILayoutPriorityDefaultLow - 1) : UILayoutPriorityDefaultHigh;
    [v setContentHuggingPriority:p forAxis:UILayoutConstraintAxisHorizontal];
    [v setContentHuggingPriority:p forAxis:UILayoutConstraintAxisVertical];
}

// --- CSS classes (per-widget, space-separated; drives selectors + the driver)
// A class is a name the driver reads back, and on GTK4 a stylesheet's hook.
// One has a look here as well: .aui-row-selected, the listbox's selection,
// which every list on every backend has to show. The system fill is the
// tint an iOS list draws under a selected cell; the row's own colour is
// kept and comes back when the selection leaves.
static void aeui_class_visual(int handle, const char* cls, int on) {
    if (strcmp(cls, "aui-row-selected") != 0) return;
    UIView* v = (__bridge UIView*)aether_ui_get_widget(handle);
    if (!v) return;
    if (on) {
        if (!objc_getAssociatedObject(v, "aeui-row-orig"))
            objc_setAssociatedObject(v, "aeui-row-orig", v.backgroundColor ?: [NSNull null],
                                     OBJC_ASSOCIATION_RETAIN_NONATOMIC);
        v.backgroundColor = [UIColor tertiarySystemFillColor];
    } else {
        id orig = objc_getAssociatedObject(v, "aeui-row-orig");
        if (orig) {
            v.backgroundColor = (orig == [NSNull null]) ? nil : orig;
            objc_setAssociatedObject(v, "aeui-row-orig", nil, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
        }
    }
}

void aether_ui_widget_add_css_class_impl(int handle, const char* cls) {
    if (handle < 1 || handle > widget_count || !cls || !cls[0]) return;
    char* cur = widget_classes[handle - 1];
    if (!cur) { widget_classes[handle - 1] = strdup(cls); aeui_class_visual(handle, cls, 1); return; }
    // Already present? (whole-token match)
    size_t clen = strlen(cls);
    const char* p = cur;
    while (*p) {
        while (*p == ' ') p++;
        const char* start = p;
        while (*p && *p != ' ') p++;
        if ((size_t)(p - start) == clen && strncmp(start, cls, clen) == 0) return;
    }
    size_t n = strlen(cur) + 1 + clen + 1;
    char* joined = (char*)malloc(n);
    snprintf(joined, n, "%s %s", cur, cls);
    free(cur);
    widget_classes[handle - 1] = joined;
    aeui_class_visual(handle, cls, 1);
}
void aether_ui_widget_remove_css_class_impl(int handle, const char* cls) {
    if (handle < 1 || handle > widget_count || !cls || !cls[0]) return;
    char* cur = widget_classes[handle - 1];
    if (!cur) return;
    size_t clen = strlen(cls);
    char* out = (char*)malloc(strlen(cur) + 1);
    out[0] = '\0';
    const char* p = cur;
    while (*p) {
        while (*p == ' ') p++;
        const char* start = p;
        while (*p && *p != ' ') p++;
        size_t tlen = (size_t)(p - start);
        if (tlen == 0) continue;
        if (tlen == clen && strncmp(start, cls, clen) == 0) continue;  // drop it
        if (out[0]) strcat(out, " ");
        strncat(out, start, tlen);
    }
    free(cur);
    widget_classes[handle - 1] = out[0] ? out : (free(out), (char*)NULL);
    aeui_class_visual(handle, cls, 0);
}
const char* aether_ui_widget_classes_impl(int handle) {
    if (handle < 1 || handle > widget_count) return "";
    char* c = widget_classes[handle - 1];
    return c ? c : "";
}

// --- Widget introspection ---------------------------------------------------
int aether_ui_widget_count_impl(void) { return widget_count; }
const char* aether_ui_widget_kind_impl(int handle) { return aeui_kind_name(get_widget_type(handle)); }
int aether_ui_widget_parent_impl(int handle) {
    UIView* v = (__bridge UIView*)aether_ui_get_widget(handle);
    if (!v) return 0;
    // The nearest REGISTERED ancestor, as GTK4 and AppKit answer: UIKit
    // interposes untracked views (a scroll view's content, a stack's
    // wrappers), and stopping at the raw superview reported 0 for anything
    // inside one -- which cut ui.widget_shortcut's descendant walk short.
    for (UIView* p = v.superview; p; p = p.superview) {
        int h = aether_ui_handle_for_widget((__bridge void*)p);
        if (h > 0) return h;
    }
    return 0;
}

// --- System: URL open, dark mode, clipboard ---------------------------------
void aether_ui_open_url_impl(const char* url) {
    if (!url || !url[0]) return;
    // Headless: record, never launch (GET /opened_urls lists them).
    if (aeui_is_headless()) { aether_ui_opened_url_record(url); return; }
    NSURL* u = [NSURL URLWithString:[NSString stringWithUTF8String:url]];
    if (!u) return;
    if ([UIApplication respondsToSelector:@selector(sharedApplication)]) {
        UIApplication* app = [UIApplication sharedApplication];
        if (app) [app openURL:u options:@{} completionHandler:nil];
    }
}
// Printing a PDF: UIKit's print interaction over the file itself.
int aether_ui_print_pdf_impl(const char* path, const char* title) {
    if (!path || !path[0]) return 0;
    if (aether_ui_print_records()) { aether_ui_printed_record(path, title ? title : ""); return 1; }
    NSURL* u = [NSURL fileURLWithPath:[NSString stringWithUTF8String:path]];
    if (![UIPrintInteractionController canPrintURL:u]) return 0;
    UIPrintInteractionController* pc = [UIPrintInteractionController sharedPrintController];
    UIPrintInfo* info = [UIPrintInfo printInfo];
    info.outputType = UIPrintInfoOutputGeneral;
    if (title && title[0]) info.jobName = [NSString stringWithUTF8String:title];
    pc.printInfo = info;
    pc.printingItem = u;
    [pc presentAnimated:YES completionHandler:nil];
    return 1;
}

int aether_ui_dark_mode_check(void) {
    // The app's choice, then the driver's steer, then the device: the screen's
    // traits, which a window's own style (below) does not change.
    int ov = aether_ui_appearance_override_get();
    if (ov >= 0) return ov;
    if (@available(iOS 13.0, *)) {
        return UIScreen.mainScreen.traitCollection.userInterfaceStyle
               == UIUserInterfaceStyleDark ? 1 : 0;
    }
    return 0;
}
char* aether_ui_clipboard_read_impl(void) {
    if (aether_ui_clipboard_is_headless()) return aether_ui_clipboard_headless_read();
    NSString* s = UIPasteboard.generalPasteboard.string;
    return strdup(s ? s.UTF8String : "");
}
int aether_ui_clipboard_write_impl(const char* text) {
    if (aether_ui_clipboard_is_headless()) { aether_ui_clipboard_headless_write(text); return 1; }
    NSInteger before = UIPasteboard.generalPasteboard.changeCount;
    UIPasteboard.generalPasteboard.string =
        [NSString stringWithUTF8String:text ? text : ""];
    return UIPasteboard.generalPasteboard.changeCount != before;
}

// A phone's files are each app's own, passed on by its share sheet: there is
// no path to hand over, and no file manager to show one in.
int aether_ui_clipboard_write_files_impl(const char* joined, int cut) { (void)joined; (void)cut; return 0; }
int aether_ui_clipboard_files_cut_impl(void) { return 0; }
char* aether_ui_clipboard_read_files_impl(void) { return strdup(""); }
int aether_ui_clipboard_write_png_impl(const unsigned char* png, int len) { (void)png; (void)len; return 0; }
unsigned char* aether_ui_clipboard_read_png_impl(int* out_len) { *out_len = 0; return NULL; }
int aether_ui_reveal_impl(const char* path) { (void)path; return 0; }
int aether_ui_open_with_impl(const char* path, const char* app) { (void)path; (void)app; return 0; }

void aether_ui_keep_screen_on_impl(int on) { UIApplication.sharedApplication.idleTimerDisabled = on != 0; }
int aether_ui_screen_kept_on_impl(void) { return UIApplication.sharedApplication.idleTimerDisabled; }

// Nowhere for what is playing yet: iOS has MediaPlayer, as macOS.
int aeui_media_show(const AeuiNowPlaying* now, int what) { (void)now; (void)what; return 0; }

int aether_ui_battery_impl(int* plugged_in) {
    UIDevice* d = UIDevice.currentDevice;
    d.batteryMonitoringEnabled = YES;
    *plugged_in = d.batteryState != UIDeviceBatteryStateUnplugged;
    return d.batteryLevel < 0 ? -1 : (int)lround(d.batteryLevel * 100);   // -1 in the simulator
}

// An iPad has no Taptic Engine, and UIKit doesn't say.
int aether_ui_haptic_impl(int kind) {
    if (UIDevice.currentDevice.userInterfaceIdiom != UIUserInterfaceIdiomPhone) return 0;
    if (kind == AEUI_HAPTIC_TAP) {
        [[[UIImpactFeedbackGenerator alloc] initWithStyle:UIImpactFeedbackStyleMedium] impactOccurred];
    } else if (kind == AEUI_HAPTIC_SELECTION) {
        [[UISelectionFeedbackGenerator new] selectionChanged];
    } else {
        [[UINotificationFeedbackGenerator new] notificationOccurred:
            kind == AEUI_HAPTIC_SUCCESS ? UINotificationFeedbackTypeSuccess
            : kind == AEUI_HAPTIC_WARNING ? UINotificationFeedbackTypeWarning : UINotificationFeedbackTypeError];
    }
    return 1;
}


// ===========================================================================
// Pass 6 wave 2 — reactive state (cells, observers, property bindings).
// Platform-agnostic subsystem lifted from the AppKit backend: it only calls the
// widget setters (text_set_string / set_enabled / widget_set_hidden /
// textfield_get/set_text), all of which are real here. Two-way bind_value wires
// UITextField's EditingChanged back into the string cell (a programmatic
// .text set does NOT refire EditingChanged on iOS, so no bounce guard needed).
// ===========================================================================
enum { AEUI_STATE_FLOAT = 0, AEUI_STATE_INT = 1,
       AEUI_STATE_BOOL = 2, AEUI_STATE_STRING = 3, AEUI_STATE_LIST = 4 };
typedef struct {
    int type;
    double num;   // float/int/bool payload
    char* str;    // string payload (owned)
    void* list;   // LIST payload (opaque std.list ptr, NOT owned)
    int rev;      // LIST: bumps on each set
} StateCell;

enum { AEUI_BIND_TEXT = 0, AEUI_BIND_ENABLED = 1, AEUI_BIND_HIDDEN = 2,
       AEUI_BIND_VALUE = 3 };
typedef struct {
    int kind, state_handle, widget_handle;
    char* prefix; char* suffix;
    int decimals; int invert;
} PropBinding;

static StateCell* state_cells = NULL;
static int state_count = 0, state_capacity = 0;
static PropBinding* prop_bindings = NULL;
static int prop_binding_count = 0, prop_binding_capacity = 0;

static StateCell* state_cell(int handle) {
    if (handle < 1 || handle > state_count) return NULL;
    return &state_cells[handle - 1];
}
static int state_create_cell(int type, double num, const char* str) {
    if (state_count >= state_capacity) {
        state_capacity = state_capacity == 0 ? 32 : state_capacity * 2;
        state_cells = realloc(state_cells, sizeof(StateCell) * state_capacity);
    }
    StateCell* c = &state_cells[state_count];
    c->type = type; c->num = num;
    c->str = str ? strdup(str) : NULL; c->list = NULL; c->rev = 0;
    state_count++;
    return state_count;
}

int aether_ui_state_create(double initial)   { return state_create_cell(AEUI_STATE_FLOAT, initial, NULL); }
int aether_ui_state_create_s(const char* i)  { return state_create_cell(AEUI_STATE_STRING, 0.0, i ? i : ""); }
int aether_ui_state_create_i(int initial)    { return state_create_cell(AEUI_STATE_INT, (double)initial, NULL); }
int aether_ui_state_create_b(int initial)    { return state_create_cell(AEUI_STATE_BOOL, initial ? 1.0 : 0.0, NULL); }

double aether_ui_state_get(int handle) {
    StateCell* c = state_cell(handle);
    return (c && c->type == AEUI_STATE_FLOAT) ? c->num : 0.0;
}
const char* aether_ui_state_get_s(int handle) {   // malloc'd — extern owns it
    StateCell* c = state_cell(handle);
    return strdup((c && c->type == AEUI_STATE_STRING && c->str) ? c->str : "");
}
int aether_ui_state_get_i(int handle) {
    StateCell* c = state_cell(handle);
    return (c && c->type == AEUI_STATE_INT) ? (int)c->num : 0;
}
int aether_ui_state_get_b(int handle) {
    StateCell* c = state_cell(handle);
    return (c && c->type == AEUI_STATE_BOOL) ? (c->num != 0.0) : 0;
}
int aether_ui_state_type(int handle) {
    StateCell* c = state_cell(handle);
    return c ? c->type : -1;
}

static void state_render_value(StateCell* c, int decimals, char* buf, int n) {
    if (!c) { buf[0] = '\0'; return; }
    switch (c->type) {
        case AEUI_STATE_STRING: snprintf(buf, n, "%s", c->str ? c->str : ""); break;
        case AEUI_STATE_INT:    snprintf(buf, n, "%d", (int)c->num); break;
        case AEUI_STATE_BOOL:   snprintf(buf, n, "%s", c->num != 0.0 ? "true" : "false"); break;
        default:
            if (decimals >= 0)               snprintf(buf, n, "%.*f", decimals, c->num);
            else if (c->num == (int)c->num)  snprintf(buf, n, "%d", (int)c->num);
            else                             snprintf(buf, n, "%.2f", c->num);
    }
}
static int state_truthy(StateCell* c) {
    if (!c) return 0;
    if (c->type == AEUI_STATE_STRING) return c->str && c->str[0];
    return c->num != 0.0;
}

static void apply_prop_binding(PropBinding* b) {
    StateCell* c = state_cell(b->state_handle);
    if (!c) return;
    if (b->kind == AEUI_BIND_VALUE) {
        const char* want = (c->type == AEUI_STATE_STRING && c->str) ? c->str : "";
        if (strcmp(aether_ui_widget_kind_impl(b->widget_handle), "textarea") == 0) {
            char* tcur = aether_ui_textarea_get_text(b->widget_handle);
            if (!tcur || strcmp(tcur, want) != 0) aether_ui_textarea_set_text(b->widget_handle, want);
            free(tcur);
            return;
        }
        const char* cur = aether_ui_textfield_get_text(b->widget_handle);
        if (!cur || strcmp(cur, want) != 0)
            aether_ui_textfield_set_text(b->widget_handle, want);
        return;
    }
    if (b->kind == AEUI_BIND_TEXT) {
        char val[256]; state_render_value(c, b->decimals, val, sizeof(val));
        char buf[512]; snprintf(buf, sizeof(buf), "%s%s%s", b->prefix, val, b->suffix);
        aether_ui_text_set_string(b->widget_handle, buf);
        // A button's caption too (each setter ignores the other kind): this
        // set only labels, so a bound button kept its first caption.
        aether_ui_button_set_label(b->widget_handle, buf);
    } else {
        int on = state_truthy(c);
        if (b->invert) on = !on;
        if (b->kind == AEUI_BIND_ENABLED) aether_ui_set_enabled(b->widget_handle, on);
        else                              aether_ui_widget_set_hidden(b->widget_handle, on);
    }
}
static void update_prop_bindings(int state_handle) {
    for (int i = 0; i < prop_binding_count; i++)
        if (prop_bindings[i].state_handle == state_handle)
            apply_prop_binding(&prop_bindings[i]);
    // Observers are the DSL's (ui/module.ae); the backend only reports the set.
    aether_ui_state_notify(state_handle);
}

int aether_ui_state_create_list(void* list_ptr) {
    int h = state_create_cell(AEUI_STATE_LIST, 0.0, NULL);
    StateCell* c = state_cell(h);
    if (c) { c->list = list_ptr; c->rev = 0; }
    return h;
}
void* aether_ui_state_get_list(int handle) {
    StateCell* c = state_cell(handle);
    return (c && c->type == AEUI_STATE_LIST) ? c->list : NULL;
}
void aether_ui_state_set_list(int handle, void* list_ptr) {
    StateCell* c = state_cell(handle);
    if (!c || c->type != AEUI_STATE_LIST) return;
    c->list = list_ptr; c->rev++;
    update_prop_bindings(handle);
}
int aether_ui_state_list_rev(int handle) {
    StateCell* c = state_cell(handle);
    return (c && c->type == AEUI_STATE_LIST) ? c->rev : 0;
}

void aether_ui_state_set(int handle, double value) {
    StateCell* c = state_cell(handle);
    if (!c || c->type != AEUI_STATE_FLOAT) return;
    c->num = value; update_prop_bindings(handle);
}
void aether_ui_state_set_s(int handle, const char* value) {
    StateCell* c = state_cell(handle);
    if (!c || c->type != AEUI_STATE_STRING) return;
    free(c->str); c->str = strdup(value ? value : "");
    update_prop_bindings(handle);
}
void aether_ui_state_set_i(int handle, int value) {
    StateCell* c = state_cell(handle);
    if (!c || c->type != AEUI_STATE_INT) return;
    c->num = (double)value; update_prop_bindings(handle);
}
void aether_ui_state_set_b(int handle, int value) {
    StateCell* c = state_cell(handle);
    if (!c || c->type != AEUI_STATE_BOOL) return;
    c->num = value ? 1.0 : 0.0; update_prop_bindings(handle);
}

static PropBinding* prop_binding_new(int kind, int state_handle, int widget_handle) {
    if (prop_binding_count >= prop_binding_capacity) {
        prop_binding_capacity = prop_binding_capacity == 0 ? 32 : prop_binding_capacity * 2;
        prop_bindings = realloc(prop_bindings, sizeof(PropBinding) * prop_binding_capacity);
    }
    PropBinding* b = &prop_bindings[prop_binding_count++];
    b->kind = kind; b->state_handle = state_handle; b->widget_handle = widget_handle;
    b->prefix = strdup(""); b->suffix = strdup(""); b->decimals = -1; b->invert = 0;
    return b;
}

void aether_ui_state_bind_text(int state_handle, int text_handle,
                               const char* prefix, const char* suffix) {
    PropBinding* b = prop_binding_new(AEUI_BIND_TEXT, state_handle, text_handle);
    free(b->prefix); free(b->suffix);
    b->prefix = prefix ? strdup(prefix) : strdup("");
    b->suffix = suffix ? strdup(suffix) : strdup("");
    apply_prop_binding(b);
}
void aether_ui_bind_text_impl(int state_handle, int widget_handle, int decimals) {
    PropBinding* b = prop_binding_new(AEUI_BIND_TEXT, state_handle, widget_handle);
    b->decimals = decimals; apply_prop_binding(b);
}
void aether_ui_bind_enabled_impl(int state_handle, int widget_handle, int invert) {
    PropBinding* b = prop_binding_new(AEUI_BIND_ENABLED, state_handle, widget_handle);
    b->invert = invert; apply_prop_binding(b);
}
void aether_ui_bind_hidden_impl(int state_handle, int widget_handle, int invert) {
    PropBinding* b = prop_binding_new(AEUI_BIND_HIDDEN, state_handle, widget_handle);
    b->invert = invert; apply_prop_binding(b);
}

// Two-way: string state ⇄ UITextField. State→field is a VALUE binding; field→
// state is an EditingChanged target writing back into the cell.
@interface AeuiValueBindTarget : NSObject
@property (nonatomic, assign) int stateHandle;
@end
@implementation AeuiValueBindTarget
- (void)changed:(UITextField*)f {
    aether_ui_state_set_s(self.stateHandle, f.text ? f.text.UTF8String : "");
}
@end
void aether_ui_bind_value(int state_handle, int widget_handle) {
    PropBinding* b = prop_binding_new(AEUI_BIND_VALUE, state_handle, widget_handle);
    UIView* v = (__bridge UIView*)aether_ui_get_widget(widget_handle);
    if (v && [v isKindOfClass:[UITextField class]]) {
        AeuiValueBindTarget* t = [[AeuiValueBindTarget alloc] init];
        t.stateHandle = state_handle;
        [(UITextField*)v addTarget:t action:@selector(changed:)
            forControlEvents:UIControlEventEditingChanged];
        aeui_own_helper(v, t);
    }
    if (v && [v isKindOfClass:[UITextView class]]) {
        id existing = ((UITextView*)v).delegate;
        if (existing && [existing isKindOfClass:[AeuiTextViewDelegate class]]) {
            ((AeuiTextViewDelegate*)existing).stateHandle = state_handle;
        } else {
            AeuiTextViewDelegate* d = [[AeuiTextViewDelegate alloc] init];
            d.stateHandle = state_handle;
            ((UITextView*)v).delegate = d;
            aeui_own_helper(v, d);
        }
    }
    apply_prop_binding(b);  // seed the field from the state's initial value
}


// ===========================================================================
// Pass 6 wave 3 — events (tap/double-tap/hover), zstack, focus, sealing, misc.
// ===========================================================================
static const char kDblClosure;
static const char kClickClosure;
static const char kSealed;

@interface AeuiTapTarget : NSObject <AeuiClosureHolder>
@property (nonatomic, assign) AeClosure* closure;
@end
@implementation AeuiTapTarget
- (void)fire {
    if (self.closure && self.closure->fn)
        ((void(*)(void*))self.closure->fn)(self.closure->env);
}
@end

// on_hover: an iPad's pointer over the view, 1, and gone again, 0.
@interface AeuiHoverTarget : NSObject <AeuiClosureHolder>
@property (nonatomic, assign) AeClosure* closure;
- (void)tell:(int)inside;
@end
@implementation AeuiHoverTarget
- (void)tell:(int)inside {
    if (self.closure && self.closure->fn)
        ((void(*)(void*, intptr_t))self.closure->fn)(self.closure->env, (intptr_t)inside);
}
- (void)hover:(UIHoverGestureRecognizer*)g {
    if (g.state == UIGestureRecognizerStateBegan) [self tell:1];
    else if (g.state == UIGestureRecognizerStateEnded || g.state == UIGestureRecognizerStateCancelled) [self tell:0];
}
@end

void aether_ui_on_click_impl(int handle, void* boxed_closure) {
    UIView* v = (__bridge UIView*)aether_ui_get_widget(handle);
    if (!v || !boxed_closure) return;
    AeuiTapTarget* t = [[AeuiTapTarget alloc] init];
    t.closure = (AeClosure*)boxed_closure;
    UITapGestureRecognizer* tap = [[UITapGestureRecognizer alloc]
        initWithTarget:t action:@selector(fire)];
    v.userInteractionEnabled = YES;
    [v addGestureRecognizer:tap];
    aeui_own_helper(v, t);
    // Addressable by handle too, so the driver's click on a plain container
    // (a listbox row) fires what a tap would, as on_double_click below.
    objc_setAssociatedObject(v, &kClickClosure, [NSValue valueWithPointer:boxed_closure],
                             OBJC_ASSOCIATION_RETAIN_NONATOMIC);
}

void aether_ui_on_double_click_impl(int handle, void* boxed_closure) {
    UIView* v = (__bridge UIView*)aether_ui_get_widget(handle);
    if (!v || !boxed_closure) return;
    AeuiTapTarget* t = [[AeuiTapTarget alloc] init];
    t.closure = (AeClosure*)boxed_closure;
    UITapGestureRecognizer* tap = [[UITapGestureRecognizer alloc]
        initWithTarget:t action:@selector(fire)];
    tap.numberOfTapsRequired = 2;
    v.userInteractionEnabled = YES;
    [v addGestureRecognizer:tap];
    aeui_own_helper(v, t);
    // Also addressable by handle so the driver / fire_double_click can invoke it.
    objc_setAssociatedObject(v, &kDblClosure, [NSValue valueWithPointer:boxed_closure],
                             OBJC_ASSOCIATION_RETAIN_NONATOMIC);
}

// Driver / programmatic double-click: fire the stored closure. 1 if fired.
int aether_ui_fire_double_click(int handle) {
    UIView* v = (__bridge UIView*)aether_ui_get_widget(handle);
    if (!v) return 0;
    NSValue* nv = objc_getAssociatedObject(v, &kDblClosure);
    if (!nv) return 0;
    AeClosure* c = (AeClosure*)nv.pointerValue;
    if (c && c->fn) { ((void(*)(void*))c->fn)(c->env); return 1; }
    return 0;
}

// Pointer hover (iPad, iOS 13.4+ trackpad/Magic-Keyboard). No-op on plain touch.
// ── on_drag: press, drag and release on any widget ───────────────────
// A pan recogniser. It counts its translation from where it was recognised,
// ten points or more after the press, so what was travelled before that
// (lead) is added: the offsets are from the press, as on every backend.
static void aeui_drag_call(AeClosure* c, int phase, double x, double y) {
    if (c && c->fn)
        ((void(*)(void*, intptr_t, double, double))c->fn)(c->env, (intptr_t)phase, x, y);
}

@interface AeuiWidgetDrag : UIPanGestureRecognizer
@property (nonatomic) AeClosure* closure;
@property (nonatomic) CGPoint downAt;   // in the view
@property (nonatomic) CGPoint lead;
@property (nonatomic) BOOL told;    // phase 0 was given and phase 2 is owed
@end
@implementation AeuiWidgetDrag {
    UITouch* _first;
}
- (void)tell:(int)phase x:(double)x y:(double)y {
    self.told = phase != 2;
    aeui_drag_call(self.closure, phase, x, y);
}
// The touch and its end are told from here, moved or not, as on the other
// platforms: a tap is a 0 and a 2. A control inside the widget has the touch
// for its own, and the widget hears of it only if it becomes a drag.
- (void)touchesBegan:(NSSet<UITouch*>*)touches withEvent:(UIEvent*)event {
    __strong AeuiWidgetDrag* me = self;   // the closure may take the widget down
    BOOL first = self.numberOfTouches == 0;
    if (first) {
        _first = touches.anyObject;
        self.downAt = [_first locationInView:self.view];
    }
    [super touchesBegan:touches withEvent:event];
    if (!first || me.told) return;
    for (UIView* p = _first.view; p && p != me.view; p = p.superview)
        if ([p isKindOfClass:[UIControl class]] || [p isKindOfClass:[UITextView class]]) return;
    [me tell:0 x:me.downAt.x y:me.downAt.y];
}
// Over, and no drag had begun (a drag's end is told by its target): the finger
// came up, or the touch was taken away, by a scroll or a drag further in.
- (void)reset {
    __strong AeuiWidgetDrag* me = self;
    UITouch* t = _first;
    _first = nil;
    [super reset];
    if (!me.told) return;
    aether_ui_drag_end_called_off(t.phase != UITouchPhaseEnded);
    [me tell:2 x:0 y:0];
    aether_ui_drag_end_called_off(0);
}
@end

@interface AeuiWidgetDragTarget : NSObject
+ (void)pan:(AeuiWidgetDrag*)g;
@end
@implementation AeuiWidgetDragTarget
+ (void)pan:(AeuiWidgetDrag*)g {
    UIView* v = g.view;
    if (!v) return;
    CGPoint t = [g translationInView:v];
    if (g.state == UIGestureRecognizerStateBegan) {
        CGPoint at = [g locationInView:v];
        g.lead = CGPointMake(at.x - g.downAt.x - t.x, at.y - g.downAt.y - t.y);
    }
    t.x += g.lead.x; t.y += g.lead.y;
    switch (g.state) {
        case UIGestureRecognizerStateBegan: {
            if (!g.told) [g tell:0 x:g.downAt.x y:g.downAt.y];
            [g tell:1 x:t.x y:t.y];
            break;
        }
        case UIGestureRecognizerStateChanged:
            [g tell:1 x:t.x y:t.y];
            break;
        case UIGestureRecognizerStateEnded:
            [g tell:2 x:t.x y:t.y];
            break;
        case UIGestureRecognizerStateCancelled:   // a call coming in, the system's own gesture
            aether_ui_drag_end_called_off(1);
            [g tell:2 x:t.x y:t.y];
            aether_ui_drag_end_called_off(0);
            break;
        default:
            break;
    }
}
@end

// A drag to other apps begins with the system's own long press, on a view that
// has a UIDragInteraction: a pan already going cannot become one.
int aether_ui_drag_files_impl(const char* joined) { (void)joined; return 0; }

@interface AeuiPinchTarget : NSObject
+ (void)pinch:(UIPinchGestureRecognizer*)g;
@end
@implementation AeuiPinchTarget
+ (void)pinch:(UIPinchGestureRecognizer*)g {
    UIView* v = g.view;
    if (!v || (g.state != UIGestureRecognizerStateBegan && g.state != UIGestureRecognizerStateChanged)) return;
    double by = g.scale;
    g.scale = 1.0;   // so the next is since this one
    CGPoint at = [g locationInView:v];
    aether_ui_pinch_tell(aether_ui_handle_for_widget((__bridge void*)v), by, at.x, at.y);
}
@end
void aether_ui_pinch_arm_impl(int handle) {
    UIView* v = (__bridge UIView*)aether_ui_get_widget(handle);
    v.userInteractionEnabled = YES;
    [v addGestureRecognizer:[[UIPinchGestureRecognizer alloc]
        initWithTarget:[AeuiPinchTarget class] action:@selector(pinch:)]];
}

// pointer_cursor: iPadOS has a pointer only under a trackpad or mouse; a
// UIPointerInteraction gives the view its style there: a beam with left and
// right arrows for col-resize (up and down for row-resize), a text beam, the
// lift effect for "pointer", the system pointer otherwise.
static const char kCursorName;

@interface AeuiPointerDelegate : NSObject <UIPointerInteractionDelegate>
@end
@implementation AeuiPointerDelegate
- (UIPointerStyle*)pointerInteraction:(UIPointerInteraction*)interaction styleForRegion:(UIPointerRegion*)region
    API_AVAILABLE(ios(13.4)) {
    (void)region;
    UIView* v = interaction.view;
    NSString* n = v ? objc_getAssociatedObject(v, &kCursorName) : nil;
    if (!n) return nil;
    if ([n isEqualToString:@"pointer"]) {
        UITargetedPreview* p = [[UITargetedPreview alloc] initWithView:v];
        return [UIPointerStyle styleWithEffect:[UIPointerLiftEffect effectWithPreview:p] shape:nil];
    }
    if ([n isEqualToString:@"text"])
        return [UIPointerStyle styleWithShape:[UIPointerShape beamWithPreferredLength:20 axis:UIAxisVertical]
                              constrainedAxes:UIAxisNeither];
    if ([n isEqualToString:@"col-resize"] || [n isEqualToString:@"row-resize"]) {
        BOOL col = [n isEqualToString:@"col-resize"];
        UIPointerStyle* s = [UIPointerStyle styleWithShape:
            [UIPointerShape beamWithPreferredLength:16 axis:col ? UIAxisHorizontal : UIAxisVertical]
                                         constrainedAxes:UIAxisNeither];
        if (@available(iOS 15.0, *)) {
            s.accessories = col
                ? @[[UIPointerAccessory arrowAccessoryWithPosition:UIPointerAccessoryPositionLeft],
                    [UIPointerAccessory arrowAccessoryWithPosition:UIPointerAccessoryPositionRight]]
                : @[[UIPointerAccessory arrowAccessoryWithPosition:UIPointerAccessoryPositionTop],
                    [UIPointerAccessory arrowAccessoryWithPosition:UIPointerAccessoryPositionBottom]];
        }
        return s;
    }
    return nil;   /* the system pointer */
}
@end

void aether_ui_set_cursor_impl(int handle, const char* name) {
    UIView* v = (__bridge UIView*)aether_ui_get_widget(handle);
    if (!v) return;
    BOOL none = (!name || !*name || !strcmp(name, "default"));
    objc_setAssociatedObject(v, &kCursorName, none ? nil : [NSString stringWithUTF8String:name],
                             OBJC_ASSOCIATION_RETAIN_NONATOMIC);
    if (@available(iOS 13.4, *)) {
        static AeuiPointerDelegate* delegate;
        if (!delegate) delegate = [AeuiPointerDelegate new];
        BOOL has = NO;
        for (id<UIInteraction> i in v.interactions) if ([(id)i isKindOfClass:[UIPointerInteraction class]]) has = YES;
        if (!has && !none) {
            [v addInteraction:[[UIPointerInteraction alloc] initWithDelegate:delegate]];
            v.userInteractionEnabled = YES;
        }
    }
}

const char* aether_ui_cursor_impl(int handle) {
    UIView* v = (__bridge UIView*)aether_ui_get_widget(handle);
    NSString* n = v ? objc_getAssociatedObject(v, &kCursorName) : nil;
    return n ? [n UTF8String] : "";
}

void aether_ui_on_drag_impl(int handle, void* boxed_closure) {
    UIView* v = (__bridge UIView*)aether_ui_get_widget(handle);
    if (!v || !boxed_closure) return;
    v.userInteractionEnabled = YES;   // a UILabel takes no touches otherwise
    AeuiWidgetDrag* rec = [[AeuiWidgetDrag alloc]
        initWithTarget:[AeuiWidgetDragTarget class] action:@selector(pan:)];
    rec.closure = (AeClosure*)boxed_closure;
    [v addGestureRecognizer:rec];
    objc_setAssociatedObject(v, "aeui_wdrag",
        [NSValue valueWithPointer:boxed_closure], OBJC_ASSOCIATION_RETAIN_NONATOMIC);
}

void aether_ui_on_hover_impl(int handle, void* boxed_closure) {
    UIView* v = (__bridge UIView*)aether_ui_get_widget(handle);
    if (!v || !boxed_closure) return;
    if (@available(iOS 13.0, *)) {
        AeuiHoverTarget* t = [[AeuiHoverTarget alloc] init];
        t.closure = (AeClosure*)boxed_closure;
        UIHoverGestureRecognizer* h = [[UIHoverGestureRecognizer alloc]
            initWithTarget:t action:@selector(hover:)];
        [v addGestureRecognizer:h];
        aeui_own_helper(v, t);
    }
}

void aether_ui_hover_tell_impl(int handle, int inside) {
    UIView* v = (__bridge UIView*)aether_ui_get_widget(handle);
    NSArray* held = v ? [objc_getAssociatedObject(v, "aeui_helpers") copy] : nil;
    for (id t in held)
        if ([t isKindOfClass:[AeuiHoverTarget class]]) [(AeuiHoverTarget*)t tell:inside != 0];
}

// --- zstack — a plain UIView; children overlap-fill (pinned in add_child) ----
int aether_ui_zstack_create(void) {
    UIView* v = [[UIView alloc] init];
    v.translatesAutoresizingMaskIntoConstraints = NO;
    return register_widget_typed((__bridge void*)v, AUI_ZSTACK);
}

// zstack_place: the child at (x, y) from its zstack's top-left, at the size it
// asks for, not filling; what lies outside the zstack is clipped. The fill
// pins add_child gave it are dropped, a leading and a top constraint at the
// offset take their place (and are moved by a later call).
void aether_ui_zstack_place(int handle, int x, int y) {
    UIView* v = (__bridge UIView*)aether_ui_get_widget(handle);
    UIView* p = v ? v.superview : nil;
    if (!v || !p || get_widget_type(aether_ui_handle_for_widget((__bridge void*)p)) != AUI_ZSTACK) return;
    NSLayoutConstraint* lx = objc_getAssociatedObject(v, "aeui_place_x");
    NSLayoutConstraint* ly = objc_getAssociatedObject(v, "aeui_place_y");
    if (!lx || !ly) {
        for (NSLayoutConstraint* c in [p.constraints copy]) {
            if ((c.firstItem == v && c.secondItem == p) || (c.firstItem == p && c.secondItem == v)) c.active = NO;
        }
        lx = [v.leadingAnchor constraintEqualToAnchor:p.leadingAnchor constant:x];
        ly = [v.topAnchor constraintEqualToAnchor:p.topAnchor constant:y];
        lx.active = YES;
        ly.active = YES;
        objc_setAssociatedObject(v, "aeui_place_x", lx, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
        objc_setAssociatedObject(v, "aeui_place_y", ly, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
        p.clipsToBounds = YES;
    } else {
        lx.constant = x;
        ly.constant = y;
    }
}

// zstack_raise: above its siblings, its constraints kept.
void aether_ui_zstack_raise(int handle) {
    UIView* v = (__bridge UIView*)aether_ui_get_widget(handle);
    UIView* p = v ? v.superview : nil;
    if (!v || !p || get_widget_type(aether_ui_handle_for_widget((__bridge void*)p)) != AUI_ZSTACK) return;
    [p bringSubviewToFront:v];
}

// click_through: a view that takes no touches, and none of what is in it:
// hit-testing answers the view beneath.
void aether_ui_set_click_through(int handle, int on) {
    UIView* v = (__bridge UIView*)aether_ui_get_widget(handle);
    if (!v) return;
    v.userInteractionEnabled = on ? NO : YES;
}

// --- focus / first responder ------------------------------------------------
void aether_ui_focus_impl(int handle) {
    UIView* v = (__bridge UIView*)aether_ui_get_widget(handle);
    if (v) [v becomeFirstResponder];
    aeui_focus_watch_check();
}

// on_focus_change: on iOS focus is the first responder, which moves when a
// text field or view begins or ends editing (a tap, the keyboard's Done, a
// hardware Tab) or by focus(); those are the signals.
void aether_ui_on_focus_change_impl(int handle, void* boxed_closure) {
    if (!aether_ui_get_widget(handle) || !boxed_closure) return;
    if (aeui_focus_watch_add(handle, boxed_closure)) {
        NSNotificationCenter* nc = [NSNotificationCenter defaultCenter];
        for (NSNotificationName n in @[UITextFieldTextDidBeginEditingNotification,
                                       UITextFieldTextDidEndEditingNotification,
                                       UITextViewTextDidBeginEditingNotification,
                                       UITextViewTextDidEndEditingNotification]) {
            [nc addObserverForName:n object:nil queue:[NSOperationQueue mainQueue]
                        usingBlock:^(NSNotification* note) { (void)note; aeui_focus_watch_check(); }];
        }
    }
}
int aether_ui_focused_widget(void) {
    for (int i = 0; i < widget_count; i++)
        if (widgets[i] && [widgets[i] isFirstResponder]) return i + 1;
    return 0;
}
void aether_ui_set_focusable_impl(int handle, int on) {
    UIView* v = (__bridge UIView*)aether_ui_get_widget(handle);
    if (!v) return;
    // A canvas drawn as a control keeps taking touches whether or not it takes the keyboard.
    if ([v isKindOfClass:[AetherCanvasView class]]) {
        ((AetherCanvasView*)v).aeuiFocusable = (on != 0);
        if (!on && [v isFirstResponder]) [v resignFirstResponder];
        return;
    }
    // A control (a button) is still tapped when it is out of the keyboard's
    // order: a toolbar's inactive buttons are. Only other views lose touches.
    if (![v isKindOfClass:[UIControl class]]) v.userInteractionEnabled = (on != 0);
    // A stack answers canBecomeFirstResponder from this (see AeuiStackView);
    // native controls accept focus by their own rules and need nothing here.
    if ([v isKindOfClass:[AeuiStackView class]])
        [(AeuiStackView*)v setAeuiFocusable:(on != 0)];
}

// --- window handle (single window on iOS; primary == 1) ---------------------
int aether_ui_widget_window_impl(int widget_handle) {
    return (widget_handle >= 1 && widget_handle <= widget_count) ? 1 : 0;
}

// --- driver server ctx wrapper ----------------------------------------------
void aether_ui_enable_test_server_ctx(int port, void* ctx) {
    aether_ui_enable_test_server_impl(port, (int)(intptr_t)ctx);
}

// --- sealing (driver "not automatable" marker) ------------------------------
void aether_ui_seal_widget_impl(int handle) {
    UIView* v = (__bridge UIView*)aether_ui_get_widget(handle);
    if (v) objc_setAssociatedObject(v, &kSealed, @(1), OBJC_ASSOCIATION_RETAIN_NONATOMIC);
}
void aether_ui_seal_subtree_impl(int handle) {
    UIView* v = (__bridge UIView*)aether_ui_get_widget(handle);
    if (!v) return;
    aether_ui_seal_widget_impl(handle);
    for (UIView* k in v.subviews) {
        int kh = aether_ui_handle_for_widget((__bridge void*)k);
        if (kh) aether_ui_seal_subtree_impl(kh);
    }
}

// --- single-child container set (navstack pages, etc.) ----------------------
void aether_ui_widget_set_child_impl(int parent_handle, int child_handle) {
    UIView* parent = (__bridge UIView*)aether_ui_get_widget(parent_handle);
    UIView* child = (__bridge UIView*)aether_ui_get_widget(child_handle);
    if (!parent || !child) return;
    if (get_widget_type(parent_handle) == AUI_BUTTON && [parent isKindOfClass:[UIButton class]]) {
        // A button's face (ui.button_set_content): the button is as big as
        // the face and its padding, centred on it. The caption leaves the
        // screen but stays the button's text (kTextOverride, for the driver)
        // and its accessible name, as for the disclosure's chevron. The face
        // is a picture, not a target: a touch on it is the button's.
        UIButton* b = (UIButton*)parent;
        for (UIView* k in [b.subviews copy]) {
            if (k == child || k == b.titleLabel || k == b.imageView) continue;
            aeui_unregister_view_tree(k);
            [k removeFromSuperview];
        }
        NSString* kept = [b currentTitle];
        if (kept && kept.length) {
            objc_setAssociatedObject(b, &kTextOverride, kept, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
            if (!objc_getAssociatedObject(b, &kA11yName)) aether_ui_a11y_set_label_impl(parent_handle, kept.UTF8String);
            [b setTitle:@"" forState:UIControlStateNormal];
        }
        [child removeFromSuperview];
        child.translatesAutoresizingMaskIntoConstraints = NO;
        child.userInteractionEnabled = NO;
        child.isAccessibilityElement = NO;
        [b addSubview:child];
        [NSLayoutConstraint activateConstraints:@[
            [child.centerXAnchor constraintEqualToAnchor:b.centerXAnchor],
            [child.centerYAnchor constraintEqualToAnchor:b.centerYAnchor],
            [b.widthAnchor constraintGreaterThanOrEqualToAnchor:child.widthAnchor constant:20],
            [b.heightAnchor constraintGreaterThanOrEqualToAnchor:child.heightAnchor constant:10],
        ]];
        return;
    }
    for (UIView* k in [parent.subviews copy]) {
        if (k == child) continue;
        aeui_unregister_view_tree(k);
        [k removeFromSuperview];
    }
    if ([parent isKindOfClass:[UIScrollView class]]) {
        aeui_scroll_attach((UIScrollView *)parent, child);
        return;
    }
    child.translatesAutoresizingMaskIntoConstraints = NO;
    [parent addSubview:child];
    [NSLayoutConstraint activateConstraints:@[
        [child.topAnchor constraintEqualToAnchor:parent.topAnchor],
        [child.leadingAnchor constraintEqualToAnchor:parent.leadingAnchor],
        [child.trailingAnchor constraintEqualToAnchor:parent.trailingAnchor],
        [child.bottomAnchor constraintEqualToAnchor:parent.bottomAnchor],
    ]];
}


// ===========================================================================
// Pass 6 wave 4 — the single-window model, alert, toast, key/file-drop delivery.
// iOS has one foreground window (per scene); the multi-window ABI collapses to
// that. alert/toast present on the active scene's key window (no-op headless).
// ===========================================================================
static UIWindow* aeui_key_window(void) {
    if (@available(iOS 13.0, *)) {
        for (UIScene* s in UIApplication.sharedApplication.connectedScenes) {
            if (![s isKindOfClass:[UIWindowScene class]]) continue;
            for (UIWindow* w in ((UIWindowScene*)s).windows)
                if (w.isKeyWindow) return w;
        }
        for (UIScene* s in UIApplication.sharedApplication.connectedScenes)
            if ([s isKindOfClass:[UIWindowScene class]])
                for (UIWindow* w in ((UIWindowScene*)s).windows) return w;
    }
    return nil;
}
// The place before byte offset at: the text view's caret rect there (its
// scroll in it), into the key window, which overlays are subviews of.
int aether_ui_textarea_point_impl(int handle, int at, int what) {
    AeuiTextView* tv = aeui_textarea_view(handle);
    if (!tv) return -1;
    NSString* s = tv.textStorage.string;
    NSUInteger u = aeui_ta_u16_of_byte(s, at < 0 ? LONG_MAX : at);
    if (u > s.length) u = s.length;
    UITextPosition* p = [tv positionFromPosition:tv.beginningOfDocument offset:(NSInteger)u];
    if (!p) p = tv.endOfDocument;
    // x from the caret; the line's top and height from the layout, not the
    // caret rect, which is taller than a line and sits above its top.
    CGRect cr = [tv caretRectForPosition:p];
    [tv layoutIfNeeded];
    [tv.layoutManager ensureLayoutForTextContainer:tv.textContainer];
    cr.origin.y = aeui_ta_line_y(tv, u) + tv.textContainerInset.top;
    cr.size.height = aeui_ta_line_height(tv);
    UIView* host = aeui_key_window();
    CGRect r = host ? [tv convertRect:cr toView:host] : cr;
    switch (what) {
        case AETHER_UI_TEXTAREA_POINT_X: return (int)lround(r.origin.x);
        case AETHER_UI_TEXTAREA_POINT_Y: return (int)lround(r.origin.y);
        case AETHER_UI_TEXTAREA_POINT_H: return (int)lround(r.size.height);
    }
    return -1;
}

static UIViewController* aeui_top_vc(void) {
    UIViewController* vc = aeui_key_window().rootViewController;
    while (vc.presentedViewController) vc = vc.presentedViewController;
    return vc;
}

// --- Single-window handle model (primary == 1) ------------------------------
int aether_ui_window_create_impl(const char* title, int width, int height) {
    (void)title; (void)width; (void)height;
    return 1;   // iOS: one window; secondary windows are scenes (a later pass)
}
int aether_ui_window_count_impl(void) { return 1; }
int aether_ui_window_is_open_impl(int win_handle) { return win_handle >= 1 ? 1 : 0; }
// Mapped: the single window is not hidden and its scene is in the foreground
// (UIKit's windows belong to the main thread; the driver asks from its own).
int aether_ui_window_mapped_impl(int win_handle) {
    if (win_handle != 1) return 0;
    __block int r = 0;
    void (^ask)(void) = ^{
        UIWindow* w = aeui_key_window();
        if (w && !w.hidden && w.windowScene) {
            UISceneActivationState st = w.windowScene.activationState;
            r = (st == UISceneActivationStateForegroundActive
                 || st == UISceneActivationStateForegroundInactive) ? 1 : 0;
        }
    };
    if ([NSThread isMainThread]) ask(); else dispatch_sync(dispatch_get_main_queue(), ask);
    return r;
}
void aether_ui_window_show_impl(int win_handle) { (void)win_handle; }

// A window's events and state (aether_ui_backend.h): the system sizes the one
// window and never closes it, so there is a size to tell and nothing to do.
int  aether_ui_window_ref_impl(int win) { return win == 0 || win == 1 ? 1 : 0; }
void aether_ui_window_apply_impl(int win_handle, int what) { (void)win_handle; (void)what; }
int  aether_ui_window_state_now_impl(int win_handle) { (void)win_handle; return AEUI_WINDOW_NORMAL; }
int  aether_ui_window_on_top_now_impl(int win_handle) { (void)win_handle; return 0; }
int  aether_ui_window_own_titlebar_impl(int win_handle, int height) { (void)win_handle; (void)height; return 0; }
void aether_ui_window_titlebar_buttons_impl(int win_handle, int shown) { (void)win_handle; (void)shown; }
double aether_ui_window_titlebar_room_impl(int win_handle, int side) { (void)win_handle; (void)side; return 0; }
void aether_ui_widget_drag_area_impl(int handle) { (void)handle; }
void aether_ui_window_close_impl(int win_handle) { (void)win_handle; }
void aether_ui_close_window_by_handle_impl(int win_handle) { (void)win_handle; }
void aether_ui_window_set_title_impl(int win_handle, const char* title) {
    (void)win_handle; (void)title;   // iOS windows carry no title chrome
}
const char* aether_ui_window_title_impl(int win_handle) { (void)win_handle; return ""; }
void aether_ui_window_set_body_impl(int win_handle, int root_handle) {
    (void)win_handle;
    // Primary window body → the app root. Takes effect at scene/window build;
    // if the window is already live, reinstall as the root VC's child.
    g_root_handle = root_handle;
    UIViewController* vc = aeui_key_window().rootViewController;
    if (vc && root_handle >= 1) {
        int host = aether_ui_handle_for_widget((__bridge void*)vc.view);
        if (host) aether_ui_widget_set_child_impl(host, root_handle);
    }
}

// --- Window key + file-drop: store the closure, driver delivers it ----------
// Every window_on_key handler, each heard (a datagrid's and the program's
// own: one kept alone, the last registered silenced the rest, the grid's
// typing among them).
static AeClosure** g_window_key_closures = NULL;
static int g_window_key_count = 0;
static AeClosure* g_window_file_drop_closure = NULL;

void aether_ui_window_on_key_impl(void* boxed_closure) {
    if (!boxed_closure) return;   // hardware-keyboard pass wires live delivery
    AeClosure** nk = (AeClosure**)realloc(g_window_key_closures, sizeof(AeClosure*) * (size_t)(g_window_key_count + 1));
    if (!nk) return;
    g_window_key_closures = nk;
    g_window_key_closures[g_window_key_count++] = (AeClosure*)boxed_closure;
}
static int aeui_try_fire_shortcut(const char* combo);   // defined in the shortcut section
static int aeui_shortcut_dispatch(const char* combo);
static int aeui_combo_bound(const char* combo);

int aether_ui_window_key_deliver(const char* key_name, int mods) {
    // Registered shortcuts get first refusal, in every way an app may have
    // written the key (aether_ui_combo.h), then the window's any-key handler.
    int fired = 0;
    const char* k = key_name ? key_name : "";
    char ways[3][AEUI_COMBO_MAX], base[32];
    int n_ways = aeui_combo_spellings(mods, k, aeui_combo_unshifted(k, base, sizeof(base)), ways);
    int w = 0;
    while (w < n_ways && !aeui_combo_bound(ways[w])) w++;
    fired = aeui_shortcut_dispatch(ways[w < n_ways ? w : 0]);
    // With Shift alone a shortcut on "g" takes a typed G too, as on AppKit
    // (it used to fire under Ctrl and Cmd as well, as nowhere else).
    if (!fired && mods == AEUI_COMBO_SHIFT && k[0] && !k[1]) {
        aeui_combo_spellings(0, k, NULL, ways);
        fired = aeui_try_fire_shortcut(ways[0]);
    }
    // A shortcut that took the key is the key's end, as on the desktops (a
    // shortcut consumes it there before any key handler hears it): the
    // grid's editor's Tab moved twice, its shortcut's and the key handler's.
    if (fired) { aether_ui_key_claim_impl(); return 1; }
    for (int i = 0, n = g_window_key_count; i < n; i++) {
        AeClosure* c = g_window_key_closures[i];
        if (!c || !c->fn) continue;
        ((void(*)(void*, const char*, int))c->fn)(c->env, k, mods);
        fired = 1;
    }
    return fired;
}
void aether_ui_window_on_file_drop_impl(void* boxed_closure) {
    g_window_file_drop_closure = (AeClosure*)boxed_closure;
}
int aether_ui_window_file_drop_deliver(const char* paths) {
    if (!g_window_file_drop_closure || !g_window_file_drop_closure->fn) return 0;
    ((void(*)(void*, const char*))g_window_file_drop_closure->fn)(
        g_window_file_drop_closure->env, paths ? paths : "");
    return 1;
}

// --- Alert (UIAlertController) ----------------------------------------------
void aether_ui_alert_impl(const char* title, const char* message) {
    if (aeui_is_headless()) {                // no modal loop without a user
        free(aether_ui_prompt_headless(AEUI_PROMPT_ALERT, title, message));
        return;
    }
    UIViewController* top = aeui_top_vc();
    if (!top) return;
    UIAlertController* a = [UIAlertController
        alertControllerWithTitle:[NSString stringWithUTF8String:title ? title : ""]
                         message:[NSString stringWithUTF8String:message ? message : ""]
                  preferredStyle:UIAlertControllerStyleAlert];
    [a addAction:[UIAlertAction actionWithTitle:@"OK"
                                          style:UIAlertActionStyleDefault handler:nil]];
    [top presentViewController:a animated:YES completion:nil];
}

// --- Toast — transient label overlay on the key window, auto-dismiss --------
int aether_ui_toast_impl(int win_handle, const char* text, int ms) {
    (void)win_handle;
    if (aeui_is_headless()) return 1;
    UIWindow* w = aeui_key_window();
    if (!w) return 0;
    UILabel* toast = [[UILabel alloc] init];
    toast.text = [NSString stringWithUTF8String:text ? text : ""];
    toast.textColor = [UIColor whiteColor];
    toast.backgroundColor = [UIColor colorWithWhite:0.0 alpha:0.8];
    toast.textAlignment = NSTextAlignmentCenter;
    toast.layer.cornerRadius = 8.0;
    toast.clipsToBounds = YES;
    toast.translatesAutoresizingMaskIntoConstraints = NO;
    [w addSubview:toast];
    // T6: say it, politely (the label is not a registered widget, so this
    // goes straight to VoiceOver rather than through a11y_announce).
    UIAccessibilityPostNotification(UIAccessibilityAnnouncementNotification, toast.text);
    [NSLayoutConstraint activateConstraints:@[
        [toast.centerXAnchor constraintEqualToAnchor:w.centerXAnchor],
        [toast.bottomAnchor constraintEqualToAnchor:w.safeAreaLayoutGuide.bottomAnchor constant:-40],
        [toast.heightAnchor constraintEqualToConstant:40],
        [toast.leadingAnchor constraintGreaterThanOrEqualToAnchor:w.leadingAnchor constant:20],
    ]];
    double secs = (ms > 0 ? ms : 2000) / 1000.0;
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(secs * NSEC_PER_SEC)),
                   dispatch_get_main_queue(), ^{
        [UIView animateWithDuration:0.3 animations:^{ toast.alpha = 0.0; }
                         completion:^(BOOL f){ (void)f; [toast removeFromSuperview]; }];
    });
    return 1;
}


// ===========================================================================
// Pass 6 wave 5 — container subsystems: tabs, navstack, splitview.
// ===========================================================================

// --- Tabs — UISegmentedControl strip over a swapped content host -----------
// The tabs widget is a vertical stack [segmented ; contentHost]. Each page is a
// vstack; selecting swaps the single child of contentHost. Matches the AppKit
// NSTabView model (tab_add returns the page vstack to attach children to).
typedef struct {
    int tabs_handle;
    int content_host;          // widget handle of the content UIView
    UISegmentedControl* seg;   // the strip (unretained; held by the view tree)
    int* pages;                // page widget handles
    int page_count, page_cap;
    int selected;
    AeClosure* on_change;
} AeuiTabsState;
static AeuiTabsState* tabs_states = NULL;
static int tabs_state_count = 0, tabs_state_cap = 0;

static AeuiTabsState* tabs_state_for(int handle) {
    for (int i = 0; i < tabs_state_count; i++)
        if (tabs_states[i].tabs_handle == handle) return &tabs_states[i];
    return NULL;
}

@interface AeuiTabsTarget : NSObject
@property (nonatomic, assign) int tabsHandle;
@end
@implementation AeuiTabsTarget
- (void)changed:(UISegmentedControl*)s {
    aether_ui_tabs_select(self.tabsHandle, (int)s.selectedSegmentIndex);
}
@end

int aether_ui_tabs_create(void* boxed_closure) {
    UIStackView* root = [[UIStackView alloc] init];
    root.axis = UILayoutConstraintAxisVertical;
    root.spacing = 6;
    root.alignment = UIStackViewAlignmentFill;
    root.translatesAutoresizingMaskIntoConstraints = NO;
    int handle = register_widget_typed((__bridge void*)root, AUI_TABS);

    UISegmentedControl* seg = [[UISegmentedControl alloc] init];
    seg.translatesAutoresizingMaskIntoConstraints = NO;
    [root addArrangedSubview:seg];
    UIView* host = [[UIView alloc] init];
    host.translatesAutoresizingMaskIntoConstraints = NO;
    int host_h = register_widget_typed((__bridge void*)host, AUI_ZSTACK);  // fill-child host
    [root addArrangedSubview:host];

    AeuiTabsTarget* t = [[AeuiTabsTarget alloc] init];
    t.tabsHandle = handle;
    [seg addTarget:t action:@selector(changed:) forControlEvents:UIControlEventValueChanged];
    aeui_own_helper(seg, t);

    if (tabs_state_count >= tabs_state_cap) {
        tabs_state_cap = tabs_state_cap == 0 ? 8 : tabs_state_cap * 2;
        tabs_states = realloc(tabs_states, sizeof(AeuiTabsState) * tabs_state_cap);
    }
    AeuiTabsState* ts = &tabs_states[tabs_state_count++];
    ts->tabs_handle = handle;
    ts->content_host = host_h;
    ts->seg = seg;
    ts->pages = NULL; ts->page_count = 0; ts->page_cap = 0;
    ts->selected = 0;
    ts->on_change = (AeClosure*)boxed_closure;
    return handle;
}

int aether_ui_tab_add(int tabs_handle, const char* title) {
    AeuiTabsState* ts = tabs_state_for(tabs_handle);
    if (!ts) return 0;
    int page = aether_ui_vstack_create(8);
    if (ts->page_count >= ts->page_cap) {
        ts->page_cap = ts->page_cap == 0 ? 4 : ts->page_cap * 2;
        ts->pages = realloc(ts->pages, sizeof(int) * ts->page_cap);
    }
    ts->pages[ts->page_count] = page;
    [ts->seg insertSegmentWithTitle:[NSString stringWithUTF8String:title ? title : ""]
                            atIndex:ts->page_count animated:NO];
    ts->page_count++;
    if (ts->page_count == 1) {   // first page becomes visible
        ts->seg.selectedSegmentIndex = 0;
        aether_ui_tabs_select(tabs_handle, 0);
    }
    return page;
}

static void aeui_tabs_show(AeuiTabsState* ts, int index) {
    ts->selected = index;
    ts->seg.selectedSegmentIndex = index;
    aether_ui_widget_set_child_impl(ts->content_host, ts->pages[index]);
}

void aether_ui_tabs_select(int tabs_handle, int index) {
    AeuiTabsState* ts = tabs_state_for(tabs_handle);
    if (!ts || index < 0 || index >= ts->page_count) return;
    int changed = ts->selected != index;
    aeui_tabs_show(ts, index);
    if (changed && ts->on_change && ts->on_change->fn)
        ((void(*)(void*, intptr_t))ts->on_change->fn)(ts->on_change->env, (intptr_t)index);
}
int aether_ui_tabs_selected(int tabs_handle) {
    AeuiTabsState* ts = tabs_state_for(tabs_handle);
    return ts && ts->page_count ? ts->selected : -1;
}

void aether_ui_tabs_remove(int tabs_handle, int index) {
    AeuiTabsState* ts = tabs_state_for(tabs_handle);
    if (!ts || index < 0 || index >= ts->page_count) return;
    UIView* page = (__bridge UIView*)aether_ui_get_widget(ts->pages[index]);
    int now = ts->selected;
    for (int p = index + 1; p < ts->page_count; p++) ts->pages[p - 1] = ts->pages[p];
    ts->page_count--;
    [ts->seg removeSegmentAtIndex:index animated:NO];
    if (now > index || now >= ts->page_count) now--;
    ts->selected = now < 0 ? 0 : now;
    if (ts->page_count) aeui_tabs_show(ts, ts->selected);
    aeui_unregister_view_tree(page);
    [page removeFromSuperview];
}

void aether_ui_tabs_move(int tabs_handle, int from, int to) {
    AeuiTabsState* ts = tabs_state_for(tabs_handle);
    if (!ts || from == to || from < 0 || to < 0 || from >= ts->page_count || to >= ts->page_count) return;
    int page = ts->pages[from], showing = ts->pages[ts->selected];
    int step = from < to ? 1 : -1;
    for (int p = from; p != to; p += step) ts->pages[p] = ts->pages[p + step];
    ts->pages[to] = page;
    NSString* title = [ts->seg titleForSegmentAtIndex:from] ?: @"";
    [ts->seg removeSegmentAtIndex:from animated:NO];
    [ts->seg insertSegmentWithTitle:title atIndex:to animated:NO];
    for (int p = 0; p < ts->page_count; p++) if (ts->pages[p] == showing) ts->selected = p;
    ts->seg.selectedSegmentIndex = ts->selected;
}

void aether_ui_tabs_set_title(int tabs_handle, int index, const char* title) {
    AeuiTabsState* ts = tabs_state_for(tabs_handle);
    if (!ts || index < 0 || index >= ts->page_count) return;
    [ts->seg setTitle:[NSString stringWithUTF8String:title ? title : ""] forSegmentAtIndex:index];
}

const char* aether_ui_tabs_title(int tabs_handle, int index) {
    AeuiTabsState* ts = tabs_state_for(tabs_handle);
    if (!ts || index < 0 || index >= ts->page_count) return "";
    const char* t = [[ts->seg titleForSegmentAtIndex:index] UTF8String];
    return t ? t : "";
}

int aether_ui_tabs_count(int tabs_handle) {
    AeuiTabsState* ts = tabs_state_for(tabs_handle);
    return ts ? ts->page_count : 0;
}
void aether_ui_tabs_set_on_change(int tabs_handle, void* boxed_closure) {
    AeuiTabsState* ts = tabs_state_for(tabs_handle);
    if (ts) ts->on_change = (AeClosure*)boxed_closure;
}

// --- Navstack — one visible page; title bar + body; depth tracked -----------
// Matches the AppKit model: the container holds exactly one page at a time
// (push replaces it), and depth is what the driver observes. A title becomes a
// real text widget above the body (no per-platform title chrome).
static const char kNavDepth;

int aether_ui_navstack_create(void) {
    UIView* v = [[UIView alloc] init];
    v.translatesAutoresizingMaskIntoConstraints = NO;
    return register_widget_typed((__bridge void*)v, AUI_NAVSTACK);
}
void aether_ui_navstack_push(int handle, const char* title, int body_handle) {
    UIView* container = (__bridge UIView*)aether_ui_get_widget(handle);
    if (!container || body_handle < 1) return;
    int page = body_handle;
    if (title && title[0]) {
        int wrap = aether_ui_vstack_create(0);
        int bar = aether_ui_text_create(title);
        aether_ui_widget_add_child_ctx((void*)(intptr_t)wrap, bar);
        aether_ui_widget_add_child_ctx((void*)(intptr_t)wrap, body_handle);
        page = wrap;
    }
    aether_ui_widget_set_child_impl(handle, page);   // one page at a time
    NSNumber* d = objc_getAssociatedObject(container, &kNavDepth);
    objc_setAssociatedObject(container, &kNavDepth, @((d ? d.intValue : 0) + 1),
                             OBJC_ASSOCIATION_RETAIN_NONATOMIC);
}
void aether_ui_navstack_pop(int handle) {
    UIView* container = (__bridge UIView*)aether_ui_get_widget(handle);
    if (!container) return;
    NSNumber* d = objc_getAssociatedObject(container, &kNavDepth);
    int depth = d ? d.intValue : 0;
    if (depth <= 0) return;   // root: no-op
    // Retired as well as detached, so the driver's count shrinks with the
    // page (the spec that caught this on win32 and AppKit: "pop SHRANK the
    // widget tree").
    for (UIView* k in [container.subviews copy]) {
        aeui_unregister_view_tree(k);
        [k removeFromSuperview];
    }
    objc_setAssociatedObject(container, &kNavDepth, @(depth - 1),
                             OBJC_ASSOCIATION_RETAIN_NONATOMIC);
}
int aether_ui_navstack_depth(int handle) {
    UIView* container = (__bridge UIView*)aether_ui_get_widget(handle);
    if (!container) return 0;
    NSNumber* d = objc_getAssociatedObject(container, &kNavDepth);
    return d ? d.intValue : 0;
}

// --- Splitview — two panes, first sized to the divider position -------------
// UIKit has no draggable NSSplitView; a horizontal/vertical stack with the
// first pane pinned to a position constraint gives a real two-pane split (drag
// is a later refinement). vertical follows the GTK/ABI sense: vertical=1 stacks
// the panes vertically (axis vertical). The position constraint is stored on
// the view for split_position/set_position.
static const char kSplitConstraint;
static const char kSplitVertical;

// An AeuiStackView, without packing, so on_layout can be heard on a split
// view as on any stack (it registers on AeuiStackView only, and a plain
// UIStackView split never fired), as on GTK4, AppKit, Win32 and Android.
int aether_ui_splitview_create(int vertical) {
    UIStackView* sv = [[AeuiStackView alloc] init];
    sv.axis = vertical ? UILayoutConstraintAxisVertical : UILayoutConstraintAxisHorizontal;
    sv.distribution = UIStackViewDistributionFill;
    sv.alignment = UIStackViewAlignmentFill;
    sv.spacing = 1;
    sv.translatesAutoresizingMaskIntoConstraints = NO;
    int h = register_widget_typed((__bridge void*)sv, AUI_SPLITVIEW);
    objc_setAssociatedObject(sv, &kSplitVertical, @(vertical),
                             OBJC_ASSOCIATION_RETAIN_NONATOMIC);
    return h;
}
void aether_ui_split_set_position_impl(int handle, int px) {
    UIView* v = (__bridge UIView*)aether_ui_get_widget(handle);
    if (!v || ![v isKindOfClass:[UIStackView class]]) return;
    UIStackView* sv = (UIStackView*)v;
    if (sv.arrangedSubviews.count < 1) return;
    UIView* first = sv.arrangedSubviews[0];
    NSNumber* vert = objc_getAssociatedObject(v, &kSplitVertical);
    // It stops at the first pane's own minimum, as the other backends' dividers
    // do: this constraint is required and the minimum is not, so a smaller
    // position would win over it (and be reported).
    int floor_px = aeui_floor_of(first, (vert && vert.boolValue) ? &kAeMinHeightKey : &kAeMinWidthKey);
    if (px < floor_px) px = floor_px;
    NSLayoutConstraint* c = objc_getAssociatedObject(v, &kSplitConstraint);
    if (c) c.active = NO;
    c = (vert && vert.boolValue)
        ? [first.heightAnchor constraintEqualToConstant:px]
        : [first.widthAnchor constraintEqualToConstant:px];
    c.active = YES;
    objc_setAssociatedObject(v, &kSplitConstraint, c, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
}
int aether_ui_split_position_impl(int handle) {
    UIView* v = (__bridge UIView*)aether_ui_get_widget(handle);
    if (!v) return 0;
    NSLayoutConstraint* c = objc_getAssociatedObject(v, &kSplitConstraint);
    return c ? (int)c.constant : 0;
}


// ===========================================================================
// Pass 6 wave 6 — in-window overlays (toast / modal / tooltip / dropdown).
// Drawn inside the key window, never a compositor popup. The table is
// append-only and monotonic (close flips `live` to 0, never removes) so
// GET /overlays lists every overlay ever opened — a toast must be observably
// DEAD, not absent (matches AppKit/GTK4). Headless (no window) still tracks the
// entry state so specs can observe it; views are added only when a window
// exists. Modal scrim uses a real UIBlurEffect for "blur", a dim fill otherwise.
// ===========================================================================
// Reduced motion: the person's setting or a spec's (see the backend ABI).
static int aeui_animations_off(void) {
    return aether_ui_reduced_motion_impl();
}

// Settings > Accessibility > Motion > Reduce Motion.
int aether_ui_os_reduced_motion_check(void) {
    return UIAccessibilityIsReduceMotionEnabled() ? 1 : 0;
}

// The person's settings, and the insets. The body is laid out inside the safe
// area (aeui_build_root_vc), and the software keyboard comes up over it: what
// it covers of the body is measured from where each is in the window.
static CGRect aeui_keyboard_frame;   // the screen's, where it is going to be
int aether_ui_os_setting_check(int which) {
    if (which == AEUI_SET_HIGH_CONTRAST) return UIAccessibilityDarkerSystemColorsEnabled() ? 1 : 0;
    if (which == AEUI_SET_REDUCED_TRANSPARENCY) return UIAccessibilityIsReduceTransparencyEnabled() ? 1 : 0;
    if (which == AEUI_SET_TEXT_SCALE)
        return (int)lround([UIFont preferredFontForTextStyle:UIFontTextStyleBody].pointSize / 17.0 * 100.0);
    UIView* body = (__bridge UIView*)aether_ui_get_widget(g_root_handle);
    UIWindow* w = body.window;
    if (!w) return 0;
    if (which == AEUI_SET_INSET_KEYBOARD) {
        if (CGRectIsEmpty(aeui_keyboard_frame)) return 0;
        CGRect k = [w convertRect:aeui_keyboard_frame fromCoordinateSpace:w.screen.coordinateSpace];
        CGRect b = [body convertRect:body.bounds toView:w];
        // One that floats or is split does not cover the foot.
        if (!CGRectIntersectsRect(k, b) || CGRectGetMaxY(k) < CGRectGetMaxY(b)) return 0;
        return (int)lround(CGRectGetMaxY(b) - MAX(CGRectGetMinY(k), CGRectGetMinY(b)));
    }
    UIEdgeInsets i = w.safeAreaInsets;
    CGFloat v = which == AEUI_SET_INSET_TOP ? i.top : which == AEUI_SET_INSET_RIGHT ? i.right
              : which == AEUI_SET_INSET_BOTTOM ? i.bottom : i.left;
    return (int)ceil(v);
}
// From the start, not from the first question: a keyboard may be up by then.
static void aeui_watch_keyboard(void) {
    static int watched = 0;
    if (watched) return;
    watched = 1;
    [[NSNotificationCenter defaultCenter] addObserverForName:UIKeyboardWillChangeFrameNotification
        object:nil queue:nil usingBlock:^(NSNotification* n) {
            aeui_keyboard_frame = [n.userInfo[UIKeyboardFrameEndUserInfoKey] CGRectValue];
            aether_ui_settings_maybe_changed();
        }];
    [[NSNotificationCenter defaultCenter] addObserverForName:UIKeyboardWillHideNotification
        object:nil queue:nil usingBlock:^(NSNotification* n) {
            (void)n;
            aeui_keyboard_frame = CGRectZero;
            aether_ui_settings_maybe_changed();
        }];
}
void aether_ui_watch_settings_impl(void) {
    static int watched = 0;
    if (watched) return;
    watched = 1;
    for (NSNotificationName name in @[ UIAccessibilityDarkerSystemColorsStatusDidChangeNotification,
            UIAccessibilityReduceTransparencyStatusDidChangeNotification,
            UIAccessibilityReduceMotionStatusDidChangeNotification,
            UIContentSizeCategoryDidChangeNotification ])
        [[NSNotificationCenter defaultCenter] addObserverForName:name object:nil
            queue:[NSOperationQueue mainQueue]
            usingBlock:^(NSNotification* n) { (void)n; aether_ui_settings_maybe_changed(); }];
}

typedef struct {
    UIView* __unsafe_unretained content;   // owned by the window tree
    UIView* __unsafe_unretained scrim;
    AeClosure* on_dismiss;
    int modal, live, exiting, exit_played, trans_ms;
    char* trans_kind;   // "fade"/"slide-up"/…; NULL = fade
    char* material;     // "dim" | "blur" | "tint"
} OverlayEntry;
static OverlayEntry* overlays = NULL;
static int overlay_count = 0, overlay_capacity = 0;
static OverlayEntry* overlay_at(int handle) {
    if (handle < 1 || handle > overlay_count) return NULL;
    return &overlays[handle - 1];
}

@interface AeuiScrimTarget : NSObject
@property (nonatomic, assign) int overlayHandle;
@end
@implementation AeuiScrimTarget
- (void)tap {
    OverlayEntry* e = overlay_at(self.overlayHandle);
    if (!e || !e->live) return;
    if (e->on_dismiss && e->on_dismiss->fn)   // scrim click is the ONLY dismiss path
        ((void(*)(void*))e->on_dismiss->fn)(e->on_dismiss->env);
    aether_ui_overlay_close_impl(self.overlayHandle);
}
@end

// Placement geometry for overlay_beside (toolkit-envy T4; the ABI comment
// says what each `what` is), in the key window's coordinates, which an
// overlay at anchor 0 counts its leading and top constants from.
int aether_ui_overlay_geom_impl(int win_handle, int handle, int what) {
    (void)win_handle;
    UIWindow* w = aeui_key_window();
    if (!w) return 0;
    if (what == 4) return (int)lround(w.bounds.size.width);
    if (what == 5) return (int)lround(w.bounds.size.height);
    UIView* v = (__bridge UIView*)aether_ui_get_widget(handle);
    if (!v) return 0;
    if (what == 6 || what == 7) {
        CGSize fit = [v systemLayoutSizeFittingSize:UILayoutFittingCompressedSize];
        return (int)lround(what == 6 ? fit.width : fit.height);
    }
    CGRect r = [v convertRect:v.bounds toView:w];
    int x0 = (int)lround(r.origin.x), y0 = (int)lround(r.origin.y);
    switch (what) {
        case 0: return x0;
        case 1: return y0;
        case 2: return (int)lround(r.origin.x + r.size.width) - x0;
        default: return (int)lround(r.origin.y + r.size.height) - y0;
    }
}

int aether_ui_overlay_open_impl(int win_handle, int content_handle,
                                int anchor, int dx, int dy, int modal) {
    (void)win_handle;
    if (overlay_count >= overlay_capacity) {
        overlay_capacity = overlay_capacity == 0 ? 8 : overlay_capacity * 2;
        overlays = realloc(overlays, sizeof(OverlayEntry) * overlay_capacity);
    }
    OverlayEntry* e = &overlays[overlay_count];
    memset(e, 0, sizeof(*e));
    e->modal = modal; e->live = 1; e->trans_ms = 0;
    e->material = strdup("dim");
    int handle = ++overlay_count;   // 1-based

    UIWindow* w = aeui_key_window();
    UIView* content = (__bridge UIView*)aether_ui_get_widget(content_handle);
    if (w && content) {
        if (modal) {
            UIView* scrim;
            if (strcmp(e->material, "blur") == 0) {
                scrim = [[UIVisualEffectView alloc]
                    initWithEffect:[UIBlurEffect effectWithStyle:UIBlurEffectStyleSystemMaterial]];
            } else {
                scrim = [[UIView alloc] init];
                scrim.backgroundColor = [UIColor colorWithWhite:0.0 alpha:0.4];
            }
            scrim.translatesAutoresizingMaskIntoConstraints = NO;
            [w addSubview:scrim];
            [NSLayoutConstraint activateConstraints:@[
                [scrim.topAnchor constraintEqualToAnchor:w.topAnchor],
                [scrim.leadingAnchor constraintEqualToAnchor:w.leadingAnchor],
                [scrim.trailingAnchor constraintEqualToAnchor:w.trailingAnchor],
                [scrim.bottomAnchor constraintEqualToAnchor:w.bottomAnchor],
            ]];
            AeuiScrimTarget* t = [[AeuiScrimTarget alloc] init];
            t.overlayHandle = handle;
            [scrim addGestureRecognizer:
                [[UITapGestureRecognizer alloc] initWithTarget:t action:@selector(tap)]];
            scrim.userInteractionEnabled = YES;
            aeui_own_helper(scrim, t);
            objc_setAssociatedObject(scrim, "aeui-scrim", @(1), OBJC_ASSOCIATION_RETAIN_NONATOMIC);
            e->scrim = scrim;
        }
        content.translatesAutoresizingMaskIntoConstraints = NO;
        // A widget put in an overlay again (the same text moved under a new
        // point) leaves its last placement: removing it from its superview
        // takes the old constraints with it, else they fight the new ones.
        [content removeFromSuperview];
        [w addSubview:content];
        UILayoutGuide* g = w.safeAreaLayoutGuide;
        if (anchor == 0) {   // absolute top-left placement (tooltips at a point)
            [content.leadingAnchor constraintEqualToAnchor:w.leadingAnchor constant:dx].active = YES;
            [content.topAnchor constraintEqualToAnchor:w.topAnchor constant:dy].active = YES;
        } else {             // centred, with offset (toasts/modals)
            [content.centerXAnchor constraintEqualToAnchor:g.centerXAnchor constant:dx].active = YES;
            [content.centerYAnchor constraintEqualToAnchor:g.centerYAnchor constant:dy].active = YES;
        }
        if (!aeui_animations_off()) {   // enter fade
            content.alpha = 0.0; if (e->scrim) e->scrim.alpha = 0.0;
            [UIView animateWithDuration:0.15 animations:^{
                UIView* c = (__bridge UIView*)aether_ui_get_widget(content_handle);
                c.alpha = 1.0;
                OverlayEntry* ee = overlay_at(handle);
                if (ee && ee->scrim) ee->scrim.alpha = 1.0;
            }];
        }
    }
    return handle;
}

void aether_ui_overlay_close_impl(int overlay_handle) {
    OverlayEntry* e = overlay_at(overlay_handle);
    if (!e || !e->live) return;
    int h = overlay_handle;
    void (^finalize)(void) = ^{
        OverlayEntry* ee = overlay_at(h);
        if (!ee) return;
        if (ee->scrim)   [ee->scrim removeFromSuperview];
        if (ee->content) [ee->content removeFromSuperview];
        ee->live = 0; ee->exiting = 0;
    };
    if (e->trans_ms > 0 && !aeui_animations_off() && e->content) {
        e->exiting = 1; e->exit_played = 1;
        [UIView animateWithDuration:(e->trans_ms / 1000.0) animations:^{
            OverlayEntry* ee = overlay_at(h);
            if (ee) { if (ee->content) ee->content.alpha = 0.0;
                      if (ee->scrim)   ee->scrim.alpha = 0.0; }
        } completion:^(BOOL done){ (void)done; finalize(); }];
    } else {
        finalize();
    }
}

int  aether_ui_overlay_count_impl(void) { return overlay_count; }
int  aether_ui_overlay_is_live_impl(int h)    { OverlayEntry* e = overlay_at(h); return e ? e->live : 0; }
int  aether_ui_overlay_is_modal_impl(int h)   { OverlayEntry* e = overlay_at(h); return e ? e->modal : 0; }
int  aether_ui_overlay_is_exiting_impl(int h) { OverlayEntry* e = overlay_at(h); return e ? e->exiting : 0; }
int  aether_ui_overlay_exit_played_impl(int h){ OverlayEntry* e = overlay_at(h); return e ? e->exit_played : 0; }
void aether_ui_overlay_set_on_dismiss_impl(int h, void* boxed_closure) {
    OverlayEntry* e = overlay_at(h); if (e) e->on_dismiss = (AeClosure*)boxed_closure;
}
void aether_ui_overlay_set_transition_impl(int h, const char* kind, int ms) {
    OverlayEntry* e = overlay_at(h); if (!e) return;
    free(e->trans_kind); e->trans_kind = kind ? strdup(kind) : NULL;
    e->trans_ms = ms;
}
void aether_ui_overlay_set_material_impl(int h, const char* kind) {
    OverlayEntry* e = overlay_at(h); if (!e) return;
    free(e->material); e->material = strdup(kind ? kind : "dim");
    if (e->scrim && strcmp(e->material, "clear") == 0) e->scrim.backgroundColor = [UIColor clearColor];
}
const char* aether_ui_overlay_material_effective_impl(int h) {
    OverlayEntry* e = overlay_at(h);
    return (e && e->material) ? e->material : "dim";
}

// --- Sheets — a presented UIViewController hosting a body view --------------
typedef struct { int body_handle; UIViewController* __unsafe_unretained vc; } SheetEntry;
static SheetEntry* sheets = NULL;
static int sheet_count = 0, sheet_cap = 0;

int aether_ui_sheet_create_impl(const char* title, int width, int height) {
    (void)title; (void)width; (void)height;
    if (sheet_count >= sheet_cap) {
        sheet_cap = sheet_cap == 0 ? 4 : sheet_cap * 2;
        sheets = realloc(sheets, sizeof(SheetEntry) * sheet_cap);
    }
    sheets[sheet_count].body_handle = 0;
    sheets[sheet_count].vc = nil;
    return ++sheet_count;   // 1-based
}
void aether_ui_sheet_set_body_impl(int handle, int root_handle) {
    if (handle < 1 || handle > sheet_count) return;
    sheets[handle - 1].body_handle = root_handle;
}
void aether_ui_sheet_present_impl(int handle) {
    if (handle < 1 || handle > sheet_count || aeui_is_headless()) return;
    UIViewController* top = aeui_top_vc();
    UIView* body = (__bridge UIView*)aether_ui_get_widget(sheets[handle - 1].body_handle);
    if (!top || !body) return;
    UIViewController* vc = [[UIViewController alloc] init];
    vc.view.backgroundColor = [UIColor systemBackgroundColor];
    body.translatesAutoresizingMaskIntoConstraints = NO;
    [vc.view addSubview:body];
    UILayoutGuide* g = vc.view.safeAreaLayoutGuide;
    [NSLayoutConstraint activateConstraints:@[
        [body.topAnchor constraintEqualToAnchor:g.topAnchor],
        [body.leadingAnchor constraintEqualToAnchor:g.leadingAnchor],
        [body.trailingAnchor constraintEqualToAnchor:g.trailingAnchor],
        [body.bottomAnchor constraintLessThanOrEqualToAnchor:g.bottomAnchor],
    ]];
    sheets[handle - 1].vc = vc;
    [top presentViewController:vc animated:YES completion:nil];
}
void aether_ui_sheet_dismiss_impl(int handle) {
    if (handle < 1 || handle > sheet_count) return;
    UIViewController* vc = sheets[handle - 1].vc;
    // Its widgets leave the registry with it, as on the other backends: a
    // spec, and a screen reader's list, saw the body of a sheet long gone.
    UIView* body = (__bridge UIView*)aether_ui_get_widget(sheets[handle - 1].body_handle);
    if (body) {
        [body removeFromSuperview];
        aeui_unregister_view_tree(body);
    }
    sheets[handle - 1].body_handle = 0;
    sheets[handle - 1].vc = nil;
    if (vc) [vc dismissViewControllerAnimated:YES completion:nil];
}


// ===========================================================================
// Pass 6 wave 7 — grid, form/section, drawn vg tooltips.
// ===========================================================================

// --- Grid — a vertical stack of horizontal row-stacks ------------------------
static const char kGridColSpacing;

int aether_ui_grid_create(int cols, int row_spacing, int col_spacing) {
    UIStackView* g = [[UIStackView alloc] init];
    g.axis = UILayoutConstraintAxisVertical;
    g.spacing = row_spacing;
    g.alignment = UIStackViewAlignmentFill;
    g.translatesAutoresizingMaskIntoConstraints = NO;
    int h = register_widget_typed((__bridge void*)g, AUI_GRID);
    objc_setAssociatedObject(g, &kGridCols, @(cols > 0 ? cols : 1), OBJC_ASSOCIATION_RETAIN_NONATOMIC);
    objc_setAssociatedObject(g, &kGridColSpacing, @(col_spacing), OBJC_ASSOCIATION_RETAIN_NONATOMIC);
    return h;
}

// equal_cells: columns are already equal here (each row fills equally); this
// makes the rows equal too.
void aether_ui_grid_set_uniform(int grid_handle, int on) {
    UIStackView* g = (__bridge UIStackView*)aether_ui_get_widget(grid_handle);
    if (!g || ![g isKindOfClass:[UIStackView class]]) return;
    g.distribution = on ? UIStackViewDistributionFillEqually : UIStackViewDistributionFill;
}

void aether_ui_grid_place(int grid_handle, int child_handle, int row, int col,
                          int row_span, int col_span) {
    (void)row_span; (void)col_span;   // spans are a later refinement
    UIStackView* g = (__bridge UIStackView*)aether_ui_get_widget(grid_handle);
    UIView* child = (__bridge UIView*)aether_ui_get_widget(child_handle);
    if (!g || !child || ![g isKindOfClass:[UIStackView class]] || row < 0 || col < 0) return;
    NSNumber* csn = objc_getAssociatedObject(g, &kGridColSpacing);
    CGFloat colSpacing = csn ? csn.doubleValue : 0;
    // Ensure `row` row-stacks exist.
    while ((int)g.arrangedSubviews.count <= row) {
        UIStackView* r = [[UIStackView alloc] init];
        r.axis = UILayoutConstraintAxisHorizontal;
        r.spacing = colSpacing;
        r.alignment = UIStackViewAlignmentFill;
        r.distribution = UIStackViewDistributionFillEqually;
        r.translatesAutoresizingMaskIntoConstraints = NO;
        [g addArrangedSubview:r];
    }
    UIStackView* rowStack = (UIStackView*)g.arrangedSubviews[row];
    // Pad the row with empty cells up to `col`, then drop the child in.
    while ((int)rowStack.arrangedSubviews.count < col) {
        UIView* pad = [[UIView alloc] init];
        pad.translatesAutoresizingMaskIntoConstraints = NO;
        [rowStack addArrangedSubview:pad];
    }
    child.translatesAutoresizingMaskIntoConstraints = NO;
    if (col < (int)rowStack.arrangedSubviews.count) {
        UIView* existing = rowStack.arrangedSubviews[col];
        [rowStack insertArrangedSubview:child atIndex:col];
        [existing removeFromSuperview];   // replace the placeholder/old cell
    } else {
        [rowStack addArrangedSubview:child];
    }
}

// --- Form / section — grouped vstacks; a section carries a title header ------
int aether_ui_form_create(void) {
    UIStackView* f = [[UIStackView alloc] init];
    f.axis = UILayoutConstraintAxisVertical;
    f.spacing = 16;
    f.alignment = UIStackViewAlignmentFill;
    f.translatesAutoresizingMaskIntoConstraints = NO;
    return register_widget_typed((__bridge void*)f, AUI_FORM);
}
// The DSL's section() returns handle + 1 as the box its children go into
// (the inner container GTK4 and AppKit register right after the frame), so
// the inner stack is registered before the title: it used to be the title,
// and a section's fields were added to a UILabel.
int aether_ui_form_section_create(const char* title) {
    int section = aether_ui_vstack_create(8);
    int inner = aether_ui_vstack_create(8);          // handle + 1: the children's box
    if (title && title[0]) {
        int header = aether_ui_text_create(title);   // real text widget the driver sees
        aether_ui_set_font_bold(header, 1);
        aether_ui_widget_add_child_ctx((void*)(intptr_t)section, header);
    }
    aether_ui_widget_add_child_ctx((void*)(intptr_t)section, inner);
    // Mark it a form section for the driver's kind reporting.
    if (section >= 1 && section <= widget_count) widget_types[section - 1] = AUI_FORM;
    return section;
}

// --- Drawn vg tooltip — a single reused overlay following the pointer --------
static int g_vg_tooltip_overlay = 0;   // 0 = none live
int aether_ui_vg_tooltip_show_impl(int canvas_id, const char* text, double cx, double cy) {
    (void)canvas_id;
    if (g_vg_tooltip_overlay && aether_ui_overlay_is_live_impl(g_vg_tooltip_overlay))
        aether_ui_overlay_close_impl(g_vg_tooltip_overlay);
    UILabel* label = [[UILabel alloc] init];
    label.text = [NSString stringWithUTF8String:text ? text : ""];
    label.textColor = [UIColor whiteColor];
    label.backgroundColor = [UIColor colorWithWhite:0.0 alpha:0.85];
    label.font = [UIFont systemFontOfSize:13];
    label.translatesAutoresizingMaskIntoConstraints = NO;
    label.layer.cornerRadius = 4.0;
    label.clipsToBounds = YES;
    int content = register_widget_typed((__bridge void*)label, AUI_TEXT);
    // anchor 0 = absolute placement at (cx, cy), non-modal.
    g_vg_tooltip_overlay = aether_ui_overlay_open_impl(0, content, 0, (int)cx, (int)cy, 0);
    return g_vg_tooltip_overlay;
}
void aether_ui_vg_tooltip_hide_impl(void) {
    if (g_vg_tooltip_overlay) {
        aether_ui_overlay_close_impl(g_vg_tooltip_overlay);
        g_vg_tooltip_overlay = 0;
    }
}
int aether_ui_vg_tooltip_drawn_impl(void) {
    return (g_vg_tooltip_overlay && aether_ui_overlay_is_live_impl(g_vg_tooltip_overlay)) ? 1 : 0;
}


// ===========================================================================
// Pass 6 wave 8 — menus (action sheet + context menu), file pickers, file
// icons, local notifications.
// ===========================================================================

// --- Menus — a menu record; popup as a UIAlertController action sheet --------
// iOS has no persistent NSMenu tree. A `menu` is a list of (label, closure)
// items; menu_popup shows them as an action sheet anchored to the widget (a
// popover on iPad). The menu-BAR family has no iOS analogue (an iPad menu bar
// is built at launch via UIMenuBuilder, not mutated live), so those record the
// structure but do not display — documented, not silently dropped.
// An item's `keys` is its accelerator as text, or NULL; `submenu` the menu it
// opens, or 0.
typedef struct { char* label; char* keys; AeClosure* closure; int is_sep, submenu, checked; } AeuiMenuItem;
typedef struct { char* label; AeuiMenuItem* items; int count, cap; int is_bar; } AeuiMenuRec;
static AeuiMenuRec* menus = NULL;
static int menu_count = 0, menu_cap = 0;

static int menu_new(const char* label, int is_bar) {
    if (menu_count >= menu_cap) {
        menu_cap = menu_cap == 0 ? 8 : menu_cap * 2;
        menus = realloc(menus, sizeof(AeuiMenuRec) * menu_cap);
    }
    AeuiMenuRec* m = &menus[menu_count];
    m->label = strdup(label ? label : "");
    m->items = NULL; m->count = 0; m->cap = 0; m->is_bar = is_bar;
    return ++menu_count;
}
static void menu_push_item(int h, const char* label, void* closure, int is_sep) {
    if (h < 1 || h > menu_count) return;
    AeuiMenuRec* m = &menus[h - 1];
    if (m->count >= m->cap) {
        m->cap = m->cap == 0 ? 8 : m->cap * 2;
        m->items = realloc(m->items, sizeof(AeuiMenuItem) * m->cap);
    }
    m->items[m->count].label = strdup(label ? label : "");
    m->items[m->count].closure = (AeClosure*)closure;
    m->items[m->count].is_sep = is_sep;
    m->items[m->count].keys = NULL;
    m->items[m->count].submenu = 0;
    m->items[m->count].checked = 0;
    m->count++;
}

int aether_ui_menu_create(const char* label) { return menu_new(label, 0); }
int aether_ui_menu_bar_create(void)          { return menu_new("", 1); }
void aether_ui_menu_add_item(int menu_handle, const char* label, void* boxed_closure) {
    menu_push_item(menu_handle, label, boxed_closure, 0);
    // The driver's side-store: GET /menus and /menu/{h}/activate?label=.
    aether_ui_menu_item_record(menu_handle, label ? label : "", boxed_closure);
}
void aether_ui_menu_add_separator(int menu_handle) {
    menu_push_item(menu_handle, "", NULL, 1);
    aether_ui_menu_separator_record(menu_handle);
}
// menu_item_accel: UIKit has no menu bar to draw an accelerator in, so it
// is in the label ("Save  ⌘S"), and a hardware keyboard's key runs it
// through the window's key handling (shortcut).
void aether_ui_menu_add_item_accel(int menu_handle, const char* label,
                                   const char* accel, void* boxed_closure) {
    if (menu_handle < 1 || menu_handle > menu_count) return;
    char text[64];
    aeui_accel_text(accel, text, sizeof(text));
    menu_push_item(menu_handle, label, boxed_closure, 0);
    AeuiMenuRec* rec = &menus[menu_handle - 1];
    if (accel && *accel) rec->items[rec->count - 1].keys = strdup(text);
    aether_ui_menu_item_record(menu_handle, label ? label : "", boxed_closure);
    if (boxed_closure && accel && *accel) {
        char key[32], combo[64];
        int mods = aeui_accel_parse(accel, key, sizeof(key));
        snprintf(combo, sizeof(combo), "%s%s%s%s%s", (mods & AEUI_ACC_CTRL) ? "Ctrl+" : "", (mods & AEUI_ACC_ALT) ? "Alt+" : "",
                 (mods & AEUI_ACC_SHIFT) ? "Shift+" : "", (mods & AEUI_ACC_CMD) ? "Cmd+" : "", key);
        if (key[0]) aether_ui_shortcut_impl(combo, boxed_closure);
    }
    aeui_accel_note(menu_handle, label, accel, boxed_closure);
}

// menu_clear: the menu emptied for building again (a context menu made
// afresh each time it opens).
void aether_ui_menu_clear(int menu_handle) {
    if (menu_handle < 1 || menu_handle > menu_count) return;
    aeui_accel_forget(menu_handle);
    AeuiMenuRec* m = &menus[menu_handle - 1];
    for (int i = 0; i < m->count; i++) { free(m->items[i].label); free(m->items[i].keys); }
    m->count = 0;
    aether_ui_menu_items_forget(menu_handle);
}
// The item's label lives in the record menu_popup builds the sheet from, so
// a relabel there is what the next popup shows.
void aether_ui_menu_item_set_label(int menu_handle, const char* old_label,
                                   const char* new_label) {
    if (!old_label || !new_label) return;
    aether_ui_menu_item_relabel(menu_handle, old_label, new_label);
    if (menu_handle < 1 || menu_handle > menu_count) return;
    AeuiMenuRec* m = &menus[menu_handle - 1];
    for (int i = 0; i < m->count; i++) {
        if (m->items[i].is_sep || strcmp(m->items[i].label, old_label) != 0) continue;
        free(m->items[i].label);
        m->items[i].label = strdup(new_label);
        return;
    }
}
void aether_ui_menu_add_submenu(int parent_menu, int child_menu) {
    if (parent_menu < 1 || parent_menu > menu_count) return;
    if (child_menu < 1 || child_menu > menu_count || aether_ui_menu_within(child_menu, parent_menu)) return;
    menu_push_item(parent_menu, menus[child_menu - 1].label, NULL, 0);
    AeuiMenuRec* p = &menus[parent_menu - 1];
    p->items[p->count - 1].submenu = child_menu;
    aether_ui_menu_submenu_record(parent_menu, menus[child_menu - 1].label, child_menu);
}
void aether_ui_menu_item_set_checked(int menu_handle, const char* label, int checked) {
    if (menu_handle < 1 || menu_handle > menu_count) return;
    if (!aether_ui_menu_item_mark(menu_handle, label, checked)) return;
    AeuiMenuRec* m = &menus[menu_handle - 1];
    for (int i = 0; i < m->count; i++) {
        if (m->items[i].is_sep || strcmp(m->items[i].label, label) != 0) continue;
        m->items[i].checked = checked ? 1 : 0;
        return;
    }
}
// Menu-bar wiring: recorded, not displayed (no live iOS menu bar).
void aether_ui_menu_bar_add_menu(int bar_handle, int menu_handle) { (void)bar_handle; (void)menu_handle; }
void aether_ui_menu_bar_attach(int app_handle, int bar_handle) { (void)app_handle; (void)bar_handle; }
void aether_ui_menu_bar_attach_window(int win_handle, int bar_handle) { (void)win_handle; (void)bar_handle; }
// No bar is ever shown here, so there is none to take away or to report.
void aether_ui_menu_bar_detach(int app_handle) { (void)app_handle; }
void aether_ui_menu_bar_detach_window(int win_handle) { (void)win_handle; }
int  aether_ui_menu_bar_shown(int win_handle) { (void)win_handle; return 0; }

static void aeui_menu_sheet(int menu_handle, UIView* anchor, CGRect at);

void aether_ui_menu_popup(int menu_handle, int anchor_widget) {
    if (aeui_popup_note(menu_handle, anchor_widget)) return;   // the driver's: recorded
    UIView* anchor = (__bridge UIView*)aether_ui_get_widget(anchor_widget);
    aeui_menu_sheet(menu_handle, anchor, anchor ? anchor.bounds : CGRectZero);
}
void aether_ui_menu_popup_at(int menu_handle, int anchor_widget, double x, double y) {
    if (aeui_popup_note_at(menu_handle, anchor_widget, x, y)) return;   // the driver's: recorded
    aeui_menu_sheet(menu_handle, (__bridge UIView*)aether_ui_get_widget(anchor_widget), CGRectMake(x, y, 1, 1));
}

// The menu as an action sheet; on an iPad a popover from `at` in the anchor.
// An item that opens a menu shows that one's sheet in its turn.
static void aeui_menu_sheet(int menu_handle, UIView* anchor, CGRect at) {
    if (menu_handle < 1 || menu_handle > menu_count || aeui_is_headless()) return;
    UIViewController* top = aeui_top_vc();
    if (!top) return;
    AeuiMenuRec* m = &menus[menu_handle - 1];
    UIAlertController* sheet = [UIAlertController
        alertControllerWithTitle:nil message:nil
                  preferredStyle:UIAlertControllerStyleActionSheet];
    for (int i = 0; i < m->count; i++) {
        if (m->items[i].is_sep) continue;   // action sheets have no separators
        AeClosure* c = m->items[i].closure;
        int sub = m->items[i].submenu;
        const char* keys = m->items[i].keys;
        NSString* title = [NSString stringWithFormat:@"%@%@%@%@%@", m->items[i].checked ? @"\u2713 " : @"",
            [NSString stringWithUTF8String:m->items[i].label], keys ? @"  " : @"",
            keys ? [NSString stringWithUTF8String:keys] : @"", sub ? @" \u203a" : @""];
        UIAlertAction* act = [UIAlertAction
            actionWithTitle:title
                      style:UIAlertActionStyleDefault
                    handler:^(UIAlertAction* a){ (void)a;
                        if (sub) aeui_menu_sheet(sub, anchor, at);
                        else if (c && c->fn) ((void(*)(void*))c->fn)(c->env); }];
        act.enabled = c != NULL || sub;   // no closure: a disabled item
        [sheet addAction:act];
    }
    [sheet addAction:[UIAlertAction actionWithTitle:@"Cancel"
                                              style:UIAlertActionStyleCancel handler:nil]];
    if (sheet.popoverPresentationController && anchor) {   // required on iPad
        sheet.popoverPresentationController.sourceView = anchor;
        sheet.popoverPresentationController.sourceRect = at;
    }
    [top presentViewController:sheet animated:YES completion:nil];
}

// --- Context menu (long-press / right-click) via UIContextMenuInteraction ----
static const char kCtxDelegate;

API_AVAILABLE(ios(13.0))
@interface AeuiCtxMenuDelegate : NSObject <UIContextMenuInteractionDelegate>
@property (nonatomic, strong) NSMutableArray<NSDictionary*>* items;  // {t:title, c:NSValue(closure)}
@end
@implementation AeuiCtxMenuDelegate
- (UIContextMenuConfiguration*)contextMenuInteraction:(UIContextMenuInteraction*)interaction
                       configurationForMenuAtLocation:(CGPoint)location {
    (void)interaction; (void)location;
    NSArray<NSDictionary*>* items = self.items;
    return [UIContextMenuConfiguration configurationWithIdentifier:nil
        previewProvider:nil
         actionProvider:^UIMenu*(NSArray<UIMenuElement*>* suggested) {
            (void)suggested;
            NSMutableArray<UIAction*>* acts = [NSMutableArray array];
            for (NSDictionary* it in items) {
                AeClosure* c = (AeClosure*)[it[@"c"] pointerValue];
                [acts addObject:[UIAction actionWithTitle:it[@"t"] image:nil identifier:nil
                    handler:^(__kindof UIAction* a){ (void)a;
                        if (c && c->fn) ((void(*)(void*))c->fn)(c->env); }]];
            }
            return [UIMenu menuWithTitle:@"" children:acts];
        }];
}
@end

static void aeui_ctx_menu_add(int handle, const char* label, void* closure) {
    UIView* v = (__bridge UIView*)aether_ui_get_widget(handle);
    if (!v || !label) return;
    if (@available(iOS 13.0, *)) {
        AeuiCtxMenuDelegate* d = objc_getAssociatedObject(v, &kCtxDelegate);
        if (!d) {
            d = [[AeuiCtxMenuDelegate alloc] init];
            d.items = [NSMutableArray array];
            [v addInteraction:[[UIContextMenuInteraction alloc] initWithDelegate:d]];
            v.userInteractionEnabled = YES;
            objc_setAssociatedObject(v, &kCtxDelegate, d, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
        }
        [d.items addObject:@{ @"t": [NSString stringWithUTF8String:label],
                              @"c": [NSValue valueWithPointer:closure] }];
    }
}
void aether_ui_context_menu_item_impl(int handle, const char* label, void* boxed_closure) {
    aeui_ctx_menu_add(handle, label, boxed_closure);
}
void aether_ui_context_menu_item_accel_impl(int handle, const char* label,
                                            const char* accel, void* boxed_closure) {
    (void)accel;   // iOS context menus don't surface accelerators
    aeui_ctx_menu_add(handle, label, boxed_closure);
}

// --- File pickers — sync ABI, but iOS pickers are ASYNC (UIDocumentPicker) ---
// There is no synchronous modal file panel on iOS, so these return an empty
// selection (safe, caller-owned string). A real picker needs an async ABI —
// tracked in asks/ios-ipados-libaether-and-appstore.md. Headless they answer
// from the shared queue like every other backend (a POST /prompts/answer
// script, else ""), so a spec reaches the same branches here as elsewhere.
char* aether_ui_file_open_types(const char* title, const char* start_dir,
                                const char* types, int several) {
    if (aether_ui_prompt_unattended(AEUI_PROMPT_OPEN, aeui_is_headless()))
        return aether_ui_prompt_headless_files(AEUI_PROMPT_OPEN, title, start_dir, types, several);
    return strdup("");
}
char* aether_ui_file_save_types(const char* title, const char* default_name,
                                const char* types) {
    if (aether_ui_prompt_unattended(AEUI_PROMPT_SAVE, aeui_is_headless()))
        return aether_ui_prompt_headless_files(AEUI_PROMPT_SAVE, title, default_name, types, 0);
    return strdup("");
}
char* aether_ui_file_open(const char* title, const char* start_dir) {
    return aether_ui_file_open_types(title, start_dir, "", 0);
}
char* aether_ui_file_save(const char* title, const char* default_name) {
    return aether_ui_file_save_types(title, default_name, "");
}
char* aether_ui_file_pick_folder(const char* title, const char* start_dir) {
    if (aether_ui_prompt_unattended(AEUI_PROMPT_FOLDER, aeui_is_headless()))
        return aether_ui_prompt_headless(AEUI_PROMPT_FOLDER, title, start_dir);
    return strdup("");
}

// --- File icon — UIImageView from the file (image → itself; else a doc glyph)-
static UIImage* aeui_file_icon(const char* path) {
    if (!path || !path[0]) return nil;
    UIImage* img = [UIImage imageWithContentsOfFile:[NSString stringWithUTF8String:path]];
    if (!img) { if (@available(iOS 13.0, *)) img = [UIImage systemImageNamed:@"doc"]; }
    return img;
}
int aether_ui_file_icon_create(const char* path) {
    UIImageView* iv = [[UIImageView alloc] initWithImage:aeui_file_icon(path)];
    iv.translatesAutoresizingMaskIntoConstraints = NO;
    iv.contentMode = UIViewContentModeScaleAspectFit;
    return register_widget_typed((__bridge void*)iv, AUI_IMAGE);
}
void aether_ui_file_icon_set(int handle, const char* path) {
    UIView* v = (__bridge UIView*)aether_ui_get_widget(handle);
    if (!v || ![v isKindOfClass:[UIImageView class]]) return;
    UIImage* img = aeui_file_icon(path);
    if (aether_ui_image_get_tint(handle) >= 0) img = [img imageWithRenderingMode:UIImageRenderingModeAlwaysTemplate];
    ((UIImageView*)v).image = img;
}

// A CGImage as straight RGBA8, drawn w by h.
static unsigned char* aeui_cg_rgba(CGImageRef cg, size_t w, size_t h, int* out_w, int* out_h) {
    if (!cg || w == 0 || h == 0 || w * h > (size_t)(INT_MAX / 4)) return NULL;
    unsigned char* out = (unsigned char*)calloc(w * h, 4);
    if (!out) return NULL;
    CGColorSpaceRef cs = CGColorSpaceCreateDeviceRGB();
    CGContextRef ctx = CGBitmapContextCreate(out, w, h, 8, w * 4, cs,
        kCGImageAlphaPremultipliedLast | kCGBitmapByteOrder32Big);
    CGColorSpaceRelease(cs);
    if (!ctx) { free(out); return NULL; }
    CGContextSetInterpolationQuality(ctx, kCGInterpolationHigh);
    CGContextDrawImage(ctx, CGRectMake(0, 0, (CGFloat)w, (CGFloat)h), cg);
    CGContextRelease(ctx);
    aether_ui_rgba_unpremultiply(out, w * h);
    *out_w = (int)w;
    *out_h = (int)h;
    return out;
}

unsigned char* aether_ui_image_thumbnail_impl(const char* path, int max_px, int* out_w, int* out_h) {
    *out_w = *out_h = 0;
    struct stat st;
    // A dataless file's contents are in the cloud: reading it would fetch it.
    if (!path || max_px <= 0 || stat(path, &st) != 0 || (st.st_flags & 0x40000000 /* SF_DATALESS */)) return NULL;
    unsigned char* out = NULL;
    @autoreleasepool {
        NSURL* url = [NSURL fileURLWithFileSystemRepresentation:path isDirectory:NO relativeToURL:nil];
        CGImageSourceRef src = CGImageSourceCreateWithURL((__bridge CFURLRef)url, NULL);
        if (src) {
            // The one a camera puts in the file is 160 px: enough up to that.
            CFStringRef from = max_px <= 160 ? kCGImageSourceCreateThumbnailFromImageIfAbsent
                                             : kCGImageSourceCreateThumbnailFromImageAlways;
            NSDictionary* how = @{ (__bridge NSString*)from: @YES,
                                   (__bridge NSString*)kCGImageSourceCreateThumbnailWithTransform: @YES,
                                   (__bridge NSString*)kCGImageSourceThumbnailMaxPixelSize: @(max_px) };
            CGImageRef cg = CGImageSourceCreateThumbnailAtIndex(src, 0, (__bridge CFDictionaryRef)how);
            if (cg) out = aeui_cg_rgba(cg, CGImageGetWidth(cg), CGImageGetHeight(cg), out_w, out_h);
            if (cg) CGImageRelease(cg);
            CFRelease(src);
        }
    }
    return out;
}

// A listing's icon: the system's folder or document symbol, whatever the kind.
unsigned char* aether_ui_file_icon_rgba_impl(const char* path, int px, int* out_w, int* out_h) {
    *out_w = *out_h = 0;
    if (!path || !path[0] || px <= 0) return NULL;
    unsigned char* out = NULL;
    @autoreleasepool {
        struct stat st;
        int dir = stat(path, &st) == 0 && S_ISDIR(st.st_mode);
        UIImage* img = [UIImage systemImageNamed:dir ? @"folder" : @"doc"];
        if (!img) return NULL;
        UIGraphicsImageRendererFormat* f = [UIGraphicsImageRendererFormat preferredFormat];
        f.scale = 1;
        f.opaque = NO;
        CGFloat k = MIN(px / img.size.width, px / img.size.height);
        CGSize s = CGSizeMake(img.size.width * k, img.size.height * k);
        UIImage* drawn = [[[UIGraphicsImageRenderer alloc] initWithSize:CGSizeMake(px, px) format:f]
            imageWithActions:^(UIGraphicsImageRendererContext* c) {
                (void)c;
                [img drawInRect:CGRectMake((px - s.width) / 2, (px - s.height) / 2, s.width, s.height)];
            }];
        out = aeui_cg_rgba(drawn.CGImage, (size_t)px, (size_t)px, out_w, out_h);
    }
    return out;
}

// --- Local notifications (UNUserNotificationCenter) -------------------------
static int g_notify_id = 0;
int aether_ui_notify_request_permission_impl(void) {
    if (aeui_is_headless()) return 1;
    [[UNUserNotificationCenter currentNotificationCenter]
        requestAuthorizationWithOptions:(UNAuthorizationOptionAlert | UNAuthorizationOptionSound)
                      completionHandler:^(BOOL granted, NSError* e){ (void)granted; (void)e; }];
    return 1;   // async grant; report "requested" so app code doesn't block
}
static int aeui_post_notification(const char* title, const char* body, const char* tag) {
    g_notify_id++;
    if (aeui_is_headless()) return g_notify_id;
    UNMutableNotificationContent* content = [[UNMutableNotificationContent alloc] init];
    content.title = [NSString stringWithUTF8String:title ? title : ""];
    content.body  = [NSString stringWithUTF8String:body ? body : ""];
    NSString* ident = (tag && tag[0]) ? [NSString stringWithUTF8String:tag]
                                      : [NSString stringWithFormat:@"aeui_%d", g_notify_id];
    UNNotificationRequest* req = [UNNotificationRequest requestWithIdentifier:ident
                                                                      content:content
                                                                      trigger:nil];
    [[UNUserNotificationCenter currentNotificationCenter]
        addNotificationRequest:req withCompletionHandler:nil];
    return g_notify_id;
}
int aether_ui_notify_impl(const char* title, const char* body) {
    return aeui_post_notification(title, body, NULL);
}
int aether_ui_notify_full_impl(const char* title, const char* body, const char* icon_path,
                               const char* tag, void* boxed_click) {
    (void)icon_path; (void)boxed_click;   // attachment + tap-handler: a later pass
    return aeui_post_notification(title, body, tag);
}


// ===========================================================================
// Pass 6 wave 9 — styled_* readback, wrap (flow layout), vlist scroll hook.
// ===========================================================================

// --- styled_* introspection (reads the values stashed by the set_* setters) --
// Packing matches the AppKit backend: colours as 0xRRGGBB, -1 when unstyled;
// opacity as a percent (stored +1 so 0 = unset); border packed
// (width<<24 | 0x40000000 | rgb); weight as "bold"/"normal"/""; family verbatim.
int aether_ui_styled_bg_impl(int handle) {
    UIView* v = (__bridge UIView*)aether_ui_get_widget(handle);
    if (!v) return -1;
    NSNumber* n = objc_getAssociatedObject(v, "aeui_styled_bg");
    return n ? n.intValue : -1;
}
int aether_ui_styled_fg_impl(int handle) {
    UIView* v = (__bridge UIView*)aether_ui_get_widget(handle);
    if (!v) return -1;
    NSNumber* n = objc_getAssociatedObject(v, "aeui_styled_fg");
    return n ? n.intValue : -1;
}
int aether_ui_styled_opacity_impl(int handle) {
    UIView* v = (__bridge UIView*)aether_ui_get_widget(handle);
    if (!v) return -1;
    NSNumber* n = objc_getAssociatedObject(v, "aeui_styled_opacity");
    return (n && n.intValue > 0) ? n.intValue - 1 : -1;
}
// No style sheets here: each style call styles its widget directly.
int aether_ui_style_loads_impl(void) { return 0; }

int aether_ui_styled_border_impl(int handle) {
    UIView* v = (__bridge UIView*)aether_ui_get_widget(handle);
    if (!v) return -1;
    NSNumber* n = objc_getAssociatedObject(v, "aeui-styled-border");
    return n ? n.intValue : -1;
}
const char* aether_ui_styled_weight_impl(int handle) {
    UIView* v = (__bridge UIView*)aether_ui_get_widget(handle);
    if (!v) return "";
    NSNumber* n = objc_getAssociatedObject(v, "aeui_styled_weight");
    if (!n) return "";
    return n.intValue == 1 ? "bold" : "normal";
}
const char* aether_ui_styled_font_family_impl(int handle) {
    UIView* v = (__bridge UIView*)aether_ui_get_widget(handle);
    if (!v) return "";
    NSString* f = objc_getAssociatedObject(v, "aeui_styled_family");
    return f ? f.UTF8String : "";
}

// --- Wrap — a flow-layout container (left-to-right, wrapping) ----------------
// Children are frame-positioned (not Auto Layout), so add_child_ctx flips them
// to translatesAutoresizingMaskIntoConstraints=YES for a wrap parent.
@interface AeuiWrapView : UIView
@property (nonatomic, assign) CGFloat hgap;
@property (nonatomic, assign) CGFloat vgap;
@end
@implementation AeuiWrapView
- (void)layoutSubviews {
    [super layoutSubviews];
    CGFloat maxw = self.bounds.size.width;
    CGFloat x = 0, y = 0, rowh = 0;
    for (UIView* c in self.subviews) {
        CGSize s = [c sizeThatFits:CGSizeMake(maxw, CGFLOAT_MAX)];
        if (s.width <= 0 || s.height <= 0) s = c.intrinsicContentSize;
        if (x > 0 && x + s.width > maxw) { x = 0; y += rowh + self.vgap; rowh = 0; }
        c.frame = CGRectMake(x, y, s.width, s.height);
        x += s.width + self.hgap;
        if (s.height > rowh) rowh = s.height;
    }
}
- (CGSize)intrinsicContentSize {
    CGFloat maxw = self.bounds.size.width > 0 ? self.bounds.size.width : 320;
    CGFloat x = 0, y = 0, rowh = 0;
    for (UIView* c in self.subviews) {
        CGSize s = [c sizeThatFits:CGSizeMake(maxw, CGFLOAT_MAX)];
        if (s.width <= 0 || s.height <= 0) s = c.intrinsicContentSize;
        if (x > 0 && x + s.width > maxw) { x = 0; y += rowh + self.vgap; rowh = 0; }
        x += s.width + self.hgap;
        if (s.height > rowh) rowh = s.height;
    }
    return CGSizeMake(UIViewNoIntrinsicMetric, y + rowh);
}
@end

int aether_ui_wrap_create(void) {
    AeuiWrapView* v = [[AeuiWrapView alloc] init];
    v.translatesAutoresizingMaskIntoConstraints = NO;
    v.hgap = 8; v.vgap = 8;
    return register_widget_typed((__bridge void*)v, AUI_WRAP);
}

// --- vlist scroll hook — store the closure; fire_scroll (driver) invokes it --
void aether_ui_vlist_attach_scroll_impl(int container_handle, void* on_scroll) {
    UIView* v = (__bridge UIView*)aether_ui_get_widget(container_handle);
    if (!v) return;
    objc_setAssociatedObject(v, "aeui_vscroll",
        [NSValue valueWithPointer:on_scroll], OBJC_ASSOCIATION_RETAIN_NONATOMIC);
}
int aether_ui_fire_scroll(int container_handle, int dy) {
    UIView* v = (__bridge UIView*)aether_ui_get_widget(container_handle);
    if (!v) return 0;
    NSValue* nv = objc_getAssociatedObject(v, "aeui_vscroll");
    if (!nv) return 0;
    AeClosure* c = (AeClosure*)nv.pointerValue;
    if (!c || !c->fn) return 0;
    ((void(*)(void*, intptr_t))c->fn)(c->env, (intptr_t)dy);
    return 1;
}


// ===========================================================================
// Pass 6 wave 10 — row drag-reorder, drag payloads, radio groups, shortcuts.
// ===========================================================================

// --- Row drag-reorder — store the on_drop closure; driver fires it -----------
void aether_ui_row_drag_reorder_impl(int row_handle, int index, void* on_drop_closure) {
    (void)index;
    UIView* v = (__bridge UIView*)aether_ui_get_widget(row_handle);
    if (!v) return;
    objc_setAssociatedObject(v, "aeui_rowdrop",
        [NSValue valueWithPointer:on_drop_closure], OBJC_ASSOCIATION_RETAIN_NONATOMIC);
}
int aether_ui_fire_row_drop(int row_handle, int src_index) {
    UIView* v = (__bridge UIView*)aether_ui_get_widget(row_handle);
    if (!v) return 0;
    NSValue* nv = objc_getAssociatedObject(v, "aeui_rowdrop");
    if (!nv) return 0;
    AeClosure* c = (AeClosure*)nv.pointerValue;
    if (!c || !c->fn) return 0;
    ((void(*)(void*, intptr_t))c->fn)(c->env, (intptr_t)src_index);
    return 1;
}

// --- reorderable(stack): a stack's children dragged among themselves ---------
// A UIDragInteraction and a UIDropInteraction on the STACK, not on each
// child (each_update rebuilds the children after every move, and the DSL
// assembles top-down, so the children are not there when the stack is
// armed). The interaction's own long-press-then-move lift starts the drag,
// so a tap still goes to the child; the item carries the child's index as a
// localObject, which only this process sees, and the drop is refused unless
// the drag began in this very stack. Positions are top-left based, as all
// of UIKit's are.
static int aeui_reorder_src_stack = 0;   // the stack a reorder drag began in
static int aeui_reorder_src_from = -1;   // ... and the child's index there

static int aeui_reorder_kids(UIStackView* s, UIView* __unsafe_unretained* out, int max) {
    UIView* slack = [s isKindOfClass:[AeuiStackView class]] ? ((AeuiStackView*)s).aeuiSlack : nil;
    int n = 0;
    for (UIView* c in s.arrangedSubviews) {
        if (c == slack || c.hidden) continue;
        if (n < max) out[n] = c;
        n++;
    }
    return n < max ? n : max;
}
static BOOL aeui_reorder_horiz(UIStackView* s) {
    return s.axis == UILayoutConstraintAxisHorizontal;
}
static int aeui_reorder_child_at(UIStackView* s, CGPoint p) {
    __unsafe_unretained UIView* kids[256];
    int n = aeui_reorder_kids(s, kids, 256);
    for (int i = 0; i < n; i++) if (CGRectContainsPoint(kids[i].frame, p)) return i;
    return -1;
}
// The gap rule: children whose midpoint along the axis lies before the point.
static int aeui_reorder_gap_at(UIStackView* s, CGPoint p) {
    __unsafe_unretained UIView* kids[256];
    int n = aeui_reorder_kids(s, kids, 256);
    BOOL horiz = aeui_reorder_horiz(s);
    CGFloat at = horiz ? p.x : p.y;
    int gap = 0;
    for (int i = 0; i < n; i++) {
        CGRect f = kids[i].frame;
        CGFloat mid = horiz ? CGRectGetMidX(f) : CGRectGetMidY(f);
        if (mid < at) gap++;
    }
    return gap;
}
static AeClosure* aeui_reorder_closure(UIView* v) {
    NSValue* nv = v ? objc_getAssociatedObject(v, "aeui_reorder") : nil;
    return nv ? (AeClosure*)nv.pointerValue : NULL;
}
// The bar at gap `gap` (-1: none): 3pt across the axis, the stack's depth,
// in the tint colour. A plain subview, not an arranged one.
static void aeui_reorder_show_gap(UIStackView* s, int gap) {
    UIView* bar = objc_getAssociatedObject(s, "aeui_reorder_bar");
    __unsafe_unretained UIView* kids[256];
    int n = aeui_reorder_kids(s, kids, 256);
    if (gap < 0 || n == 0) { if (bar) bar.hidden = YES; return; }
    if (gap > n) gap = n;
    BOOL horiz = aeui_reorder_horiz(s);
    CGFloat pos;
    if (gap == 0) {
        CGRect f = kids[0].frame;
        pos = horiz ? CGRectGetMinX(f) : CGRectGetMinY(f);
    } else if (gap == n) {
        CGRect f = kids[n - 1].frame;
        pos = horiz ? CGRectGetMaxX(f) : CGRectGetMaxY(f);
    } else {
        CGRect a = kids[gap - 1].frame, b = kids[gap].frame;
        pos = horiz ? (CGRectGetMaxX(a) + CGRectGetMinX(b)) / 2
                    : (CGRectGetMaxY(a) + CGRectGetMinY(b)) / 2;
    }
    if (!bar) {
        bar = [[UIView alloc] initWithFrame:CGRectZero];
        bar.translatesAutoresizingMaskIntoConstraints = YES;
        bar.userInteractionEnabled = NO;
        bar.backgroundColor = s.tintColor ?: [UIColor systemBlueColor];
        objc_setAssociatedObject(s, "aeui_reorder_bar", bar, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
    }
    if (bar.superview != s) [s addSubview:bar];
    CGRect b = s.bounds;
    bar.frame = horiz ? CGRectMake(pos - 1.5, CGRectGetMinY(b), 3, CGRectGetHeight(b))
                      : CGRectMake(CGRectGetMinX(b), pos - 1.5, CGRectGetWidth(b), 3);
    bar.hidden = NO;
    [s bringSubviewToFront:bar];
}

@interface AeuiReorderDelegate : NSObject <UIDragInteractionDelegate, UIDropInteractionDelegate>
@property (nonatomic, assign) int stackHandle;
@end
@implementation AeuiReorderDelegate
- (UIStackView*)stack {
    UIView* v = (__bridge UIView*)aether_ui_get_widget(self.stackHandle);
    return [v isKindOfClass:[UIStackView class]] ? (UIStackView*)v : nil;
}
// Drag side.
- (NSArray<UIDragItem*>*)dragInteraction:(UIDragInteraction*)interaction
                   itemsForBeginningSession:(id<UIDragSession>)session {
    (void)interaction;
    UIStackView* s = [self stack];
    if (!s || !aeui_reorder_closure(s)) return @[];
    int from = aeui_reorder_child_at(s, [session locationInView:s]);
    if (from < 0) return @[];   // a press in the spacing drags nothing
    aeui_reorder_src_stack = self.stackHandle;
    aeui_reorder_src_from = from;
    NSItemProvider* ip = [[NSItemProvider alloc]
        initWithObject:[NSString stringWithFormat:@"%d", from]];
    UIDragItem* item = [[UIDragItem alloc] initWithItemProvider:ip];
    item.localObject = @(from);
    return @[item];
}
- (UITargetedDragPreview*)dragInteraction:(UIDragInteraction*)interaction
                    previewForLiftingItem:(UIDragItem*)item
                                  session:(id<UIDragSession>)session {
    (void)interaction; (void)session;
    // The child lifts, not the whole stack the interaction sits on.
    UIStackView* s = [self stack];
    __unsafe_unretained UIView* kids[256];
    int n = s ? aeui_reorder_kids(s, kids, 256) : 0;
    int from = [item.localObject isKindOfClass:[NSNumber class]] ? [item.localObject intValue] : -1;
    if (from < 0 || from >= n) return nil;
    return [[UITargetedDragPreview alloc] initWithView:kids[from]];
}
- (void)dragInteraction:(UIDragInteraction*)interaction
                session:(id<UIDragSession>)session
    didEndWithOperation:(UIDropOperation)operation {
    (void)interaction; (void)session; (void)operation;
    UIStackView* s = [self stack];
    if (s) aeui_reorder_show_gap(s, -1);
    aeui_reorder_src_stack = 0;
    aeui_reorder_src_from = -1;
}
// Drop side.
- (BOOL)dropInteraction:(UIDropInteraction*)interaction canHandleSession:(id<UIDropSession>)session {
    (void)interaction;
    return session.localDragSession != nil && aeui_reorder_src_stack == self.stackHandle
        && aeui_reorder_closure([self stack]) != NULL;
}
- (UIDropProposal*)dropInteraction:(UIDropInteraction*)interaction
                  sessionDidUpdate:(id<UIDropSession>)session {
    (void)interaction;
    UIStackView* s = [self stack];
    if (!s || aeui_reorder_src_stack != self.stackHandle)
        return [[UIDropProposal alloc] initWithDropOperation:UIDropOperationCancel];
    aeui_reorder_show_gap(s, aeui_reorder_gap_at(s, [session locationInView:s]));
    return [[UIDropProposal alloc] initWithDropOperation:UIDropOperationMove];
}
- (void)dropInteraction:(UIDropInteraction*)interaction sessionDidExit:(id<UIDropSession>)session {
    (void)interaction; (void)session;
    UIStackView* s = [self stack];
    if (s) aeui_reorder_show_gap(s, -1);
}
- (void)dropInteraction:(UIDropInteraction*)interaction sessionDidEnd:(id<UIDropSession>)session {
    (void)interaction; (void)session;
    UIStackView* s = [self stack];
    if (s) aeui_reorder_show_gap(s, -1);
}
- (void)dropInteraction:(UIDropInteraction*)interaction performDrop:(id<UIDropSession>)session {
    (void)interaction;
    UIStackView* s = [self stack];
    if (!s || aeui_reorder_src_stack != self.stackHandle) return;
    int from = aeui_reorder_src_from;
    int gap = aeui_reorder_gap_at(s, [session locationInView:s]);
    aeui_reorder_show_gap(s, -1);
    aeui_reorder_src_stack = 0;
    aeui_reorder_src_from = -1;
    // The closure may rebuild the children: nothing touches them after it.
    aether_ui_stack_reorder_deliver(self.stackHandle, from, gap);
}
@end

void aether_ui_stack_reorderable_impl(int stack_handle, void* boxed_closure) {
    UIView* v = (__bridge UIView*)aether_ui_get_widget(stack_handle);
    if (![v isKindOfClass:[UIStackView class]] || !boxed_closure) return;
    BOOL armed = aeui_reorder_closure(v) != NULL;
    objc_setAssociatedObject(v, "aeui_reorder", [NSValue valueWithPointer:boxed_closure],
                             OBJC_ASSOCIATION_RETAIN_NONATOMIC);
    if (armed) return;   // closure replaced only
    AeuiReorderDelegate* d = [[AeuiReorderDelegate alloc] init];
    d.stackHandle = stack_handle;
    objc_setAssociatedObject(v, "aeui_reorder_delegate", d, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
    UIDragInteraction* drag = [[UIDragInteraction alloc] initWithDelegate:d];
    drag.enabled = YES;   // off by default on a phone; a tab row wants it there too
    [v addInteraction:drag];
    [v addInteraction:[[UIDropInteraction alloc] initWithDelegate:d]];
}

int aether_ui_widget_reorderable_impl(int handle) {
    UIView* v = (__bridge UIView*)aether_ui_get_widget(handle);
    return aeui_reorder_closure(v) ? 1 : 0;
}

int aether_ui_stack_reorder_deliver(int stack_handle, int from, int gap) {
    UIView* v = (__bridge UIView*)aether_ui_get_widget(stack_handle);
    if (![v isKindOfClass:[UIStackView class]]) return 0;
    AeClosure* c = aeui_reorder_closure(v);
    if (!c || !c->fn) return 0;
    __unsafe_unretained UIView* kids[256];
    int n = aeui_reorder_kids((UIStackView*)v, kids, 256);
    if (from < 0 || from >= n) return 1;
    if (gap < 0) gap = 0;
    if (gap > n) gap = n;
    void (^fire)(void) = ^{
        ((void(*)(void*, intptr_t, intptr_t, intptr_t))c->fn)(c->env, (intptr_t)from,
                                                              (intptr_t)gap, (intptr_t)n);
    };
    if ([NSThread isMainThread]) fire();
    else dispatch_sync(dispatch_get_main_queue(), fire);
    return 1;
}

// The driver's drag on a widget inside a reorderable stack: the press at
// (x, y) in the widget names the child; the release at (x + dx, y + dy),
// taken to the stack's coordinates, names the gap by the same rule a real
// drop uses. 1 if the widget sits in a reorderable stack.
int aether_ui_fire_reorder_drag(int handle, double x, double y, int dx, int dy) {
    UIView* w = (__bridge UIView*)aether_ui_get_widget(handle);
    if (!w) return 0;
    UIView* child = w;
    UIView* up = w.superview;
    while (up && !([up isKindOfClass:[UIStackView class]] && aeui_reorder_closure(up))) {
        child = up;
        up = up.superview;
    }
    if (!up) return 0;
    UIStackView* s = (UIStackView*)up;
    __unsafe_unretained UIView* kids[256];
    int n = aeui_reorder_kids(s, kids, 256);
    int from = -1;
    for (int i = 0; i < n; i++) if (kids[i] == child) from = i;
    if (from < 0) return 0;
    CGPoint p = [w convertPoint:CGPointMake(x + dx, y + dy) toView:s];
    aether_ui_stack_reorder_deliver(aether_ui_handle_for_widget((__bridge void*)s), from,
                                    aeui_reorder_gap_at(s, p));
    return 1;
}

// --- Draggable file / drag payload (stored; a live UIDragInteraction later) --
void aether_ui_widget_draggable_file_impl(int handle, const char* path) {
    UIView* v = (__bridge UIView*)aether_ui_get_widget(handle);
    if (v) objc_setAssociatedObject(v, "aeui_drag_file",
        path ? [NSString stringWithUTF8String:path] : nil,
        OBJC_ASSOCIATION_RETAIN_NONATOMIC);
}
const char* aether_ui_widget_drag_payload_impl(int handle) {
    UIView* v = (__bridge UIView*)aether_ui_get_widget(handle);
    if (!v) return "";
    NSString* p = objc_getAssociatedObject(v, "aeui_drag_file");
    return p ? p.UTF8String : "";
}

// --- Radio groups — a leader per member; turning one on turns the rest off ---
@interface AeuiRadioTarget : NSObject
@property (nonatomic, assign) int handle;
@end
@implementation AeuiRadioTarget
- (void)changed:(UISwitch*)sw {
    if (!sw.isOn) return;
    UIView* self_v = (__bridge UIView*)aether_ui_get_widget(self.handle);
    NSNumber* leader = objc_getAssociatedObject(self_v, "aeui_radio_leader");
    if (!leader) return;
    for (int i = 0; i < widget_count; i++) {
        UIView* w = widgets[i];
        if (w == self_v || ![w isKindOfClass:[UISwitch class]]) continue;
        NSNumber* wl = objc_getAssociatedObject(w, "aeui_radio_leader");
        if (wl && wl.intValue == leader.intValue) [(UISwitch*)w setOn:NO animated:YES];
    }
}
@end

void aether_ui_toggle_set_group(int handle, int group_with) {
    if (handle < 1 || handle > widget_count) return;
    if (group_with < 1 || group_with > widget_count) return;
    UIView* a = (__bridge UIView*)aether_ui_get_widget(handle);
    UIView* b = (__bridge UIView*)aether_ui_get_widget(group_with);
    if (![a isKindOfClass:[UISwitch class]]) return;
    NSNumber* existing = objc_getAssociatedObject(b, "aeui_radio_leader");
    int leader = existing ? existing.intValue : group_with;
    objc_setAssociatedObject(b, "aeui_radio_leader", @(leader), OBJC_ASSOCIATION_RETAIN_NONATOMIC);
    objc_setAssociatedObject(a, "aeui_radio_leader", @(leader), OBJC_ASSOCIATION_RETAIN_NONATOMIC);
    // Enforce exclusivity on this member (the leader gets its own target when it
    // is itself passed as `handle`).
    AeuiRadioTarget* t = [[AeuiRadioTarget alloc] init];
    t.handle = handle;
    [(UISwitch*)a addTarget:t action:@selector(changed:)
          forControlEvents:UIControlEventValueChanged];
    aeui_own_helper(a, t);
}

// --- Keyboard shortcuts — a combo→closure registry, driver-drivable ---------
// Registration is real; window_key_deliver (the driver path) matches a delivered
// key against it. Live hardware-keyboard delivery via UIKeyCommand on the
// responder chain is a later pass (iPad).
typedef struct { char* combo; AeClosure* closure; AeClosure* enabled; } AeuiShortcut;
static AeuiShortcut* shortcuts = NULL;
static int shortcut_count = 0, shortcut_cap = 0;
// Two-key chords (they were stored as one string no key could match).
typedef struct { char first[AEUI_COMBO_MAX]; char second[AEUI_COMBO_MAX]; AeClosure* closure; } AeuiChord;
static AeuiChord* chords = NULL;
static int chord_count = 0;
static char chord_pending[AEUI_COMBO_MAX] = "";   // the armed first key, "" for none
static CFTimeInterval chord_armed_at = 0;

// Combos are kept and matched in aether_ui_combo.h's one spelling.
void aether_ui_shortcut_when_impl(const char* combo, void* boxed_closure, void* enabled_closure) {
    char canonical[AEUI_COMBO_MAX];
    if (!boxed_closure || !aeui_combo_read("shortcut", combo, canonical, sizeof(canonical))) return;
    if (shortcut_count >= shortcut_cap) {
        shortcut_cap = shortcut_cap == 0 ? 16 : shortcut_cap * 2;
        shortcuts = realloc(shortcuts, sizeof(AeuiShortcut) * shortcut_cap);
    }
    shortcuts[shortcut_count].combo = strdup(canonical);
    shortcuts[shortcut_count].closure = (AeClosure*)boxed_closure;
    shortcuts[shortcut_count].enabled = (AeClosure*)enabled_closure;
    shortcut_count++;
}
void aether_ui_shortcut_impl(const char* combo, void* boxed_closure) {
    aether_ui_shortcut_when_impl(combo, boxed_closure, NULL);
}
void aether_ui_shortcut_chord_impl(const char* first_combo, const char* second_combo,
                                   void* boxed_closure) {
    char first[AEUI_COMBO_MAX], second[AEUI_COMBO_MAX];
    if (!boxed_closure || !aeui_combo_read("shortcut_chord", first_combo, first, sizeof(first))
        || !aeui_combo_read("shortcut_chord", second_combo, second, sizeof(second))) return;
    AeuiChord* more = realloc(chords, sizeof(AeuiChord) * (size_t)(chord_count + 1));
    if (!more) return;
    chords = more;
    AeuiChord* c = &chords[chord_count++];
    snprintf(c->first, sizeof(c->first), "%s", first);
    snprintf(c->second, sizeof(c->second), "%s", second);
    c->closure = (AeClosure*)boxed_closure;
}

// Is anything registered for `combo`, as a shortcut or half of a chord?
static int aeui_combo_bound(const char* combo) {
    for (int i = 0; i < shortcut_count; i++) if (strcmp(shortcuts[i].combo, combo) == 0) return 1;
    for (int i = 0; i < chord_count; i++)
        if (strcmp(chords[i].first, combo) == 0 || strcmp(chords[i].second, combo) == 0) return 1;
    return 0;
}

// Chords first, as on the other backends: a first key arms, the second, within
// 1.5 s, fires; any other lets go. Then the shortcuts.
static int aeui_shortcut_dispatch(const char* combo) {
    CFTimeInterval now = CACurrentMediaTime();
    char armed[AEUI_COMBO_MAX];
    snprintf(armed, sizeof(armed), "%s", now - chord_armed_at <= 1.5 ? chord_pending : "");
    chord_pending[0] = '\0';
    for (int i = 0; armed[0] && i < chord_count; i++) {
        if (strcmp(chords[i].first, armed) != 0 || strcmp(chords[i].second, combo) != 0) continue;
        AeClosure* c = chords[i].closure;
        if (c && c->fn) ((void(*)(void*))c->fn)(c->env);
        return 1;
    }
    for (int i = 0; i < chord_count; i++) {
        if (strcmp(chords[i].first, combo) != 0) continue;
        snprintf(chord_pending, sizeof(chord_pending), "%s", combo);
        chord_armed_at = now;
        return 1;
    }
    return aeui_try_fire_shortcut(combo);
}

// Fire a shortcut whose combo matches `combo` exactly, honouring its `enabled`
// guard. Returns 1 if one fired. Called by window_key_deliver.
static int aeui_try_fire_shortcut(const char* combo) {
    if (!combo) return 0;
    for (int i = 0; i < shortcut_count; i++) {
        if (strcmp(shortcuts[i].combo, combo) != 0) continue;
        AeClosure* en = shortcuts[i].enabled;
        if (en && en->fn && !((int(*)(void*))en->fn)(en->env)) continue;  // disabled
        AeClosure* c = shortcuts[i].closure;
        if (c && c->fn) { ((void(*)(void*))c->fn)(c->env); return 1; }
    }
    return 0;
}


// ===========================================================================
// Pass 6 wave 11 — undo/redo, on_layout, inline CSS, state styles; tray = N/A.
// ===========================================================================

// --- Undo / redo — the step machinery lives in the shared system-extras -----
int aether_ui_fire_undo(void) { return aether_ui_undo_step_impl(); }
int aether_ui_fire_redo(void) { return aether_ui_redo_step_impl(); }

// --- on_layout — cb(w,h) when the stack's allocation changes ---------------
// The signal is AeuiStackView's layoutSubviews (see the class, by
// make_stack). Stacks only, the contract on every backend: GTK4 returns
// the same way when it cannot give the widget its flex layout.
void aether_ui_on_layout_impl(int handle, void* boxed_closure) {
    UIView* v = (__bridge UIView*)aether_ui_get_widget(handle);
    if (!v || !boxed_closure) return;
    if (![v isKindOfClass:[AeuiStackView class]]) return;
    AeuiStackView* stack = (AeuiStackView*)v;
    AeuiLayoutHook* hk = [[AeuiLayoutHook alloc] init];
    hk.closure = (AeClosure*)boxed_closure;
    hk.lastW = 0; hk.lastH = 0;
    if (!stack.layoutHooks) stack.layoutHooks = [NSMutableArray array];
    [stack.layoutHooks addObject:hk];
    // Fire for the size the stack already has, as GTK queues a resize.
    [stack setNeedsLayout];
}

// --- Inline CSS — parse "prop: val; …" and drive the set_* setters ----------
static char* aeui_trim(char* s) {
    while (*s == ' ' || *s == '\t') s++;
    char* e = s + strlen(s);
    while (e > s && (e[-1] == ' ' || e[-1] == '\t' || e[-1] == '\n')) *--e = '\0';
    return s;
}
// #rgb / #rrggbb / a few names → 0..1 components. Returns 1 on success.
static int aeui_parse_css_color(const char* v, double* r, double* g, double* b) {
    if (!v) return 0;
    if (v[0] == '#') {
        unsigned int rr, gg, bb;
        if (strlen(v) == 7 && sscanf(v + 1, "%2x%2x%2x", &rr, &gg, &bb) == 3) {
            *r = rr/255.0; *g = gg/255.0; *b = bb/255.0; return 1;
        }
        if (strlen(v) == 4 && sscanf(v + 1, "%1x%1x%1x", &rr, &gg, &bb) == 3) {
            *r = rr/15.0; *g = gg/15.0; *b = bb/15.0; return 1;
        }
        return 0;
    }
    if (!strcmp(v, "white")) { *r=*g=*b=1.0; return 1; }
    if (!strcmp(v, "black")) { *r=*g=*b=0.0; return 1; }
    if (!strcmp(v, "red"))   { *r=1;*g=0;*b=0; return 1; }
    if (!strcmp(v, "green")) { *r=0;*g=0.5;*b=0; return 1; }
    if (!strcmp(v, "blue"))  { *r=0;*g=0;*b=1; return 1; }
    return 0;
}
static void aeui_apply_css_decl(int handle, const char* prop, const char* val) {
    double r, g, b;
    if ((!strcmp(prop, "background") || !strcmp(prop, "background-color"))
        && aeui_parse_css_color(val, &r, &g, &b)) {
        aether_ui_set_bg_color(handle, r, g, b, 1.0);
    } else if (!strcmp(prop, "color") && aeui_parse_css_color(val, &r, &g, &b)) {
        aether_ui_set_text_color(handle, r, g, b);
    } else if (!strcmp(prop, "opacity")) {
        aether_ui_set_opacity(handle, atof(val));
    } else if (!strcmp(prop, "border-radius") || !strcmp(prop, "corner-radius")) {
        aether_ui_set_corner_radius(handle, atof(val));
    } else if (!strcmp(prop, "font-size")) {
        aether_ui_set_font_size(handle, atof(val));
    } else if (!strcmp(prop, "font-weight")) {
        aether_ui_set_font_bold(handle, strstr(val, "bold") ? 1 : 0);
    } else if (!strcmp(prop, "font-family")) {
        aether_ui_set_font_family(handle, val);
    } else if (!strcmp(prop, "border")) {
        double w = atof(val);              // "2px #333" — width then colour
        const char* hash = strchr(val, '#');
        if (hash && aeui_parse_css_color(hash, &r, &g, &b))
            aether_ui_set_border(handle, w, r, g, b);
    }
}
void aether_ui_widget_apply_css_impl(int handle, const char* property_css) {
    if (!property_css) return;
    char* dup = strdup(property_css);
    char* save = NULL;
    for (char* decl = strtok_r(dup, ";", &save); decl; decl = strtok_r(NULL, ";", &save)) {
        char* colon = strchr(decl, ':');
        if (!colon) continue;
        *colon = '\0';
        aeui_apply_css_decl(handle, aeui_trim(decl), aeui_trim(colon + 1));
    }
    free(dup);
}

// --- State styles (hover / active background) -------------------------------
// state 0 = hover, 1 = active. Stored packed (matches AppKit), applied on iPad
// pointer hover; readback via state_style_impl.
@interface AeuiStateHoverTarget : NSObject
@property (nonatomic, assign) int handle;
@end
@implementation AeuiStateHoverTarget
- (void)hover:(UIHoverGestureRecognizer*)g {
    UIView* v = (__bridge UIView*)aether_ui_get_widget(self.handle);
    if (!v) return;
    if (g.state == UIGestureRecognizerStateBegan) {
        NSNumber* n = objc_getAssociatedObject(v, "aeui-hover-style");
        if (!n) return;
        if (!objc_getAssociatedObject(v, "aeui-hover-orig"))
            objc_setAssociatedObject(v, "aeui-hover-orig", v.backgroundColor ?: [NSNull null],
                                     OBJC_ASSOCIATION_RETAIN_NONATOMIC);
        int p = n.intValue;
        v.backgroundColor = [UIColor colorWithRed:((p>>16)&255)/255.0
                                            green:((p>>8)&255)/255.0
                                             blue:(p&255)/255.0 alpha:1.0];
    } else if (g.state == UIGestureRecognizerStateEnded ||
               g.state == UIGestureRecognizerStateCancelled) {
        id orig = objc_getAssociatedObject(v, "aeui-hover-orig");
        v.backgroundColor = (orig == [NSNull null]) ? nil : orig;
    }
}
@end
void aether_ui_set_state_style(int handle, int state,
                               double br, double bg_, double bb,
                               double fr, double fg_, double fb) {
    (void)fr; (void)fg_; (void)fb;   // per-state fg: a follow-up
    UIView* v = (__bridge UIView*)aether_ui_get_widget(handle);
    if (!v || br < 0.0) return;
    objc_setAssociatedObject(v, state == 1 ? "aeui-active-style" : "aeui-hover-style",
        @(0x1000000 | (((int)(br*255)&255)<<16) | (((int)(bg_*255)&255)<<8) | ((int)(bb*255)&255)),
        OBJC_ASSOCIATION_RETAIN_NONATOMIC);
    if (state == 0 && !objc_getAssociatedObject(v, "aeui-hover-mon")) {
        if (@available(iOS 13.0, *)) {
            AeuiStateHoverTarget* t = [[AeuiStateHoverTarget alloc] init];
            t.handle = handle;
            [v addGestureRecognizer:
                [[UIHoverGestureRecognizer alloc] initWithTarget:t action:@selector(hover:)]];
            objc_setAssociatedObject(v, "aeui-hover-mon", t, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
        }
    }
}
int aether_ui_state_style_impl(int handle, int state) {
    UIView* v = (__bridge UIView*)aether_ui_get_widget(handle);
    if (!v) return -1;
    NSNumber* n = objc_getAssociatedObject(v, state == 1 ? "aeui-active-style" : "aeui-hover-style");
    return n ? (n.intValue & 0xFFFFFF) : -1;
}

// ===========================================================================
// System tray — NOT AVAILABLE on iOS (there is no status-bar / menu-bar tray).
// Defined as documented no-ops so the ABI links; nothing to implement.
// ===========================================================================
int  aether_ui_tray_create_impl(const char* name, void* boxed_left_click) {
    (void)name; (void)boxed_left_click; return 0;
}
void aether_ui_tray_set_menu_impl(int tray_id, int menu_handle) { (void)tray_id; (void)menu_handle; }
void aether_ui_tray_set_tooltip_impl(int tray_id, const char* text) { (void)tray_id; (void)text; }
void aether_ui_tray_set_icon_template_impl(int tray_id, int is_template) { (void)tray_id; (void)is_template; }
void aether_ui_tray_set_icon_for_state_impl(int tray_id, int state_handle,
        const char* icon_clean, const char* icon_busy, const char* icon_alert) {
    (void)tray_id; (void)state_handle; (void)icon_clean; (void)icon_busy; (void)icon_alert;
}
void aether_ui_tray_seal_impl(int tray_id) { (void)tray_id; }


// ===========================================================================
// Pass 6 wave 12 — appearance (dark/light). Closures are fired through the
// shared aether_ui_appearance_invoke (system-extras); fire_appearance also
// forces the window's style for a real visible switch.
// ===========================================================================
static int g_seen_dark = -1;
void aether_ui_watch_appearance_impl(void) {
    static int watched = 0;
    if (watched) return;
    watched = 1;
    // The OS's changes arrive as the root view controller's traits
    // (aeui_traits_changed); what they are counted from is now.
    g_seen_dark = aether_ui_dark_mode_check();
}

// The root's traits changed, which our own choice does to them too, and a size
// class: only a flip of the device's is the app's to hear.
static void aeui_traits_changed(void) {
    int dark = aether_ui_dark_mode_check();
    if (g_seen_dark < 0 || dark == g_seen_dark) return;
    g_seen_dark = dark;
    aether_ui_appearance_os_changed();
}

// ui.set_appearance: a style on the window reaches everything in it and all it
// presents. A window that comes later asks for it (scene:willConnect…).
static void aeui_window_take_appearance(UIWindow* w) {
    if (@available(iOS 13.0, *)) {
        int mode = aether_ui_appearance_override_get();   // the app's, or the driver's
        w.overrideUserInterfaceStyle = mode < 0 ? UIUserInterfaceStyleUnspecified
            : mode ? UIUserInterfaceStyleDark : UIUserInterfaceStyleLight;
    }
}
void aether_ui_appearance_apply_impl(int mode) {
    (void)mode;   // the choice, which is already set
    if (@available(iOS 13.0, *)) {
        for (UIScene* sc in UIApplication.sharedApplication.connectedScenes) {
            if (![sc isKindOfClass:[UIWindowScene class]]) continue;
            for (UIWindow* w in ((UIWindowScene*)sc).windows) aeui_window_take_appearance(w);
        }
    }
    if (g_seen_dark >= 0) g_seen_dark = aether_ui_dark_mode_check();
}

int aether_ui_fire_appearance(int dark) {
    aether_ui_appearance_override_set(dark ? 1 : 0);
    if (g_seen_dark >= 0) g_seen_dark = dark ? 1 : 0;   // told below, not by the traits as well
    UIWindow* w = aeui_key_window();
    if (w) {
        if (@available(iOS 13.0, *))
            w.overrideUserInterfaceStyle = dark ? UIUserInterfaceStyleDark
                                                : UIUserInterfaceStyleLight;
    }
    aether_ui_appearance_invoke(dark ? 1 : 0);
    return 1;
}

// --- Retiring widgets -------------------------------------------------------
// removeFromSuperview takes a view out of the tree; the registry is ours,
// and until this a retired view stayed in it: alive for the life of the
// process (the registry's array is strong), listed by the driver with its
// stale text and parent -- the simulator leg's first spec run found the
// rows of a rebuild that was gone and clicked those -- and its closure
// boxes never given back. A rebuild clears and repopulates, so all three
// grew with every rebuild. This is what AppKit's unregister_view_tree and
// win32's mark_subtree_dead do for theirs.
extern void aether_closure_env_free(void* env);

// A box is released on the next turn of the main queue, not here: the
// closure retiring its own widget (a row's click handler that calls
// listbox_update) is on the stack when this runs, and freeing its env under
// it is the use-after-free win32 met (#145) and answered with a graveyard
// drained by its run loop. The main queue is that graveyard here.
static void aeui_release_boxed_later(AeClosure* boxed) {
    if (!boxed) return;
    dispatch_async(dispatch_get_main_queue(), ^{
        aether_closure_env_free(boxed->env);
        free(boxed);
    });
}

static void aeui_unregister_view_tree(UIView* v) {
    if (!v) return;
    for (UIView* c in [v.subviews copy]) aeui_unregister_view_tree(c);
    int h = aether_ui_handle_for_widget((__bridge void*)v);
    if (h < 1) return;
    if ([v isKindOfClass:[AetherCanvasView class]]) canvas_gone(((AetherCanvasView*)v).canvasId);
    aether_ui_richtext_forget(h); aether_ui_pinch_forget(h);
    widgets[h - 1] = nil;
    widget_types[h - 1] = AUI_UNKNOWN;
    free(widget_classes[h - 1]);
    widget_classes[h - 1] = NULL;
    // The boxes its helpers hold (tap targets, a control's target, a
    // field's, a text view's delegate), and the by-handle aliases of the
    // click and double-click ones, so nothing dangles.
    NSMutableArray* held = objc_getAssociatedObject(v, "aeui_helpers");
    for (id helper in held) {
        if (![helper conformsToProtocol:@protocol(AeuiClosureHolder)]) continue;
        id<AeuiClosureHolder> hc = helper;
        aeui_release_boxed_later(hc.closure);
        hc.closure = NULL;
    }
    objc_setAssociatedObject(v, &kClickClosure, nil, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
    objc_setAssociatedObject(v, &kDblClosure, nil, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
    if ([v isKindOfClass:[AeuiStackView class]]) {
        for (AeuiLayoutHook* hk in ((AeuiStackView*)v).layoutHooks) {
            aeui_release_boxed_later(hk.closure);
            hk.closure = NULL;
        }
    }
    if ([v conformsToProtocol:@protocol(AeuiClosureHolder)]) {   // the picker
        id<AeuiClosureHolder> hc = (id<AeuiClosureHolder>)v;
        aeui_release_boxed_later(hc.closure);
        hc.closure = NULL;
    }
    AeuiCtxMenuDelegate* d = objc_getAssociatedObject(v, &kCtxDelegate);
    if (d) {
        for (NSDictionary* it in d.items)
            aeui_release_boxed_later((AeClosure*)[it[@"c"] pointerValue]);
        [d.items removeAllObjects];
    }
}

// --- AetherUIDriver — UIKit adapter ------------------------------------------
// The shared HTTP server (aether_ui_test_server.c) does the parsing, routing
// and JSON; this table tells it how to read and drive UIKit widgets, as the
// AppKit and Win32 tables do for theirs. Route parity is structural: a route
// added to the shared server lands here at once.
//
// Threading: UIKit, like GTK and unlike AppKit, does not tolerate reads of
// the view tree from another thread (the accessibility and layout paths
// walk NSArrays the main thread is mutating, and an out-of-range index in
// -[__NSArrayM objectAtIndex:] on the HTTP thread was the first thing the
// simulator leg found). So run_on_ui_thread is supplied and the server
// services every request on the main queue, one hop per request; the
// mutations go through dispatch_action, which hops the same way.
//
// What iOS cannot do answers honestly rather than pretending: a window has
// no size to set (WIN_RESIZE), there is no menu bar or tray (MENU_ACTIVATE,
// TRAY_ACTIVATE) -- ctx->result = 3 and the route says 404.

static int hook_widget_count(void) { return widget_count; }

static const char* hook_widget_type(int handle) {
    if (handle < 1 || handle > widget_count) return "null";
    // A retired slot must read as null, not as its stale type.
    if (!aether_ui_get_widget(handle)) return "null";
    return aeui_kind_name(get_widget_type(handle));
}

static void hook_widget_text_into(int handle, char* buf, int bufsize) {
    buf[0] = '\0';
    UIView* v = (__bridge UIView*)aether_ui_get_widget(handle);
    if (!v) return;
    NSString* s = nil;
    if ([v isKindOfClass:[UILabel class]]) {
        s = [(UILabel*)v text];
    } else if ([v isKindOfClass:[UIButton class]]) {
        // A caption the display replaced (a disclosure's chevron) is still
        // the widget's text here. Otherwise: a picker is a UIButton whose
        // title tracks its selection, so this reports the chosen item, as
        // the other backends do.
        s = (NSString*)objc_getAssociatedObject(v, &kTextOverride);
        if (!s) s = [(UIButton*)v currentTitle];
    } else if ([v isKindOfClass:[UITextField class]]) {
        s = [(UITextField*)v text];
    } else if ([v isKindOfClass:[UITextView class]]) {
        s = [(UITextView*)v text];
    }
    if (s) snprintf(buf, bufsize, "%s", [s UTF8String]);
}

static int hook_widget_visible(int handle) {
    UIView* v = (__bridge UIView*)aether_ui_get_widget(handle);
    if (!v) return 0;
    // The widget's OWN flag, not "is it on screen": parity with GTK's
    // gtk_widget_get_visible and the win32 WS_VISIBLE read. Headless never
    // maps a window, and an ancestry test would zero the whole app.
    return v.hidden ? 0 : 1;
}

static int hook_widget_parent(int handle) {
    UIView* v = (__bridge UIView*)aether_ui_get_widget(handle);
    if (!v) return 0;
    // The nearest REGISTERED ancestor: a scroll view or a stack may
    // interpose views of UIKit's own, and a raw superview would report an
    // orphan for anything inside one.
    for (UIView* p = v.superview; p; p = p.superview) {
        int h = aether_ui_handle_for_widget((__bridge void*)p);
        if (h > 0) return h;
    }
    return 0;
}

static int hook_toggle_active(int handle) { return aether_ui_toggle_get_active(handle); }
static double hook_slider_value(int handle) { return aether_ui_slider_get_value(handle); }

static double hook_progressbar_fraction(int handle) {
    UIView* v = (__bridge UIView*)aether_ui_get_widget(handle);
    if (!v || ![v isKindOfClass:[UIProgressView class]]) return 0.0;
    return (double)[(UIProgressView*)v progress];
}

static int hook_widget_enabled(int handle) {
    UIView* v = (__bridge UIView*)aether_ui_get_widget(handle);
    if (!v) return 0;
    // Non-controls (stacks, labels) have no enabled state: report them
    // enabled, as GTK's get_sensitive does for a plain box.
    if (![v isKindOfClass:[UIControl class]]) return 1;
    return [(UIControl*)v isEnabled] ? 1 : 0;
}

// The view geometry is reported against: the window's root view when there
// is a window, the app body's root widget headless. UIKit's y already grows
// downward, so this is the same frame GTK and Win32 report.
static UIView* aeui_driver_reference_view(void) {
    UIWindow* w = aeui_key_window();
    if (w) return w.rootViewController ? w.rootViewController.view : (UIView*)w;
    return (__bridge UIView*)aether_ui_get_widget(g_root_handle);
}

static int hook_widget_rect(int handle, int* x, int* y, int* w, int* hgt) {
    UIView* v = (__bridge UIView*)aether_ui_get_widget(handle);
    if (!v) return -1;
    UIView* ref = aeui_driver_reference_view();
    if (!ref) return -1;
    CGRect r = v.superview ? [v.superview convertRect:v.frame toView:ref]
                           : [v convertRect:v.bounds toView:ref];
    // Sizes from the rounded edges, so a row of flexible children reported
    // here still tiles its parent (the AppKit adapter's #101 lesson).
    int x0 = (int)lround(r.origin.x), y0 = (int)lround(r.origin.y);
    *x = x0; *y = y0;
    *w = (int)lround(r.origin.x + r.size.width) - x0;
    *hgt = (int)lround(r.origin.y + r.size.height) - y0;
    return 0;
}

// The window's key handlers come before a field here: on_key serves.
int aether_ui_textfield_on_key_impl(int handle, void* boxed_closure) {
    (void)handle; (void)boxed_closure;
    return 0;
}

double aether_ui_pixel_scale_impl(int handle) {
    UIView* v = (__bridge UIView*)aether_ui_get_widget(handle);
    CGFloat s = v.traitCollection.displayScale;
    if (s <= 0) s = [UIScreen mainScreen].scale;
    return s > 0 ? s : 1.0;
}

int aether_ui_widget_rect_impl(int handle, int part) {
    UIView* v = (__bridge UIView*)aether_ui_get_widget(handle);
    if (!v || part < 0 || part > 7) return 0;
    int r[4] = { 0, 0, 0, 0 };
    if (hook_widget_rect(handle, &r[0], &r[1], &r[2], &r[3]) != 0) return 0;
    if (part > 3) {
        UIView* ref = aeui_driver_reference_view();
        CGRect c = CGRectIntersection(CGRectMake(r[0], r[1], r[2], r[3]), ref.bounds);
        if (v.hidden || !v.window) return 0;
        for (UIView* a = v.superview; a; a = a.superview) {
            if (a.hidden) return 0;
            if (a.clipsToBounds) c = CGRectIntersection(c, [a convertRect:a.bounds toView:ref]);
        }
        if (CGRectIsNull(c) || CGRectIsEmpty(c)) return 0;
        r[0] = (int)lround(CGRectGetMinX(c));
        r[1] = (int)lround(CGRectGetMinY(c));
        r[2] = (int)lround(CGRectGetMaxX(c)) - r[0];
        r[3] = (int)lround(CGRectGetMaxY(c)) - r[1];
    }
    return r[part & 3];
}

static void hook_widget_classes_into(int handle, char* buf, int bufsize) {
    buf[0] = '\0';
    if (handle < 1 || handle > widget_count) return;
    const char* c = widget_classes[handle - 1];
    if (c) snprintf(buf, bufsize, "%s", c);
}

static void hook_widget_a11y(int handle, char* role, int rolesz,
                             char* name, int namesz, char* desc, int descsz) {
    aether_ui_a11y_get_impl(handle, role, rolesz, name, namesz, desc, descsz);
}

static int hook_focused_widget(void) { return aether_ui_focused_widget(); }

static int hook_widget_children(int handle, int* out, int max) {
    UIView* v = (__bridge UIView*)aether_ui_get_widget(handle);
    if (!v) return -1;
    NSArray* subs = [v isKindOfClass:[UIStackView class]]
        ? [(UIStackView*)v arrangedSubviews] : [v subviews];
    int n = 0;
    for (UIView* c in subs) {
        int ch = aether_ui_handle_for_widget((__bridge void*)c);
        if (ch <= 0) continue;
        if (out) { if (n >= max) break; out[n] = ch; }
        n++;
    }
    return n;
}

// Tab order. On iOS the keyboard focus is the first responder, which a text
// field, a text view or a view given ui.set_focusable can be (a button
// cannot). The chain is those views in the order the view tree lists them (a
// depth-first walk, a stack's arranged views in their order), skipping a
// view that is hidden, disabled or inside a hidden one: what a hardware
// keyboard's Tab walks, and the same order GTK's focus chain and AppKit's
// give.
static void aeui_focus_chain(UIView* v, NSMutableArray<NSNumber*>* out) {
    if (v.hidden || v.alpha < 0.01) return;
    int h = aether_ui_handle_for_widget((__bridge void*)v);
    if (h > 0 && v.userInteractionEnabled && [v canBecomeFirstResponder]) {
        BOOL enabled = YES;
        if ([v isKindOfClass:[UIControl class]]) enabled = ((UIControl*)v).enabled;
        if (enabled) [out addObject:@(h)];
    }
    NSArray<UIView*>* subs = [v isKindOfClass:[UIStackView class]]
        ? [(UIStackView*)v arrangedSubviews] : [v subviews];
    for (UIView* c in subs) aeui_focus_chain(c, out);
}

static int aeui_focus_move(int backward) {
    UIView* root = aeui_driver_reference_view();
    if (!root) return 0;
    NSMutableArray<NSNumber*>* chain = [NSMutableArray array];
    aeui_focus_chain(root, chain);
    NSInteger n = (NSInteger)[chain count];
    if (n == 0) return 0;
    int cur = aether_ui_focused_widget();
    NSInteger at = -1;
    for (NSInteger i = 0; i < n; i++) if ([chain[i] intValue] == cur) { at = i; break; }
    NSInteger next;
    if (at < 0) next = backward ? n - 1 : 0;
    else next = backward ? (at + n - 1) % n : (at + 1) % n;
    aether_ui_focus_impl([chain[next] intValue]);
    return aether_ui_focused_widget() == [chain[next] intValue] ? 1 : 0;
}

static int hook_widget_hovered(int handle) {
    UIView* v = (__bridge UIView*)aether_ui_get_widget(handle);
    return v && objc_getAssociatedObject(v, "aeui-hovered") ? 1 : 0;
}

static int hook_widget_pressed(int handle) {
    UIView* v = (__bridge UIView*)aether_ui_get_widget(handle);
    return v && objc_getAssociatedObject(v, "aeui-pressed") ? 1 : 0;
}

// The window as the user sees it, rendered through the view hierarchy the
// way a screenshot is. Headless there is no window, and the route says so.
static int hook_screenshot_png(unsigned char** out_data, size_t* out_len) {
    UIWindow* w = aeui_key_window();
    if (!w) return 1;
    CGRect b = w.bounds;
    if (b.size.width < 1 || b.size.height < 1) return 1;
    UIGraphicsImageRenderer* r = [[UIGraphicsImageRenderer alloc] initWithBounds:b];
    UIImage* img = [r imageWithActions:^(UIGraphicsImageRendererContext* ctx) {
        (void)ctx;
        [w drawViewHierarchyInRect:b afterScreenUpdates:YES];
    }];
    NSData* png = img ? UIImagePNGRepresentation(img) : nil;
    if (!png || png.length == 0) return 1;
    unsigned char* copy = (unsigned char*)malloc(png.length);
    if (!copy) return 1;
    memcpy(copy, png.bytes, png.length);
    *out_data = copy;
    *out_len = png.length;
    return 0;
}
int aether_ui_window_png_impl(unsigned char** out_data, size_t* out_len) {
    return hook_screenshot_png(out_data, out_len);
}

static int hook_canvas_debug(int canvas_id, int* area, int* commands,
                             int* w, int* h) {
    CanvasState* cs = get_canvas_state(canvas_id);
    if (!cs) return 1;
    if (area) *area = cs->last_paint_area;
    if (commands) *commands = cs->count;   // immediate-mode: current buffer size
    if (w) *w = cs->created_w;
    if (h) *h = cs->created_h;
    return 0;
}

static int hook_canvas_paint_counters(int canvas_id, int* full_paints,
                                      int* clip_paints, int* last_clip_area) {
    CanvasState* cs = get_canvas_state(canvas_id);
    if (!cs) return 1;
    if (full_paints) *full_paints = cs->paint_full_count;
    if (clip_paints) *clip_paints = cs->paint_clip_count_total;
    if (last_clip_area) *last_clip_area = cs->last_clip_area;
    return 0;
}

// Every hover flag cleared and the resting colour restored, so a pointer
// that left everything leaves nothing wearing its hover colour.
static void aeui_driver_clear_hover(void) {
    for (int i = 1; i <= widget_count; i++) {
        UIView* pv = (__bridge UIView*)aether_ui_get_widget(i);
        if (!pv || !objc_getAssociatedObject(pv, "aeui-hovered")) continue;
        objc_setAssociatedObject(pv, "aeui-hovered", nil, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
        id orig = objc_getAssociatedObject(pv, "aeui-hover-orig");
        if (orig) pv.backgroundColor = (orig == [NSNull null]) ? nil : orig;
    }
}

// A state colour (hover or active) put on the view the way the pointer
// recognizer does it: the resting colour is kept once, under
// "aeui-hover-orig", and comes back when the state ends.
static void aeui_driver_apply_state_colour(UIView* v, const char* style_key) {
    NSNumber* n = objc_getAssociatedObject(v, style_key);
    if (!n) return;
    if (!objc_getAssociatedObject(v, "aeui-hover-orig"))
        objc_setAssociatedObject(v, "aeui-hover-orig", v.backgroundColor ?: [NSNull null],
                                 OBJC_ASSOCIATION_RETAIN_NONATOMIC);
    int p = n.intValue;
    v.backgroundColor = [UIColor colorWithRed:((p >> 16) & 255) / 255.0
                                        green:((p >> 8) & 255) / 255.0
                                         blue:(p & 255) / 255.0 alpha:1.0];
}

// Mutation, on the main queue.
static void driver_perform(AetherDriverActionCtx* ctx) {
    // Actions with no widget subject first.
    switch (ctx->action) {
        case AETHER_DRV_SET_STATE: {
            switch (aether_ui_state_type(ctx->handle)) {
                case 1: aether_ui_state_set_i(ctx->handle, atoi(ctx->sval)); break;
                case 2: aether_ui_state_set_b(ctx->handle,
                            (strcmp(ctx->sval, "true") == 0 || atoi(ctx->sval) != 0)); break;
                case 3: aether_ui_state_set_s(ctx->handle, ctx->sval); break;
                default: aether_ui_state_set(ctx->handle, ctx->dval);
            }
            ctx->result = 0;
            return;
        }
        case AETHER_DRV_FOCUS_MOVE:
            ctx->retval = aeui_focus_move(ctx->ival ? 1 : 0);
            ctx->ival2 = aether_ui_focused_widget();
            ctx->result = 0;
            return;
        case AETHER_DRV_WIN_RESIZE: {
            // An iOS window is the screen (or the scene the system sizes);
            // nothing here can set it. A fine request the platform rules
            // out: 409, with the size the window has, so a spec carries on
            // at that size rather than at one it only asked for.
            UIWindow* w = aeui_key_window();
            if (!w) { ctx->result = 3; return; }
            ctx->ival = (int)lround(w.bounds.size.width);
            ctx->ival2 = (int)lround(w.bounds.size.height);
            ctx->result = 4;
            return;
        }
        case AETHER_DRV_WIN_KEY: {
            // A menu item's accelerator runs its item first (once: its key
            // is also in the shortcut table for a hardware keyboard).
            if (aether_ui_accel_fire(ctx->sval)) { ctx->retval = 1; ctx->result = 0; return; }
            char key[40], why[96];
            int mods;
            if (!aeui_combo_parse(ctx->sval, &mods, key, sizeof(key), why, sizeof(why))) {
                ctx->retval = 0;   // no keyboard has it
                ctx->result = 0;
                return;
            }
            // ?real=1 with a textarea focused: to it, as a press would go
            // (see aeui_textarea_real_key for how near that is on iOS).
            if (aether_ui_driver_real_events_now) {
                int used = aeui_textarea_real_key(key, mods);
                if (used >= 0) { ctx->retval = used; ctx->result = 0; return; }
            }
            aether_ui_key_claim_take();
            ctx->retval = aether_ui_window_key_deliver(key, mods);
            // Then on to a focused canvas, the keys it walks with, unclaimed.
            if (!aether_ui_key_claim_take() && mods == 0 && aeui_is_walk_key(key)) {
                int fh = aether_ui_focused_widget();
                for (int i = 0; fh > 0 && i < canvas_state_count; i++) {
                    CanvasState* cs = &canvas_states[i];
                    if (cs->widget_handle != fh || !cs->on_key || !cs->on_key->fn) continue;
                    ((void(*)(void*, const char*))cs->on_key->fn)(cs->on_key->env, key);
                    ctx->retval = 1;
                    break;
                }
            }
            ctx->result = 0;
            return;
        }
        case AETHER_DRV_SHUTDOWN:
            // iOS has no programmatic quit for an app the user runs, and the
            // ABI's app_quit is a documented no-op for that reason. The
            // driver is the test harness, and its shutdown is the end of a
            // test run: the process exits, and the port with it.
            fflush(stdout);
            fflush(stderr);
            exit(0);
        case AETHER_DRV_PICK: {
            // A real hit-test at window coordinates: the proof that a modal
            // scrim blocks input by z-order rather than by an honour system.
            ctx->retval = 0;
            int want_scrim = 0;
            UIView* ref = aeui_driver_reference_view();
            if (ref) {
                UIView* hit = [ref hitTest:CGPointMake(ctx->ival, ctx->ival2) withEvent:nil];
                for (UIView* v = hit; v; v = v.superview) {
                    int h = aether_ui_handle_for_widget((__bridge void*)v);
                    if (h > 0) {
                        if (objc_getAssociatedObject(v, "aeui-scrim")) want_scrim = 1;
                        else ctx->retval = h;
                        break;
                    }
                }
            }
            ctx->ival2 = want_scrim;   // out-param: on_scrim
            ctx->result = 0;
            return;
        }
        case AETHER_DRV_SPLIT_POS:
            if (ctx->ival >= 0) aether_ui_split_set_position_impl(ctx->handle, ctx->ival);
            ctx->retval = aether_ui_split_position_impl(ctx->handle);
            ctx->result = 0;
            return;
        case AETHER_DRV_TAB_SELECT:
            aether_ui_tabs_select(ctx->handle, ctx->ival);
            ctx->retval = aether_ui_tabs_selected(ctx->handle);
            ctx->result = 0;
            return;
        case AETHER_DRV_CTX_MENU: {
            UIView* v = (__bridge UIView*)aether_ui_get_widget(ctx->handle);
            AeuiCtxMenuDelegate* d = v ? objc_getAssociatedObject(v, &kCtxDelegate) : nil;
            ctx->retval = (d && d.items.count > 0) ? 1 : 0;
            ctx->result = 0;
            return;
        }
        case AETHER_DRV_CTX_ACTIVATE: {
            UIView* v = (__bridge UIView*)aether_ui_get_widget(ctx->handle);
            AeuiCtxMenuDelegate* d = v ? objc_getAssociatedObject(v, &kCtxDelegate) : nil;
            ctx->retval = 0;
            if (d && ctx->ival >= 0 && ctx->ival < (int)d.items.count) {
                AeClosure* c = (AeClosure*)[d.items[(NSUInteger)ctx->ival][@"c"] pointerValue];
                if (c && c->fn) { ((void(*)(void*))c->fn)(c->env); ctx->retval = 1; }
            }
            ctx->result = 0;
            return;
        }
        case AETHER_DRV_MENU_ACTIVATE:
            // A popup's item (a context menu, an action sheet's): by label
            // through the side-store menu_add_item records into, on this
            // thread. 0 ran, 4 disabled (no closure), 3 no such item.
            ctx->retval = aether_ui_menu_item_invoke(ctx->handle, ctx->sval);
            ctx->result = 0;
            return;
        case AETHER_DRV_MENU_NATIVE_ACTIVATE:
            // No menu bar on iOS: a fine request the platform rules out (409).
            ctx->result = 4;
            return;
        case AETHER_DRV_TRAY_ACTIVATE:
            // No tray on iOS; the registry this would reach is the
            // desktop's, so there is no such item here (404).
            ctx->result = 3;
            return;
        case AETHER_DRV_CANVAS_RIGHT_PRESS:
        case AETHER_DRV_CANVAS_RIGHT_RELEASE:
        case AETHER_DRV_CANVAS_DELTA: {
            // No UITouch or UIEvent can be made: the closures the view's
            // touches, hover and GCMouse fire, called with the point or delta.
            CanvasState* cs = get_canvas_state(ctx->handle);
            AeClosure* c = !cs ? NULL
                : ctx->action == AETHER_DRV_CANVAS_RIGHT_PRESS ? cs->on_right_press
                : ctx->action == AETHER_DRV_CANVAS_RIGHT_RELEASE ? cs->on_right_release
                : cs->on_pointer_delta;
            if (!c || !c->fn) { ctx->result = 3; return; }
            ((void(*)(void*, double, double))c->fn)(c->env, ctx->dval, ctx->dval2);
            ctx->result = 0;
            return;
        }
        case AETHER_DRV_CANVAS_CLICK:
        case AETHER_DRV_CANVAS_RIGHT_CLICK:
        case AETHER_DRV_CANVAS_DOUBLE_CLICK:
        case AETHER_DRV_CANVAS_MOVE:
        case AETHER_DRV_CANVAS_RELEASE:
        case AETHER_DRV_CANVAS_KEY:
        case AETHER_DRV_CANVAS_KEYUP:
        case AETHER_DRV_CANVAS_TEXT:
        case AETHER_DRV_CANVAS_SCROLL: {
            CanvasState* cs = get_canvas_state(ctx->handle);
            AeClosure* c = NULL;
            if (cs && ctx->action == AETHER_DRV_CANVAS_TEXT && aether_ui_driver_real_events_now) {
                // ?real=1: through the view's UIKeyInput insertText:, where
                // the text system delivers it (a UIPress cannot be made).
                AetherCanvasView* tv = (__bridge AetherCanvasView*)aether_ui_get_widget(cs->widget_handle);
                if (!tv || ![tv conformsToProtocol:@protocol(UIKeyInput)]) { ctx->result = 3; return; }
                [tv insertText:[NSString stringWithUTF8String:ctx->sval]];
                ctx->result = 0;
                return;
            }
            if (cs) {
                c = (ctx->action == AETHER_DRV_CANVAS_SCROLL)  ? cs->on_scroll
                  : (ctx->action == AETHER_DRV_CANVAS_CLICK)   ? cs->on_click
                  : (ctx->action == AETHER_DRV_CANVAS_RIGHT_CLICK)  ? cs->on_right_click
                  : (ctx->action == AETHER_DRV_CANVAS_DOUBLE_CLICK) ? cs->on_double_click
                  : (ctx->action == AETHER_DRV_CANVAS_MOVE)    ? cs->on_move
                  : (ctx->action == AETHER_DRV_CANVAS_RELEASE) ? cs->on_release
                  : (ctx->action == AETHER_DRV_CANVAS_KEYUP)   ? cs->on_key_release
                  : (ctx->action == AETHER_DRV_CANVAS_TEXT)    ? cs->on_text
                                                               : cs->on_key;
            }
            if (!c || !c->fn) { ctx->result = 3; return; }  // 404: unwired, not missed
            if (ctx->action == AETHER_DRV_CANVAS_KEY
                || ctx->action == AETHER_DRV_CANVAS_KEYUP
                || ctx->action == AETHER_DRV_CANVAS_TEXT) {
                ((void(*)(void*, const char*))c->fn)(c->env, ctx->sval);
            } else {
                ((void(*)(void*, double, double))c->fn)(c->env, ctx->dval, ctx->dval2);
            }
            ctx->result = 0;
            return;
        }
        default: break;
    }

    UIView* v = (__bridge UIView*)aether_ui_get_widget(ctx->handle);
    if (!v) {
        // hover(0) = "the pointer is over NOTHING": clear every hover.
        if (ctx->action == AETHER_DRV_HOVER && ctx->handle == 0) {
            aeui_driver_clear_hover();
            aether_ui_driver_hover_to(0);
            ctx->retval = 1; ctx->result = 0; return;
        }
        ctx->result = 3; return;
    }
    if (ctx->action == AETHER_DRV_FOCUS) {
        aether_ui_focus_impl(ctx->handle);
        ctx->result = 0;
        return;
    }
    if (ctx->handle == aether_ui_test_server_banner_handle()) { ctx->result = 2; return; }
    if (aether_ui_test_server_is_sealed(ctx->handle)) { ctx->result = 1; return; }

    switch (ctx->action) {
        case AETHER_DRV_HOVER:
            // The flag the readback reports and the colour the pointer
            // recognizer would have put on: what a hover looks like here.
            aeui_driver_clear_hover();
            objc_setAssociatedObject(v, "aeui-hovered", @(1), OBJC_ASSOCIATION_RETAIN_NONATOMIC);
            aeui_driver_apply_state_colour(v, "aeui-hover-style");
            aether_ui_driver_hover_to(ctx->handle);
            ctx->retval = 1;
            break;
        case AETHER_DRV_PRESS:
            objc_setAssociatedObject(v, "aeui-pressed", @(1), OBJC_ASSOCIATION_RETAIN_NONATOMIC);
            aeui_driver_apply_state_colour(v, "aeui-active-style");
            ctx->retval = 1;
            break;
        case AETHER_DRV_RELEASE: {
            objc_setAssociatedObject(v, "aeui-pressed", nil, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
            // Back to the hover colour if the pointer is still over it,
            // else to rest.
            id orig = objc_getAssociatedObject(v, "aeui-hover-orig");
            if (orig) v.backgroundColor = (orig == [NSNull null]) ? nil : orig;
            if (objc_getAssociatedObject(v, "aeui-hovered"))
                aeui_driver_apply_state_colour(v, "aeui-hover-style");
            ctx->retval = 1;
            break;
        }
        case AETHER_DRV_CLICK:
            if ([v isKindOfClass:[UIControl class]] && ![v isKindOfClass:[UITextField class]]) {
                // The control's own action, as a tap would send it: a
                // button's target, a switch's, a segmented control's.
                UIControl* c = (UIControl*)v;
                if ([v isKindOfClass:[UISwitch class]]) {
                    [(UISwitch*)v setOn:![(UISwitch*)v isOn] animated:NO];
                    [c sendActionsForControlEvents:UIControlEventValueChanged];
                } else {
                    [c sendActionsForControlEvents:UIControlEventTouchUpInside];
                }
            } else {
                // Any widget carrying an on_click closure: listbox rows are
                // plain containers, and a tap on one must still fire.
                NSValue* nv = objc_getAssociatedObject(v, &kClickClosure);
                AeClosure* c = nv ? (AeClosure*)nv.pointerValue : NULL;
                if (c && c->fn) ((void(*)(void*))c->fn)(c->env);
            }
            break;
        case AETHER_DRV_SET_TEXT:
            if ([v isKindOfClass:[UITextField class]]) {
                // Through the toolkit setter, so a two-way bind_value field
                // mirrors driver input into its state, then the editing
                // event a keystroke would have sent, so on_change fires:
                // setting .text sends no event of its own.
                aether_ui_textfield_set_text(ctx->handle, ctx->sval);
                [(UITextField*)v sendActionsForControlEvents:UIControlEventEditingChanged];
            } else if ([v isKindOfClass:[UITextView class]]) {
                aether_ui_textarea_set_text(ctx->handle, ctx->sval);
                // Programmatic text sets do not call the delegate either.
                id d = [(UITextView*)v delegate];
                if ([d respondsToSelector:@selector(textViewDidChange:)])
                    [d textViewDidChange:(UITextView*)v];
            } else if ([v isKindOfClass:[UILabel class]]) {
                aether_ui_text_set_string(ctx->handle, ctx->sval);
            }
            break;
        case AETHER_DRV_TEXT_CLICK: {
            AeuiTextView* tv = aeui_textarea_view(ctx->handle);
            if (!tv) { ctx->result = 3; break; }
            int button = (int)ctx->dval;
            ctx->retval = aeui_ta_press(tv, ctx->ival, ctx->ival2, button);
            // not taken: the text view's own press, a primary one the caret
            if (!(ctx->retval & 2) && button == 1) {
                NSUInteger u = aeui_ta_u16_of_byte(tv.text ?: @"", ctx->ival);
                // a press on a place already shown does not scroll the view
                // (UIKit would bring the caret to the top): put it back
                CGPoint was = tv.contentOffset;
                UITextPosition* tp = [tv positionFromPosition:tv.beginningOfDocument offset:(NSInteger)u];
                CGRect shown = UIEdgeInsetsInsetRect(tv.bounds, tv.adjustedContentInset);
                CGRect line = tp ? [tv caretRectForPosition:tp] : CGRectZero;
                line.origin.y = aeui_ta_line_y(tv, u) + tv.textContainerInset.top;
                line.size.height = aeui_ta_line_height(tv);
                BOOL visible = tp && CGRectContainsRect(shown, line);
                [tv becomeFirstResponder];
                tv.selectedRange = NSMakeRange(u, 0);
                if (visible) {
                    // UIKit animates a scroll to the caret a turn later: stop it too
                    [tv setContentOffset:was animated:NO];
                    unsigned seq = ++tv.scrollSeq;
                    dispatch_async(dispatch_get_main_queue(), ^{
                        if (tv.scrollSeq != seq || tv.isTracking || tv.isDecelerating) return;
                        [tv setContentOffset:tv.contentOffset animated:NO];
                        if (fabs(tv.contentOffset.y - was.y) > 0.01)
                            [tv setContentOffset:was animated:NO];
                    });
                }
            }
            break;
        }
        case AETHER_DRV_TOGGLE:
            if ([v isKindOfClass:[UISwitch class]]) {
                [(UISwitch*)v setOn:![(UISwitch*)v isOn] animated:NO];
                [(UISwitch*)v sendActionsForControlEvents:UIControlEventValueChanged];
            }
            break;
        case AETHER_DRV_SCROLLBAR_SET:
            aether_ui_scrollbar_user_set(ctx->handle, ctx->dval);
            break;
        case AETHER_DRV_NUMBERFIELD:
            if (get_widget_type(ctx->handle) != AUI_NUMBERFIELD) { ctx->result = 3; break; }
            switch (ctx->ival) {
                case 0: aether_ui_numberfield_edit(ctx->handle, ctx->sval); break;
                case 1: aether_ui_numberfield_commit(ctx->handle); break;
                case 2: aether_ui_numberfield_step(ctx->handle, ctx->dval < 0 ? -1 : 1); break;
                default: aether_ui_numberfield_user_set(ctx->handle, ctx->dval); break;
            }
            break;
        case AETHER_DRV_SECONDARY:
            ctx->retval = aether_ui_secondary_drive(ctx->ival, ctx->handle, ctx->dval, ctx->dval2);
            break;
        case AETHER_DRV_SET_VALUE:
            if (aeui_slider_in(v)) {
                aether_ui_slider_set_value(ctx->handle, ctx->dval);
                [aeui_slider_in(v) sendActionsForControlEvents:UIControlEventValueChanged];
            } else if ([v isKindOfClass:[UIProgressView class]]) {
                aether_ui_progressbar_set_fraction(ctx->handle, ctx->dval);
            } else if (get_widget_type(ctx->handle) == AUI_PICKER) {
                // set_selected fires the change callback, as on every backend.
                aether_ui_picker_set_selected(ctx->handle, (int)ctx->dval);
            }
            break;
        case AETHER_DRV_DRAG: {
            // A press, two moves and a release through on_drag's closure.
            NSValue* nv = v ? objc_getAssociatedObject(v, "aeui_wdrag") : nil;
            AeClosure* c = nv ? (AeClosure*)nv.pointerValue : NULL;
            if (!c) {
                // No on_drag of its own: a child of a reorderable stack is
                // dragged through the stack's gap rule instead.
                if (aether_ui_fire_reorder_drag(ctx->handle, ctx->dval, ctx->dval2,
                                                ctx->ival, ctx->ival2)) {
                    ctx->result = 0; return;
                }
                ctx->result = 3; return;
            }
            aeui_drag_call(c, 0, ctx->dval, ctx->dval2);
            aeui_drag_call(c, 1, ctx->dval3 / 2.0, ctx->dval4 / 2.0);
            aeui_drag_call(c, 1, ctx->dval3, ctx->dval4);
            aeui_drag_call(c, 2, ctx->dval3, ctx->dval4);
            break;
        }
        case AETHER_DRV_SUBMIT: {
            // Return in a field: the control event the keyboard's Return sends.
            int t = get_widget_type(ctx->handle);
            if ((t != AUI_TEXTFIELD && t != AUI_SECUREFIELD)
                || ![v isKindOfClass:[UITextField class]]) {
                ctx->result = 3; return;
            }
            [(UITextField*)v sendActionsForControlEvents:UIControlEventEditingDidEndOnExit];
            break;
        }
        default:
            break;
    }
    ctx->result = 0;
}

static void hook_dispatch_action(AetherDriverActionCtx* ctx) {
    if ([NSThread isMainThread]) driver_perform(ctx);
    else dispatch_sync(dispatch_get_main_queue(), ^{ driver_perform(ctx); });
    ctx->done = 1;
}

static void hook_run_on_ui_thread(void (*fn)(void*), void* arg) {
    if ([NSThread isMainThread]) { fn(arg); return; }
    dispatch_sync(dispatch_get_main_queue(), ^{ fn(arg); });
}

static const AetherDriverHooks uikit_driver_hooks = {
    .widget_count          = hook_widget_count,
    .widget_type           = hook_widget_type,
    .widget_text_into      = hook_widget_text_into,
    .widget_visible        = hook_widget_visible,
    .widget_hovered        = hook_widget_hovered,
    .widget_pressed        = hook_widget_pressed,
    .widget_parent         = hook_widget_parent,
    .toggle_active         = hook_toggle_active,
    .slider_value          = hook_slider_value,
    .progressbar_fraction  = hook_progressbar_fraction,
    .dispatch_action       = hook_dispatch_action,
    .widget_children       = hook_widget_children,
    .widget_enabled        = hook_widget_enabled,
    .widget_rect           = hook_widget_rect,
    .widget_classes_into   = hook_widget_classes_into,
    .focused_widget        = hook_focused_widget,
    .widget_a11y           = hook_widget_a11y,
    .screenshot_png        = hook_screenshot_png,
    .canvas_debug          = hook_canvas_debug,
    .canvas_paint_counters = hook_canvas_paint_counters,
    .run_on_ui_thread      = hook_run_on_ui_thread,
};

// The "Under Remote Control" banner, first in the window's body: a REAL
// registered widget, as on AppKit and Android, so it is in /widgets with
// "banner":true and it moves everything below it (which is why specs read
// geometry from the driver instead of hardcoding it). Sealed: not automatable.
static void aeui_inject_banner(int root_handle) {
    UIView* root = (__bridge UIView*)aether_ui_get_widget(root_handle);
    if (![root isKindOfClass:[UIStackView class]] || aether_ui_test_server_banner_handle()) return;
    UILabel* banner = [[UILabel alloc] init];
    banner.text = @"Under Remote Control";
    banner.textColor = [UIColor whiteColor];
    banner.font = [UIFont boldSystemFontOfSize:12];
    banner.textAlignment = NSTextAlignmentCenter;
    banner.backgroundColor = [UIColor colorWithRed:0.8 green:0.2 blue:0.2 alpha:1.0];
    banner.translatesAutoresizingMaskIntoConstraints = NO;
    [banner.heightAnchor constraintEqualToConstant:24].active = YES;
    int bh = register_widget_typed((__bridge void*)banner, AUI_BANNER);
    // Index 0 of the stack: AeuiStackView keeps its slack last either way. A
    // vstack stretches it across; an hstack root gets it as its first cell.
    [(UIStackView*)root insertArrangedSubview:banner atIndex:0];
    aether_ui_test_server_set_banner(bh);
    aether_ui_seal_widget_impl(bh);
}

static int uikit_test_server_started = 0;
void aether_ui_enable_test_server_impl(int port, int root_handle) {
    // A build with no driver in it is not under remote control: no banner,
    // and nothing to start, whatever the environment says.
    if (!aether_ui_test_server_linked()) return;
    if (uikit_test_server_started) return;   // idempotent (env + explicit call)
    uikit_test_server_started = 1;
    if ([NSThread isMainThread]) aeui_inject_banner(root_handle);
    else dispatch_sync(dispatch_get_main_queue(), ^{ aeui_inject_banner(root_handle); });
    aether_ui_test_server_start(port, &uikit_driver_hooks);
}












