// tests/ios/render_probe.m — the iOS canvas RENDER gate (ci.sh Phase 1e).
//
// Compiling and linking the UIKit backend proves it builds; it does not prove a
// single pixel is right. UIKit runs natively on macOS via Mac Catalyst
// (-target <arch>-apple-ios*-macabi), so CI can drive the real canvas ABI —
// aether_ui_uikit.m's Core Graphics executor — and READ BACK the pixels, with
// no simulator, device or iOS build of libaether.
//
// It draws known solid shapes, samples them with aether_ui_canvas_read_pixel,
// and asserts the colours (house rule #4: everything renderable must render via
// the headless path). Exits non-zero on any mismatch. Also writes a PNG for a
// human to eyeball when AETHER_UI_RENDER_PROBE_PNG points somewhere.
//
// It carries its own main() and the two floatarr_* stubs the backend names
// (closures go through the _AeClosure fn pointer, so nothing else is external),
// so it links WITHOUT tests/ios/link_stub.c.

#include "aether_ui_backend.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#import <UIKit/UIKit.h>

void* aether_ui_get_widget(int handle);
void aether_ui_widget_set_child_impl(int parent, int child);
void aether_ui_canvas_on_key_release_impl(int canvas_id, void* boxed_closure);

double floatarr_get_raw(void* a, int i) { (void)a; (void)i; return 0.0; }
double floatarr_get_unchecked(void* a, int i) { (void)a; (void)i; return 0.0; }

// The undo/redo edit store reclaims a dropped edit's boxed closures through the
// env's own destructor (aether_ui_system_extras.c: undo_edit_release). That is
// the runtime's aether_closure_env_free, which runs the `_dtor` codegen puts
// first in every env struct; mirrored here because this probe links no build of
// libaether either. A new undefined symbol here means the backend started
// calling into the runtime somewhere new, same as the two link stubs.
typedef struct { void (*dtor)(void*); } AeEnvHeaderProbe;
void aether_closure_env_free(void* env);
void aether_closure_env_free(void* env) {
    if (!env) return;
    AeEnvHeaderProbe* h = (AeEnvHeaderProbe*)env;
    if (h->dtor) { h->dtor(env); return; }
    free(env);
}

// aether_ui_uikit.m installs std.worker's main-thread poster at app_create
// and delivers posted jobs from the main dispatch queue; both symbols live in
// libaether, which this probe does not link. It never runs a job (the poster
// is installed and nothing is posted), so these record nothing. The struct is
// aether_ui_backend.h's mirror of the compiler's _AeClosure.
void aether_worker_set_main_poster(AetherUiWorkerClosure poster) { (void)poster; }
void aether_worker_deliver(void* job) { (void)job; }

static int failures = 0;

// read_pixel packs the sample as (A<<24)|(R<<16)|(G<<8)|B. An opaque pixel has
// A=255, so the value is negative as a signed int (0xFFrrggbb) — do NOT treat
// that as the -1 error sentinel; mask the channels out. A genuine error (no
// canvas / out of bounds) reads back 0xFFFFFFFF → 255,255,255, which no sampled
// point here expects, so it fails the colour check naturally.
static void expect_rgb(int cid, int N, int px, int py,
                       int er, int eg, int eb, const char* what) {
    unsigned int v = (unsigned int)aether_ui_canvas_read_pixel_impl(cid, px, py, N, N);
    int r = (v >> 16) & 0xff, g = (v >> 8) & 0xff, b = v & 0xff;
    int tol = 10;
    if (abs(r - er) <= tol && abs(g - eg) <= tol && abs(b - eb) <= tol) {
        printf("  ok   %-14s (%3d,%3d,%3d)\n", what, r, g, b);
    } else {
        printf("  FAIL %-14s got (%3d,%3d,%3d) want (%3d,%3d,%3d)\n",
               what, r, g, b, er, eg, eb);
        failures++;
    }
}

static void filled_square(int cid, double x, double y, double s,
                          double r, double g, double b) {
    aether_ui_canvas_begin_path_impl(cid);
    aether_ui_canvas_move_to_impl(cid, x, y);
    aether_ui_canvas_line_to_impl(cid, x + s, y);
    aether_ui_canvas_line_to_impl(cid, x + s, y + s);
    aether_ui_canvas_line_to_impl(cid, x, y + s);
    aether_ui_canvas_close_path_impl(cid);
    aether_ui_canvas_fill_impl(cid, r, g, b, 1.0, 0);
}


