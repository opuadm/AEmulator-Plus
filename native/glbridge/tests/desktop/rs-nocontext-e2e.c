/*
 * RenderScript (Android 2.1) object creation before the first context, on a desktop: guest.c (with gles1.h) -> the unix socket -> host.c on Mesa's llvmpipe.
 *   sh run-desktop.sh
 * guest.c is included whole (the statics can be reached); bionic's two imports are stood in for, and the window is a
 * fake ANativeWindow whose buffer is plain memory. The scenes are what Android 4.x's boot animation and the old
 * games do; every one is checked by the pixels that come back through eglSwapBuffers.
 */
#include <stdarg.h>
#include <stdio.h>
#include <time.h>
#include "../../guest.c"

static int g_link_fail, g_missing;
int __android_log_print(int prio, const char *tag, const char *fmt, ...) {
    (void)prio;
    char line[512];
    va_list ap; va_start(ap, fmt); vsnprintf(line, sizeof line, fmt, ap); va_end(ap);
    if (strstr(line, "did not link")) g_link_fail++;
    if (strstr(line, "does not carry")) g_missing++;
    if (getenv("GL_VERBOSE") || strstr(line, "GLES 1") || strstr(line, "carry") || strstr(line, "host")) fprintf(stderr, "  [%s] %s\n", tag, line);
    return 0;
}
int __system_property_get(const char *name, char *value) { (void)name; value[0] = 0; return 0; }

static int bad, checks;
#define CHECK(c) do { checks++; if (!(c)) { printf("FAIL line %d: %s\n", __LINE__, #c); bad++; } } while (0)

/* ---- the fake window: one buffer of memory, RGBX_8888 as a boot animation's window is ---- */
enum { W = 320, H = 240 };
static uint8_t g_mem[(W + 32) * H * 4];
static struct ANativeWindowBuffer g_buf;
static int g_queued;
static void inc(struct native_base *b) { (void)b; }
static void dec(struct native_base *b) { (void)b; }
static int fw_dequeue(struct ANativeWindow *w, struct ANativeWindowBuffer **b, int *fence) { (void)w; *b = &g_buf; *fence = -1; return 0; }
static int fw_queue(struct ANativeWindow *w, struct ANativeWindowBuffer *b, int fence) { (void)w; (void)b; (void)fence; g_queued++; return 0; }
static int fw_query(const struct ANativeWindow *w, int what, int *v) { (void)w; *v = what == 0 ? W : H; return 0; }
static int fw_perform(struct ANativeWindow *w, int op, ...) { (void)w; (void)op; return 0; }
static int fw_cancel(struct ANativeWindow *w, struct ANativeWindowBuffer *b, int fence) { (void)w; (void)b; (void)fence; return 0; }
static int fw_interval(struct ANativeWindow *w, int i) { (void)w; (void)i; return 0; }
static struct ANativeWindow g_win;

/* the pixel at (x, y) counted from the top left, as the compositor would read the buffer */
static void px(int x, int y, int *r, int *g, int *b) {
    const uint8_t *p = g_mem + ((size_t)y * W + x) * 4;
    *r = p[0]; *g = p[1]; *b = p[2];
}
static int near(int a, int b, int tol) { return a >= b - tol && a <= b + tol; }
static int is(int x, int y, int r, int g, int b, int tol) {
    int pr, pg, pb;
    px(x, y, &pr, &pg, &pb);
    if (near(pr, r, tol) && near(pg, g, tol) && near(pb, b, tol)) return 1;
    printf("    pixel (%d,%d) is %d,%d,%d, wanted %d,%d,%d\n", x, y, pr, pg, pb, r, g, b);
    return 0;
}
static void swap_frame(EGLDisplay d, EGLSurface s) { memset(g_mem, 0x55, sizeof g_mem); (void)d; (void)s; }

