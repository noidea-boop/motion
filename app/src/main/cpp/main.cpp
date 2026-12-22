#include <android_native_app_glue.h>
#include <android/choreographer.h>
#include <android/configuration.h>
#include <android/log.h>
#include <android/native_window.h>
#include <EGL/egl.h>
#include <GLES3/gl3.h>
#include <algorithm>
#include <cmath>
#define LOG(...) __android_log_print(ANDROID_LOG_INFO, "motion", __VA_ARGS__)

// Top squares, left to right: zoom mode, resampling, 4dp slop (off = 8dp), animated double tap,
// Android-style velocity + fling. Green = on.
static bool opt[5] = {};
struct Track { float x[32], y[32]; int64_t t[32]; int head, n; bool down; };
static Track tr[16];
static android_app* app;
static EGLDisplay dpy; static EGLSurface surf = EGL_NO_SURFACE; static EGLContext ctx; static EGLConfig cfg;
static int W, H; static float dp = 2.6f;
static float scrollY, zoom = 1, panX, panY, vx, vy;
static float sx, sy, px0, py0, pdist, lastDy, jerk;
static int gesture, frames, drops, jerkN; static bool moved, caught, multi, posted;
static int64_t lastVs, tapT, animT; static float tapX, tapY, animFrom, animTo, afx, afy;