// The canvas's hardware keys (pressesBegan:/pressesEnded: on the canvas
// view): a UIPress carrying a UIKey, as a hardware keyboard gives one. The
// two are UIKit's own classes with the properties the backend reads
// answered, so the press goes through the view's real responder methods.
@interface ProbeKey : UIKey
@property (nonatomic) UIKeyboardHIDUsage probeCode;
@property (nonatomic, copy) NSString* probeChars;
@end
@implementation ProbeKey
- (UIKeyboardHIDUsage)keyCode { return self.probeCode; }
- (NSString*)charactersIgnoringModifiers { return self.probeChars; }
- (NSString*)characters { return self.probeChars; }
- (UIKeyModifierFlags)modifierFlags { return 0; }
@end
@interface ProbePress : UIPress
@property (nonatomic, strong) UIKey* probeKey;
@end
@implementation ProbePress
- (UIKey*)key { return self.probeKey; }
@end

static char heard_down[64], heard_up[64];
typedef struct { void (*fn)(void); void* env; } ProbeClosure;
static void on_down(void* env, const char* k) { (void)env; snprintf(heard_down, sizeof(heard_down), "%s", k); }
static void on_up(void* env, const char* k) { (void)env; snprintf(heard_up, sizeof(heard_up), "%s", k); }
static ProbeClosure down_c = { (void (*)(void))on_down, NULL };
static ProbeClosure up_c = { (void (*)(void))on_up, NULL };

static void expect_str(const char* got, const char* want, const char* what) {
    if (strcmp(got, want) == 0) printf("  OK   %-14s %s\n", what, got);
    else { printf("  FAIL %-14s got \"%s\" want \"%s\"\n", what, got, want); failures++; }
}

static void press(UIView* v, UIKeyboardHIDUsage code, NSString* chars, int down) {
    ProbeKey* k = [[ProbeKey alloc] init];
    k.probeCode = code;
    k.probeChars = chars;
    ProbePress* p = [[ProbePress alloc] init];
    p.probeKey = k;
    NSSet* set = [NSSet setWithObject:p];
    if (down) [v pressesBegan:set withEvent:nil];
    else [v pressesEnded:set withEvent:nil];
}

static void check_keys(void) {
    int cid = aether_ui_canvas_create_impl(40, 40);
    UIView* v = (__bridge UIView*)aether_ui_get_widget(aether_ui_canvas_get_widget(cid));
    if (!v) { printf("  FAIL canvas-view    none\n"); failures++; return; }
    if ([v canBecomeFirstResponder]) { printf("  FAIL key-responder a canvas with no key handler takes the keyboard\n"); failures++; }
    aether_ui_canvas_on_key_impl(cid, &down_c);
    aether_ui_canvas_on_key_release_impl(cid, &up_c);
    if (![v canBecomeFirstResponder]) { printf("  FAIL key-responder a canvas with a key handler is no responder\n"); failures++; }
    else printf("  OK   key-responder  a responder once it hears keys\n");
    if (@available(iOS 13.4, *)) {
        press(v, UIKeyboardHIDUsageKeyboardRightArrow, @"", 1);
        expect_str(heard_down, "Right", "key-down");
        press(v, UIKeyboardHIDUsageKeyboardRightArrow, @"", 0);
        expect_str(heard_up, "Right", "key-up");
        press(v, UIKeyboardHIDUsageKeyboardReturnOrEnter, @"\r", 1);
        expect_str(heard_down, "Return", "key-return");
        press(v, UIKeyboardHIDUsageKeyboardQ, @"q", 1);
        expect_str(heard_down, "q", "key-letter");
    }
}

// A vertical scroller must derive content width from its viewport and content
// height from its child, including after resize and child replacement.
static void check_scroll_layout(void) {
    UIView *host=[[UIView alloc] initWithFrame:CGRectMake(0,0,361,700)];
    int sh=aether_ui_scrollview_create();
    UIScrollView *scroll=(__bridge UIScrollView *)aether_ui_get_widget(sh);
    [host addSubview:scroll];
    [NSLayoutConstraint activateConstraints:@[
        [scroll.leadingAnchor constraintEqualToAnchor:host.leadingAnchor],
        [scroll.trailingAnchor constraintEqualToAnchor:host.trailingAnchor],
        [scroll.topAnchor constraintEqualToAnchor:host.topAnchor],
        [scroll.bottomAnchor constraintEqualToAnchor:host.bottomAnchor]]];
    int child=aether_ui_vstack_create(0);
    aether_ui_set_height(child,900);
    aether_ui_widget_add_child_ctx((void *)(intptr_t)sh,child);
    [host layoutIfNeeded];
    UIView *content=(__bridge UIView *)aether_ui_get_widget(child);
    if (fabs(content.frame.size.width-361)>1 || fabs(scroll.contentSize.height-900)>1) {
        printf("FAIL scroll content geometry: width=%g height=%g\n",content.frame.size.width,scroll.contentSize.height); failures++;
    }
    host.frame=CGRectMake(0,0,280,600);
    [host setNeedsLayout]; [host layoutIfNeeded];
    if (fabs(content.frame.size.width-280)>1) { printf("FAIL scroll resize width=%g\n",content.frame.size.width); failures++; }
    int replacement=aether_ui_vstack_create(0);
    aether_ui_set_height(replacement,1100);
    aether_ui_widget_set_child_impl(sh,replacement);
    [host setNeedsLayout]; [host layoutIfNeeded];
    UIView *next=(__bridge UIView *)aether_ui_get_widget(replacement);
    if (fabs(next.frame.size.width-280)>1 || fabs(scroll.contentSize.height-1100)>1) { printf("FAIL replacement scroll geometry: width=%g height=%g\n",next.frame.size.width,scroll.contentSize.height); failures++; }
}