/* GL names the test uses */
#define GL_COLOR_BUFFER_BIT 0x4000
#define GL_DEPTH_BUFFER_BIT 0x100
#define GL_TEXTURE_2D 0x0DE1
#define GL_UNSIGNED_BYTE 0x1401
#define GL_UNSIGNED_SHORT 0x1403
#define GL_FLOAT 0x1406
#define GL_FIXED 0x140C
#define GL_RGBA 0x1908
#define GL_RGB 0x1907
#define GL_ALPHA 0x1906
#define GL_TRIANGLES 4
#define GL_TRIANGLE_STRIP 5
#define GL_TEXTURE_ENV 0x2300
#define GL_TEXTURE_ENV_MODE 0x2200
#define GL_REPLACE 0x1E01
#define GL_MODULATE 0x2100
#define GL_TEXTURE_MIN_FILTER 0x2801
#define GL_TEXTURE_MAG_FILTER 0x2800
#define GL_NEAREST 0x2600
#define GL_LINEAR 0x2601
#define GL_TEXTURE_WRAP_S 0x2802
#define GL_TEXTURE_WRAP_T 0x2803
#define GL_CLAMP_TO_EDGE 0x812F
#define GL_TEXTURE_CROP_RECT_OES 0x8B9D
#define GL_MODELVIEW 0x1700
#define GL_PROJECTION 0x1701
#define GL_VERTEX_ARRAY 0x8074
#define GL_NORMAL_ARRAY 0x8075
#define GL_COLOR_ARRAY 0x8076
#define GL_TEXTURE_COORD_ARRAY 0x8078
#define GL_BLEND 0x0BE2
#define GL_SRC_ALPHA 0x0302
#define GL_ONE_MINUS_SRC_ALPHA 0x0303
#define GL_ONE 1
#define GL_LIGHTING 0x0B50
#define GL_LIGHT0 0x4000
#define GL_POSITION 0x1203
#define GL_DIFFUSE 0x1201
#define GL_AMBIENT 0x1200
#define GL_FOG 0x0B60
#define GL_FOG_MODE 0x0B65
#define GL_FOG_START 0x0B63
#define GL_FOG_END 0x0B64
#define GL_FOG_COLOR 0x0B66
#define GL_LINEAR_FOG 0x2601
#define GL_ALPHA_TEST 0x0BC0
#define GL_GREATER 0x204
#define GL_SCISSOR_TEST 0x0C11
#define GL_DITHER 0x0BD0
#define GL_FLAT 0x1D00
#define GL_ARRAY_BUFFER 0x8892
#define GL_STATIC_DRAW 0x88E4
#define GL_TEXTURE0 0x84C0
#define GL_TEXTURE1 0x84C1
#define GL_UNPACK_ALIGNMENT 0x0CF5
#define GL_CULL_FACE 0x0B44
#define GL_DEPTH_TEST 0x0B71
#define GL_COLOR_MATERIAL 0x0B57
#define GL_MODELVIEW_MATRIX 0x0BA6
#define GL_VERSION 0x1F02
#define GL_EXTENSIONS 0x1F03
#define GL_ADD 0x0104
#define GL_DECAL 0x2101

/* a w x h RGBA texture: rows [0, h/2) one colour, the rest another (the first row uploaded is the top of a PNG) */
static void make_tex(int w, int h, const uint8_t *top, const uint8_t *bottom, uint8_t *out) {
    for (int y = 0; y < h; y++) for (int x = 0; x < w; x++) memcpy(out + ((size_t)y * w + x) * 4, y < h / 2 ? top : bottom, 4);
}

#define GL_ELEMENT_ARRAY_BUFFER 0x8893
#define GL_DYNAMIC_DRAW 0x88E8

/*
 * Android 2.1's RenderScript (the stock launcher's 3D all-apps list), in the order it does things when its SurfaceView
 * has no window yet:  texture and mesh buffers are made first (Allocation::uploadToTexture, ::uploadToBufferObject) with
 * no context current, the EGL context (initEGL) and the window surface come later (Context::setSurface), and the
 * meshes are drawn with the index buffer bound as GL_ELEMENT_ARRAY_BUFFER and glDrawElements(.., GL_UNSIGNED_SHORT, 0).
 * Before the implicit context, glGenTextures/glGenBuffers gave names 0 here and that draw read its indices through NULL.
 */