static void add(Track& k, float x, float y, int64_t t) {
  k.head = (k.head + 1) & 31; k.x[k.head] = x; k.y[k.head] = y; k.t[k.head] = t; if (k.n < 32) k.n++;
}
// Finger position at time t: interpolate, or extrapolate at most 8 ms past the newest sample.
static void at(const Track& k, int64_t t, float& x, float& y) {
  int b = k.head; x = k.x[b]; y = k.y[b];
  if (!opt[1] || k.n < 2) return;
  int a = (b + 31) & 31;
  for (int i = 2; i < k.n && k.t[a] > t; i++) { b = a; a = (a + 31) & 31; }
  if (k.t[b] <= k.t[a]) return;
  float f = (float)(std::min<int64_t>(t, k.t[b] + 8000000) - k.t[a]) / (float)(k.t[b] - k.t[a]);
  f = std::max(f, 0.f);
  x = k.x[a] + (k.x[b] - k.x[a]) * f; y = k.y[a] + (k.y[b] - k.y[a]) * f;
}
// Android feel, reimplemented from AOSP's OverScroller spline and LSQ2 VelocityTracker
// (Copyright The Android Open Source Project, Apache License 2.0: http://www.apache.org/licenses/LICENSE-2.0).
struct Fling { float dist, dur, prev; };
static Fling fx, fy; static int64_t flingT; static float spline[101];
static void initSpline() {
  const float P1 = .175f, P2 = .35f;
  for (int i = 0; i < 100; i++) {
    float lo = 0, hi = 1, x = 0, c = 0;
    for (int k = 0; k < 30; k++) {
      x = (lo + hi) / 2; c = 3 * x * (1 - x);
      if (c * ((1 - x) * P1 + x * P2) + x * x * x > i / 100.f) hi = x; else lo = x;
    }
    spline[i] = c * ((1 - x) * .5f + x) + x * x * x;
  }
  spline[100] = 1;
}
static Fling makeFling(float v) {
  if (std::fabs(v) < 50 * dp) return {0, 0, 0};
  const float rate = std::log(.78f) / std::log(.9f), k = .015f * 9.80665f * 39.37f * dp * 160 * .84f;
  float l = std::log(.35f * std::fabs(v) / k);
  return {std::copysign(k * std::exp(rate / (rate - 1) * l), v), (int)(1000 * std::exp(l / (rate - 1))) / 1000.f, 0};
}
static float step(Fling& f, float t) {
  if (f.dur <= 0) return 0;
  float u = std::min(std::max(t / f.dur, 0.f), 1.f) * 100; int i = std::min((int)u, 99);
  float pos = f.dist * (spline[i] + (u - i) * (spline[i + 1] - spline[i])), d = pos - f.prev;
  f.prev = pos; if (u >= 100) f.dur = 0;
  return d;
}
// Fit p = a + b*t + c*t^2 to the last 100 ms (20 samples at most); b is the velocity at release.
static float lsq2(const Track& k, const float* p) {
  double s0 = 0, s1 = 0, s2 = 0, s3 = 0, s4 = 0, r0 = 0, r1 = 0, r2 = 0;
  int64_t newest = k.t[k.head], later = newest;
  for (int i = 0; i < k.n && i < 20; i++) {
    int j = (k.head + 32 - i) & 31;
    if (newest - k.t[j] > 100000000 || later - k.t[j] > 40000000) break;
    if (i && k.t[j] == later) continue;
    later = k.t[j];
    double t = (k.t[j] - newest) / 1e9, v = p[j] - p[k.head];
    s0++; s1 += t; s2 += t * t; s3 += t * t * t; s4 += t * t * t * t; r0 += v; r1 += v * t; r2 += v * t * t;
  }
  double det = s0 * (s2 * s4 - s3 * s3) - s1 * (s1 * s4 - s3 * s2) + s2 * (s1 * s3 - s2 * s2);
  if (s0 >= 3 && std::fabs(det) > 1e-12)
    return (float)((s0 * (r1 * s4 - s3 * r2) - r0 * (s1 * s4 - s3 * s2) + s2 * (s1 * r2 - r1 * s2)) / det);
  double d = s0 * s2 - s1 * s1;
  return d > 1e-12 ? (float)((s0 * r1 - s1 * r0) / d) : 0.f;
}
static void clampAll() {
  scrollY = std::min(std::max(scrollY, 0.f), std::max(0.f, 200 * 72 * dp - H));
  zoom = std::min(std::max(zoom, 1.f), 8.f);
  float mx = std::max(0.f, (W * zoom - W) / 2), my = std::max(0.f, (W * zoom - H) / 2);
  panX = std::min(std::max(panX, -mx), mx); panY = std::min(std::max(panY, -my), my);
}
static void zoomAbout(float fx, float fy, float z) {
  float k = z / zoom, cx = W / 2.f, cy = H / 2.f;
  panX = fx - cx - (fx - cx - panX) * k; panY = fy - cy - (fy - cy - panY) * k; zoom = z; clampAll();
}
static void release(float x, float y, int64_t t) {
  if (!moved && !multi) {
    if (y < 110 * dp) {
      int i = (int)(x / (W / 5.f)); if (i >= 0 && i < 5) opt[i] = !opt[i];
      zoom = 1; panX = panY = 0; animT = 0;
    } else if (opt[0] && !caught) {
      if (t - tapT < 300000000 && std::hypot(x - tapX, y - tapY) < 48 * dp) {
        float z = zoom > 1.01f ? 1.f : 3.f; tapT = 0;
        if (opt[3]) { animT = lastVs; animFrom = zoom; animTo = z; afx = x; afy = y; }
        else zoomAbout(x, y, z);
      } else { tapT = t; tapX = x; tapY = y; }
    }
  }
}
static int32_t onInput(android_app*, AInputEvent* e) {
  if (AInputEvent_getType(e) != AINPUT_EVENT_TYPE_MOTION) return 0;
  int raw = AMotionEvent_getAction(e), act = raw & AMOTION_EVENT_ACTION_MASK;
  int idx = raw >> AMOTION_EVENT_ACTION_POINTER_INDEX_SHIFT;
  int64_t t = AMotionEvent_getEventTime(e);
  int n = (int)AMotionEvent_getPointerCount(e);
  if (act == AMOTION_EVENT_ACTION_DOWN) {
    for (auto& k : tr) k.down = false;
    caught = vx != 0 || vy != 0; vx = vy = 0; animT = 0; moved = multi = false; gesture = 0;
    sx = AMotionEvent_getX(e, 0); sy = AMotionEvent_getY(e, 0);
  }
  for (int i = 0; i < n; i++) {
    Track& k = tr[AMotionEvent_getPointerId(e, i) & 15];
    if ((act == AMOTION_EVENT_ACTION_DOWN) || (act == AMOTION_EVENT_ACTION_POINTER_DOWN && i == idx)) { k.n = 0; k.down = true; }
    for (size_t h = 0; h < AMotionEvent_getHistorySize(e); h++)
      add(k, AMotionEvent_getHistoricalX(e, i, h), AMotionEvent_getHistoricalY(e, i, h), AMotionEvent_getHistoricalEventTime(e, h));
    add(k, AMotionEvent_getX(e, i), AMotionEvent_getY(e, i), t);
  }
  if (act == AMOTION_EVENT_ACTION_POINTER_DOWN) multi = true;
  if (act == AMOTION_EVENT_ACTION_POINTER_UP) tr[AMotionEvent_getPointerId(e, idx) & 15].down = false;
  if (act == AMOTION_EVENT_ACTION_UP || act == AMOTION_EVENT_ACTION_CANCEL) {
    Track& k = tr[AMotionEvent_getPointerId(e, 0) & 15];
    if (act == AMOTION_EVENT_ACTION_UP && moved && (opt[0] || !multi) && k.n > 1) {
      int o = k.head;
      for (int i = 1; i < k.n; i++) { int j = (k.head + 32 - i) & 31; if (t - k.t[j] > 80000000) break; o = j; }
      float s = (t - k.t[o]) / 1e9f, lim = 8000 * dp;
      if (s > .004f) {
        vx = std::min(std::max((k.x[k.head] - k.x[o]) / s, -lim), lim);
        vy = std::min(std::max((k.y[k.head] - k.y[o]) / s, -lim), lim);
      }
    }
    if (opt[4] && act == AMOTION_EVENT_ACTION_UP && moved && (opt[0] || !multi) && k.n > 1) {
      float lim = 8000 * dp;
      Track q = k; q.head = (k.head + 31) & 31; q.n--;   // as in AOSP, the lift-off event is not a movement
      bool stopped = t - q.t[q.head] > 40000000;
      vx = stopped ? 0.f : (float)(int)std::min(std::max(lsq2(q, q.x), -lim), lim);
      vy = stopped ? 0.f : (float)(int)std::min(std::max(lsq2(q, q.y), -lim), lim);
      fx = makeFling(vx); fy = makeFling(vy); flingT = t;
    }
    if (act == AMOTION_EVENT_ACTION_UP) release(k.x[k.head], k.y[k.head], t);
    for (auto& q : tr) q.down = false;
  }
  return 1;
}
static void drag(int64_t now) {
  if (!opt[0] && multi) return;   // second finger: scroll gesture is dead until all fingers lift
  int id[2], n = 0;
  for (int i = 0; i < 16 && n < 2; i++) if (tr[i].down) id[n++] = i;
  if (!n) { gesture = 0; lastDy = 0; return; }
  float x, y, x2, y2, d = 0;
  at(tr[id[0]], now - 5000000, x, y);
  if (n == 2) { at(tr[id[1]], now - 5000000, x2, y2); d = std::hypot(x2 - x, y2 - y); x = (x + x2) / 2; y = (y + y2) / 2; }
  int key = 1 + id[0] + (n == 2 ? 100 * (1 + id[1]) : 0);
  bool fresh = key != gesture; gesture = key;
  if (!moved && (n == 2 || std::hypot(x - sx, y - sy) > (opt[2] ? 4 : 8) * dp)) { moved = true; fresh = true; }
  if (moved && !fresh) {
    float dx = x - px0, dy = y - py0;
    if (!opt[0]) scrollY -= dy;
    else {
      if (n == 2 && d > 1 && pdist > 1) zoomAbout(px0, py0, std::min(std::max(zoom * d / pdist, 1.f), 8.f));
      panX += dx; panY += dy;
    }
    jerk += std::fabs(dy - lastDy); jerkN++; lastDy = dy;
  }
  px0 = x; py0 = y; pdist = d;
}
static void rect(float x, float y, float w, float h, float r, float g, float b) {
  int x0 = std::max(0, (int)lroundf(x)), y0 = std::max(0, (int)lroundf(y));
  int x1 = std::min(W, (int)lroundf(x + w)), y1 = std::min(H, (int)lroundf(y + h));
  if (x1 <= x0 || y1 <= y0) return;
  glScissor(x0, H - y1, x1 - x0, y1 - y0); glClearColor(r, g, b, 1); glClear(GL_COLOR_BUFFER_BIT);
}
static void frame(int64_t now) {
  if (app->inputQueue) app->inputPollSource.process(app, &app->inputPollSource);
  eglQuerySurface(dpy, surf, EGL_WIDTH, &W); eglQuerySurface(dpy, surf, EGL_HEIGHT, &H);
  float dt = lastVs ? std::min((now - lastVs) / 1e9f, .05f) : 0;
  static float best = 1;
  if (dt > 0) { best = std::min(best, dt); if (dt > best * 1.5f) drops++; }
  lastVs = now;
  drag(now);
  bool touching = false; for (auto& k : tr) touching |= k.down;
  if (!touching && opt[4]) {
    float t = (now - flingT) / 1e9f, dx = step(fx, t), dy = step(fy, t);
    if (opt[0]) { panX += dx; panY += dy; } else scrollY -= dy;
    if (fx.dur <= 0 && fy.dur <= 0) vx = vy = 0;
  } else if (!touching) {
    if (opt[0]) { panX += vx * dt; panY += vy * dt; } else scrollY -= vy * dt;
    float f = expf(-2.5f * dt); vx *= f; vy *= f;
    if (std::hypot(vx, vy) < 10 * dp) vx = vy = 0;
  }
  if (animT) {
    float p = std::min((now - animT) / 130e6f, 1.f), q = 1 - (1 - p) * (1 - p);
    zoomAbout(afx, afy, animFrom + (animTo - animFrom) * q);
    if (p >= 1) animT = 0;
  }
  clampAll();
  glDisable(GL_SCISSOR_TEST); glClearColor(0, 0, !opt[0] && multi ? .9f : 0, 1); glClear(GL_COLOR_BUFFER_BIT); glEnable(GL_SCISSOR_TEST);
  if (!opt[0]) {
    float rh = 72 * dp;
    for (int i = (int)(scrollY / rh); i < 200 && i * rh - scrollY < H; i++)
      rect(0, i * rh - scrollY, W * (.35f + .6f * ((i * 37) % 100) / 100.f), rh - 3 * dp, .25f + .5f * (i % 2), .5f, i % 10 ? .6f : .1f);
  } else {
    float c = W * zoom / 16, x0 = W / 2.f + panX - 8 * c, y0 = H / 2.f + panY - 8 * c;
    for (int i = 0; i < 256; i++) {
      float v = ((i % 16 + i / 16) & 1) ? .7f : .25f;
      rect(x0 + (i % 16) * c, y0 + (i / 16) * c, c, c, v, v, i % 17 ? v : .1f);
    }
  }
  for (int i = 0; i < 5; i++)
    rect(i * W / 5.f + 6 * dp, 48 * dp, W / 5.f - 12 * dp, 48 * dp, opt[i] ? .1f : .5f, opt[i] ? .75f : .15f, .2f);
  eglSwapBuffers(dpy, surf);
  if (++frames >= 120) {
    LOG("zoom%d resample%d slop4=%d anim%d android%d | drops %d/120 | unevenness %.2f px (n=%d)", opt[0], opt[1], opt[2], opt[3], opt[4], drops, jerkN ? jerk / jerkN : 0.f, jerkN);
    frames = drops = jerkN = 0; jerk = 0;
  }
}
static void onVsync(int64_t ns, void*) {
  posted = false;
  if (surf == EGL_NO_SURFACE) return;
  frame(ns);
  posted = true; AChoreographer_postFrameCallback64(AChoreographer_getInstance(), onVsync, nullptr);
}
static void onCmd(android_app* a, int32_t cmd) {
  if (cmd == APP_CMD_INIT_WINDOW && a->window) {
    if (!ctx) {
      dpy = eglGetDisplay(EGL_DEFAULT_DISPLAY); eglInitialize(dpy, nullptr, nullptr);
      const EGLint ca[] = {EGL_RENDERABLE_TYPE, 0x40, EGL_SURFACE_TYPE, EGL_WINDOW_BIT, EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_NONE};
      EGLint n; eglChooseConfig(dpy, ca, &cfg, 1, &n);
      const EGLint xa[] = {EGL_CONTEXT_CLIENT_VERSION, 3, EGL_NONE};
      ctx = eglCreateContext(dpy, cfg, EGL_NO_CONTEXT, xa);
    }
    ANativeWindow_setFrameRate(a->window, 240.f, ANATIVEWINDOW_FRAME_RATE_COMPATIBILITY_DEFAULT);
    surf = eglCreateWindowSurface(dpy, cfg, a->window, nullptr);
    eglMakeCurrent(dpy, surf, surf, ctx);
    lastVs = 0;
    if (!posted) { posted = true; AChoreographer_postFrameCallback64(AChoreographer_getInstance(), onVsync, nullptr); }
  } else if (cmd == APP_CMD_TERM_WINDOW && surf != EGL_NO_SURFACE) {
    eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
    eglDestroySurface(dpy, surf); surf = EGL_NO_SURFACE;
  }
}
extern "C" void android_main(android_app* a) {
  initSpline();
  app = a; a->onAppCmd = onCmd; a->onInputEvent = onInput;
  int d = AConfiguration_getDensity(a->config);
  if (d > 0 && d < 1000) dp = d / 160.f;
  while (!a->destroyRequested) {
    int ev; android_poll_source* src;
    if (ALooper_pollOnce(-1, nullptr, &ev, (void**)&src) >= 0 && src) src->process(a, src);
  }
}