// A window's layout of a header, a weighted body and a status line, the body
// a row of a 140pt column beside a weighted pane (examples/fillacross_demo):
// the body takes the leftover, the stack round it expanding to give it some,
// and the row's columns take its full height.
static void check_fill_layout(void) {
    UIView *host=[[UIView alloc] initWithFrame:CGRectMake(0,0,600,500)];
    int root=aether_ui_vstack_create(0);
    UIView *rv=(__bridge UIView *)aether_ui_get_widget(root);
    [host addSubview:rv];
    [NSLayoutConstraint activateConstraints:@[
        [rv.leadingAnchor constraintEqualToAnchor:host.leadingAnchor],
        [rv.trailingAnchor constraintEqualToAnchor:host.trailingAnchor],
        [rv.topAnchor constraintEqualToAnchor:host.topAnchor],
        [rv.bottomAnchor constraintEqualToAnchor:host.bottomAnchor]]];
    int outer=aether_ui_vstack_create(0);
    aether_ui_widget_add_child_ctx((void *)(intptr_t)root,outer);
    aether_ui_widget_add_child_ctx((void *)(intptr_t)outer,aether_ui_text_create("header"));
    int body=aether_ui_hstack_create(0);
    aether_ui_widget_add_child_ctx((void *)(intptr_t)outer,body);
    aether_ui_widget_weight_impl(body,1);
    int side=aether_ui_vstack_create(4);
    aether_ui_widget_add_child_ctx((void *)(intptr_t)body,side);
    aether_ui_widget_add_child_ctx((void *)(intptr_t)side,aether_ui_text_create("side"));
    aether_ui_set_width_impl(side,140);
    int pane=aether_ui_vstack_create(4);
    aether_ui_widget_add_child_ctx((void *)(intptr_t)body,pane);
    aether_ui_widget_add_child_ctx((void *)(intptr_t)pane,aether_ui_text_create("pane"));
    aether_ui_widget_weight_impl(pane,1);
    aether_ui_widget_add_child_ctx((void *)(intptr_t)outer,aether_ui_text_create("status"));
    [host setNeedsLayout]; [host layoutIfNeeded];
    CGRect o=((__bridge UIView *)aether_ui_get_widget(outer)).frame;
    CGRect b=((__bridge UIView *)aether_ui_get_widget(body)).frame;
    CGRect sd=((__bridge UIView *)aether_ui_get_widget(side)).frame;
    CGRect pn=((__bridge UIView *)aether_ui_get_widget(pane)).frame;
    printf("  fill: outer %gx%g, body %gx%g, side %gx%g, pane %gx%g\n",o.size.width,o.size.height,b.size.width,b.size.height,sd.size.width,sd.size.height,pn.size.width,pn.size.height);
    if (o.size.height<480) { printf("FAIL fill: the stack round the weighted body fills the window\n"); failures++; }
    if (b.size.height<400) { printf("FAIL fill: the weighted body takes the leftover\n"); failures++; }
    if (fabs(sd.size.height-b.size.height)>1) { printf("FAIL fill: the side column is the row's height\n"); failures++; }
    if (fabs(pn.size.height-b.size.height)>1) { printf("FAIL fill: and the weighted pane\n"); failures++; }
    if (pn.size.width<400) { printf("FAIL fill: the weighted pane takes the row's width\n"); failures++; }
}