int main(void) {
    int tries = 0;
    setvbuf(stdout, 0, _IOLBF, 0);
    for (; tries < 50; tries++) { struct ts *T = ts_get(); if (T) break; usleep(100000); }
    if (tries == 50) { printf("no host at %s: start hostmain first (see run-rs.sh)\n", AEMU_GL_SOCKET); return 2; }
    memset(&g_buf, 0, sizeof g_buf);
    g_buf.common.incRef = inc; g_buf.common.decRef = dec;
    g_buf.width = W; g_buf.height = H; g_buf.stride = W; g_buf.format = 2; g_buf.usage_deprecated = 0x933; g_buf.handle = g_mem;
    g_win.common.incRef = inc; g_win.common.decRef = dec;
    g_win.common.version = (int)sizeof(struct ANativeWindow);
    g_win.dequeueBuffer = fw_dequeue; g_win.queueBuffer = fw_queue; g_win.query = fw_query; g_win.perform = fw_perform; g_win.setSwapInterval = fw_interval; g_win.cancelBuffer = fw_cancel;
    CHECK(solo());

    /* 1. no context: the uploads */
    CHECK(eglGetCurrentContext() == 0);
    GLuint tex = 0, vb = 0, ib = 0, tex2 = 0;
    glGenTextures(1, &tex);
    CHECK(tex != 0);
    glGenBuffers(1, &vb); glGenBuffers(1, &ib);
    CHECK(vb != 0 && ib != 0 && vb != ib);
    glGenTextures(1, &tex2);
    CHECK(tex2 != 0 && tex2 != tex);
    const uint8_t green[4 * 4] = { 0,255,0,255, 0,255,0,255, 0,255,0,255, 0,255,0,255 };
    glBindTexture(GL_TEXTURE_2D, tex);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 2, 2, 0, GL_RGBA, GL_UNSIGNED_BYTE, green);
    glTexParameterx(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameterx(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glTexParameterx(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameterx(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    static const float verts[8] = { -1.f, -1.f,  1.f, -1.f,  1.f, 1.f,  -1.f, 1.f };
    static const unsigned short idx[6] = { 0, 1, 2, 0, 2, 3 };
    glBindBuffer(GL_ARRAY_BUFFER, vb);
    glBufferData(GL_ARRAY_BUFFER, sizeof verts, verts, GL_DYNAMIC_DRAW);
    glBindBuffer(GL_ARRAY_BUFFER, ib);                      /* (Allocation::uploadToBufferObject uses GL_ARRAY_BUFFER for every buffer) */
    glBufferData(GL_ARRAY_BUFFER, sizeof idx, idx, GL_DYNAMIC_DRAW);
    glBindBuffer(GL_ARRAY_BUFFER, 0);
#ifdef HAVE_IMPLICIT
    CHECK(t_imp != 0);
    uint32_t imp_host = t_imp ? t_imp->host : 0;
#endif

    /* 2. the window and the context arrive (Context::setSurface -> initEGL) */
    EGLDisplay d = eglGetDisplay(0);
    CHECK(eglInitialize(d, 0, 0));
    const EGLint attribs[] = { 0x3040 /* EGL_SURFACE_TYPE */, 4 /* EGL_WINDOW_BIT */, 0x3025, 16, EGL_NONE };
    EGLConfig cfg; EGLint n = 0;
    CHECK(eglChooseConfig(d, attribs, &cfg, 1, &n) && n >= 1);
    EGLSurface s = eglCreateWindowSurface(d, cfg, &g_win, 0);
    CHECK(s != 0);
    EGLContext c = eglCreateContext(d, cfg, 0, 0);
    CHECK(c != 0);
#ifdef HAVE_IMPLICIT
    CHECK(c != 0 && ((struct ectx *)c)->host == imp_host);      /* the same context: its objects are there */
    CHECK(t_imp == 0);
#endif
    CHECK(eglMakeCurrent(d, s, s, c));
    CHECK(eglGetCurrentContext() == c);

    /* 3. the draw: vertices from the buffer, indices from the buffer, texture coordinates from memory */
    printf("indexed draw from buffers made before the context\n");
    glDisable(GL_DITHER); glDisable(GL_DEPTH_TEST); glDisable(GL_CULL_FACE);
    glClearColor(0.f, 0.f, 0.f, 1.f); glClear(GL_COLOR_BUFFER_BIT);
    static const float tc[8] = { 0.f, 0.f, 1.f, 0.f, 1.f, 1.f, 0.f, 1.f };
    glEnableClientState(GL_VERTEX_ARRAY);
    glBindBuffer(GL_ARRAY_BUFFER, vb);
    glVertexPointer(2, GL_FLOAT, 0, 0);
    glBindBuffer(GL_ARRAY_BUFFER, 0);
    glEnableClientState(GL_TEXTURE_COORD_ARRAY);
    glTexCoordPointer(2, GL_FLOAT, 0, tc);
    glEnable(GL_TEXTURE_2D);
    glBindTexture(GL_TEXTURE_2D, tex);
    glTexEnvx(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_REPLACE);
    glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, ib);
    glDrawElements(GL_TRIANGLES, 6, GL_UNSIGNED_SHORT, 0);
    swap_frame(d, s); eglSwapBuffers(d, s);
    CHECK(is(W / 2, H / 2, 0, 255, 0, 2) && is(8, 8, 0, 255, 0, 2) && is(W - 8, H - 8, 0, 255, 0, 2));

    /* 3b. a mesh whose buffers were never made (RenderScript uploaded with no context at all: the names are 0): its draw has an
     *     offset where an address belongs. Before the guard the driver read the indices from address 0 and the process died. */
    printf("draws from buffers that were never made\n");
    glClearColor(1.f, 0.f, 0.f, 1.f); glClear(GL_COLOR_BUFFER_BIT);
    glBindBuffer(GL_ARRAY_BUFFER, 0);
    glVertexPointer(2, GL_FLOAT, 0, 0);
    glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, 0);
    glDrawElements(GL_TRIANGLES, 60, GL_UNSIGNED_SHORT, 0);
    glVertexPointer(2, GL_FLOAT, 0, (const void *)12);
    glDrawElements(GL_TRIANGLES, 60, GL_UNSIGNED_SHORT, (const void *)2);
    glDrawArrays(GL_TRIANGLES, 0, 6);
    swap_frame(d, s); eglSwapBuffers(d, s);
    CHECK(is(W / 2, H / 2, 255, 0, 0, 2) && is(8, 8, 255, 0, 0, 2));       /* nothing was drawn over the clear colour */

    /* 4. what stays as it was: a program that makes its context first never gets another one, and a thread that
     *    drops its context and calls glGen* again gets an implicit one, which a GLES 2 context does not take over */
    CHECK(eglMakeCurrent(d, 0, 0, 0));
    glGenTextures(1, &tex);
    CHECK(tex != 0);
#ifdef HAVE_IMPLICIT
    CHECK(t_imp != 0);
    const EGLint es2[] = { 0x3098, 2, EGL_NONE };
    EGLContext c2 = eglCreateContext(d, cfg, 0, es2);
    CHECK(c2 != 0 && c2 != (EGLContext)t_imp);
    CHECK(t_imp != 0);
    if (c2) eglDestroyContext(d, c2);
#endif
    CHECK(eglMakeCurrent(d, 0, 0, 0));
    eglDestroyContext(d, c);
    eglDestroySurface(d, s);
    printf(bad ? "%d of %d check(s) FAILED\n" : "renderscript before the context: all %d checks passed\n", bad ? bad : checks, checks);
    return bad != 0;
}
