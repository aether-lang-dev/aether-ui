/* glctx.c — an OpenGL context with no window, for vgcore/gltest/gl_check.ae.
 *
 * vgcore.gl makes no context: whoever hosts it has one. Here the host is a
 * test, so this makes the least there is: CGL on macOS, EGL elsewhere
 * (surfaceless where Mesa offers it, so no display server is needed).
 * 1 when a context is current, 0 when none could be made. */
#if defined(__APPLE__)
#include <OpenGL/OpenGL.h>
int glctx_make(void) {
    CGLPixelFormatAttribute attrs[] = {
        kCGLPFAOpenGLProfile, (CGLPixelFormatAttribute)kCGLOGLPVersion_3_2_Core,
        kCGLPFAColorSize, (CGLPixelFormatAttribute)24,
        kCGLPFAAlphaSize, (CGLPixelFormatAttribute)8,
        (CGLPixelFormatAttribute)0
    };
    CGLPixelFormatObj pf = 0;
    GLint n = 0;
    CGLContextObj ctx = 0;
    if (CGLChoosePixelFormat(attrs, &pf, &n) != kCGLNoError || !pf) return 0;
    if (CGLCreateContext(pf, 0, &ctx) != kCGLNoError || !ctx) { CGLDestroyPixelFormat(pf); return 0; }
    CGLDestroyPixelFormat(pf);
    return CGLSetCurrentContext(ctx) == kCGLNoError;
}
#elif defined(_WIN32)
#include <windows.h>
/* A window nobody sees, the context Windows gives anyone (OpenGL 1.1 or
 * whatever the driver has), and through that the one asked for: 3.3 core.
 * 0 on a machine whose only OpenGL is Windows' own 1.1. */
typedef HGLRC (WINAPI *glctx_make_attribs)(HDC, HGLRC, const int*);
int glctx_make(void) {
    WNDCLASSA wc;
    PIXELFORMATDESCRIPTOR pfd;
    ZeroMemory(&wc, sizeof wc);
    wc.lpfnWndProc = DefWindowProcA;
    wc.hInstance = GetModuleHandleA(0);
    wc.lpszClassName = "vgcore_glctx";
    wc.style = CS_OWNDC;
    RegisterClassA(&wc);
    HWND w = CreateWindowA("vgcore_glctx", "", WS_OVERLAPPEDWINDOW, 0, 0, 16, 16, 0, 0, wc.hInstance, 0);
    if (!w) return 0;
    HDC dc = GetDC(w);
    ZeroMemory(&pfd, sizeof pfd);
    pfd.nSize = sizeof pfd;
    pfd.nVersion = 1;
    pfd.dwFlags = PFD_DRAW_TO_WINDOW | PFD_SUPPORT_OPENGL | PFD_DOUBLEBUFFER;
    pfd.iPixelType = PFD_TYPE_RGBA;
    pfd.cColorBits = 32;
    pfd.cAlphaBits = 8;
    int pf = ChoosePixelFormat(dc, &pfd);
    if (!pf || !SetPixelFormat(dc, pf, &pfd)) return 0;
    HGLRC first = wglCreateContext(dc);
    if (!first || !wglMakeCurrent(dc, first)) return 0;
    glctx_make_attribs make = (glctx_make_attribs)(void*)wglGetProcAddress("wglCreateContextAttribsARB");
    if (!make) return 0;
    /* WGL_CONTEXT_MAJOR_VERSION_ARB, _MINOR_, _PROFILE_MASK_ARB: core */
    const int attrs[] = { 0x2091, 3, 0x2092, 3, 0x9126, 1, 0 };
    HGLRC ctx = make(dc, 0, attrs);
    if (!ctx) return 0;
    wglMakeCurrent(0, 0);
    wglDeleteContext(first);
    return wglMakeCurrent(dc, ctx) ? 1 : 0;
}
#else
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <string.h>
static int try_api(EGLDisplay dpy, EGLenum api, EGLint bit, const EGLint* ctx_attrs) {
    EGLint cfg_attrs[] = { EGL_SURFACE_TYPE, EGL_PBUFFER_BIT, EGL_RENDERABLE_TYPE, bit,
                           EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 8, EGL_NONE };
    EGLint pb_attrs[] = { EGL_WIDTH, 16, EGL_HEIGHT, 16, EGL_NONE };
    EGLConfig cfg;
    EGLint n = 0;
    if (!eglBindAPI(api)) return 0;
    if (!eglChooseConfig(dpy, cfg_attrs, &cfg, 1, &n) || n < 1) return 0;
    EGLContext ctx = eglCreateContext(dpy, cfg, EGL_NO_CONTEXT, ctx_attrs);
    if (ctx == EGL_NO_CONTEXT) return 0;
    EGLSurface pb = eglCreatePbufferSurface(dpy, cfg, pb_attrs);
    if (pb == EGL_NO_SURFACE) return 0;
    return eglMakeCurrent(dpy, pb, pb, ctx) == EGL_TRUE;
}
int glctx_make(void) {
    EGLDisplay dpy = EGL_NO_DISPLAY;
    const char* ext = eglQueryString(EGL_NO_DISPLAY, EGL_EXTENSIONS);
#ifdef EGL_PLATFORM_SURFACELESS_MESA
    if (ext && strstr(ext, "EGL_MESA_platform_surfaceless")) {
        EGLDisplay (*get)(EGLenum, void*, const EGLint*) =
            (EGLDisplay (*)(EGLenum, void*, const EGLint*))eglGetProcAddress("eglGetPlatformDisplayEXT");
        if (get) dpy = get(EGL_PLATFORM_SURFACELESS_MESA, EGL_DEFAULT_DISPLAY, 0);
    }
#endif
    if (dpy == EGL_NO_DISPLAY) dpy = eglGetDisplay(EGL_DEFAULT_DISPLAY);
    if (dpy == EGL_NO_DISPLAY) return 0;
    if (!eglInitialize(dpy, 0, 0)) return 0;
    const EGLint core[] = { EGL_CONTEXT_MAJOR_VERSION, 3, EGL_CONTEXT_MINOR_VERSION, 3,
                            EGL_CONTEXT_OPENGL_PROFILE_MASK, EGL_CONTEXT_OPENGL_CORE_PROFILE_BIT, EGL_NONE };
    if (try_api(dpy, EGL_OPENGL_API, EGL_OPENGL_BIT, core)) return 1;
    const EGLint es[] = { EGL_CONTEXT_MAJOR_VERSION, 3, EGL_NONE };
    return try_api(dpy, EGL_OPENGL_ES_API, EGL_OPENGL_ES3_BIT, es);
}
#endif