// The same weighted row of columns one stack deeper: in a split view's pane,
// and in a weighted vstack below the root (fillnest_demo's shape). AppKit
// left both rows at their content height; this holds UIKit to the same.
static void check_nested_fill(void) {
    UIView *host=[[UIView alloc] initWithFrame:CGRectMake(0,0,600,500)];
    int root=aether_ui_vstack_create(0);
    UIView *rv=(__bridge UIView *)aether_ui_get_widget(root);
    [host addSubview:rv];
    [NSLayoutConstraint activateConstraints:@[
        [rv.leadingAnchor constraintEqualToAnchor:host.leadingAnchor],
        [rv.trailingAnchor constraintEqualToAnchor:host.trailingAnchor],
        [rv.topAnchor constraintEqualToAnchor:host.topAnchor],
        [rv.bottomAnchor constraintEqualToAnchor:host.bottomAnchor]]];
    int sv=aether_ui_splitview_create(0);
    aether_ui_widget_add_child_ctx((void *)(intptr_t)root,sv);
    aether_ui_set_height_impl(sv,240);
    int pane=aether_ui_vstack_create(0);
    aether_ui_widget_add_child_ctx((void *)(intptr_t)sv,pane);
    int prow=aether_ui_hstack_create(0);
    aether_ui_widget_add_child_ctx((void *)(intptr_t)pane,prow);
    int pa=aether_ui_vstack_create(4);
    aether_ui_widget_add_child_ctx((void *)(intptr_t)prow,pa);
    aether_ui_widget_add_child_ctx((void *)(intptr_t)pa,aether_ui_text_create("rail"));
    int pb=aether_ui_vstack_create(4);
    aether_ui_widget_add_child_ctx((void *)(intptr_t)prow,pb);
    aether_ui_widget_add_child_ctx((void *)(intptr_t)pb,aether_ui_text_create("list"));
    aether_ui_widget_weight_impl(prow,1);
    int other=aether_ui_vstack_create(4);
    aether_ui_widget_add_child_ctx((void *)(intptr_t)sv,other);
    aether_ui_widget_add_child_ctx((void *)(intptr_t)other,aether_ui_text_create("right"));
    int mid=aether_ui_vstack_create(0);
    aether_ui_widget_add_child_ctx((void *)(intptr_t)root,mid);
    aether_ui_widget_weight_impl(mid,1);
    int drow=aether_ui_hstack_create(0);
    aether_ui_widget_add_child_ctx((void *)(intptr_t)mid,drow);
    int da=aether_ui_vstack_create(4);
    aether_ui_widget_add_child_ctx((void *)(intptr_t)drow,da);
    aether_ui_widget_add_child_ctx((void *)(intptr_t)da,aether_ui_text_create("left"));
    int db=aether_ui_vstack_create(4);
    aether_ui_widget_add_child_ctx((void *)(intptr_t)drow,db);
    aether_ui_widget_add_child_ctx((void *)(intptr_t)db,aether_ui_text_create("right"));
    aether_ui_widget_weight_impl(drow,1);
    aether_ui_widget_add_child_ctx((void *)(intptr_t)root,aether_ui_text_create("status"));
    [host setNeedsLayout]; [host layoutIfNeeded];
    int holders[2]={pane,mid}, rows[2]={prow,drow}, as[2]={pa,da}, bs[2]={pb,db};
    const char *names[2]={"pane","deep"};
    for (int i=0;i<2;i++) {
        CGRect hd=((__bridge UIView *)aether_ui_get_widget(holders[i])).frame;
        CGRect r=((__bridge UIView *)aether_ui_get_widget(rows[i])).frame;
        CGRect a=((__bridge UIView *)aether_ui_get_widget(as[i])).frame;
        CGRect b=((__bridge UIView *)aether_ui_get_widget(bs[i])).frame;
        printf("  nest %s: holder %g, row %g, columns %g %g\n",names[i],hd.size.height,r.size.height,a.size.height,b.size.height);
        if (hd.size.height<150) { printf("FAIL nest %s: the stack has room\n",names[i]); failures++; }
        if (fabs(hd.size.height-r.size.height)>1) { printf("FAIL nest %s: the row fills its stack\n",names[i]); failures++; }
        if (fabs(a.size.height-r.size.height)>1 || fabs(b.size.height-r.size.height)>1) { printf("FAIL nest %s: the columns are the row's height\n",names[i]); failures++; }
    }
}

// A weighted vstack beside a fixed-height one, in a vstack that is a split
// view's pane (splitfill_demo's shape): the weighted one takes the pane's
// leftover. AppKit left it at its content height, the pane's slack being the
// cheaper; this holds UIKit to the same.
static void check_split_fill(void) {
    UIView *host=[[UIView alloc] initWithFrame:CGRectMake(0,0,600,500)];
    int root=aether_ui_vstack_create(0);
    UIView *rv=(__bridge UIView *)aether_ui_get_widget(root);
    [host addSubview:rv];
    [NSLayoutConstraint activateConstraints:@[
        [rv.leadingAnchor constraintEqualToAnchor:host.leadingAnchor],
        [rv.trailingAnchor constraintEqualToAnchor:host.trailingAnchor],
        [rv.topAnchor constraintEqualToAnchor:host.topAnchor],
        [rv.bottomAnchor constraintEqualToAnchor:host.bottomAnchor]]];
    int sv=aether_ui_splitview_create(0);
    aether_ui_widget_add_child_ctx((void *)(intptr_t)root,sv);
    aether_ui_set_height_impl(sv,440);
    int left=aether_ui_vstack_create(4);
    aether_ui_widget_add_child_ctx((void *)(intptr_t)sv,left);
    aether_ui_widget_add_child_ctx((void *)(intptr_t)left,aether_ui_text_create("left"));
    int pane=aether_ui_vstack_create(4);
    aether_ui_widget_add_child_ctx((void *)(intptr_t)sv,pane);
    int grows=aether_ui_vstack_create(0);
    aether_ui_widget_add_child_ctx((void *)(intptr_t)pane,grows);
    aether_ui_widget_add_child_ctx((void *)(intptr_t)grows,aether_ui_text_create("grows"));
    aether_ui_widget_weight_impl(grows,1);
    int fixed=aether_ui_vstack_create(4);
    aether_ui_widget_add_child_ctx((void *)(intptr_t)pane,fixed);
    aether_ui_widget_add_child_ctx((void *)(intptr_t)fixed,aether_ui_text_create("fixed box"));
    aether_ui_set_height_impl(fixed,170);
    [host setNeedsLayout]; [host layoutIfNeeded];
    CGRect p=((__bridge UIView *)aether_ui_get_widget(pane)).frame;
    CGRect g=((__bridge UIView *)aether_ui_get_widget(grows)).frame;
    CGRect f=((__bridge UIView *)aether_ui_get_widget(fixed)).frame;
    printf("  splitfill: pane %g, grows %g, fixed %g\n",p.size.height,g.size.height,f.size.height);
    if (p.size.height<300) { printf("FAIL splitfill: the pane has room\n"); failures++; }
    if (fabs(f.size.height-170)>2) { printf("FAIL splitfill: the fixed box keeps its 170\n"); failures++; }
    if (g.size.height<p.size.height-f.size.height-12) { printf("FAIL splitfill: the weighted stack takes the rest\n"); failures++; }
}

int main(void) {
    const int N = 300;
    int cid = aether_ui_canvas_create_impl(N, N);

    // Dark background, then three solid shapes at known spots.
    aether_ui_canvas_fill_rect_impl(cid, 0, 0, N, N, 0.10, 0.10, 0.10, 1.0);
    aether_ui_canvas_fill_rect_impl(cid, 40, 40, 80, 80, 0.90, 0.10, 0.10, 1.0);  // red rect
    filled_square(cid, 180, 40, 80, 0.10, 0.60, 0.20);                            // green path
    filled_square(cid, 40, 180, 80, 0.05, 0.25, 0.75);                            // blue path
    // Text: exercises fill_text / UIFont / UIGraphicsPushContext (not asserted —
    // antialiased edges make pixel asserts brittle; the point is it must not
    // crash and must go through the current-context path).
    aether_ui_canvas_fill_text_impl(cid, "iOS render probe", 20, 285, 20, 0,
                                    "sans-serif", 1, 1, 1, 1);

    // 0.90*255=230, 0.10*255=26, 0.60*255=153, 0.20*255=51, etc.
    expect_rgb(cid, N,  80,  80, 230,  26,  26, "red-rect");
    expect_rgb(cid, N, 220,  80,  26, 153,  51, "green-path");
    expect_rgb(cid, N,  80, 220,  13,  64, 191, "blue-path");
    expect_rgb(cid, N,  10,  10,  26,  26,  26, "background");

    check_keys();
    check_scroll_layout();
    check_fill_layout();
    check_nested_fill();
    check_split_fill();

    const char* png = getenv("AETHER_UI_RENDER_PROBE_PNG");
    if (png && png[0]) {
        int ok = aether_ui_canvas_write_png_impl(cid, png, N, N);
        printf("  png  %s -> %d\n", png, ok);
        if (!ok) failures++;
    }

    if (failures == 0) { printf("render probe: all checks passed\n"); return 0; }
    printf("render probe: %d check(s) FAILED\n", failures);
    return 1;
}
