// On-device render backend: a runtime-dlsym GLES/EGL overlay driven by the
// engine frame callback.
//
// Design:
//   * Symbols are resolved at runtime from the current process (RTLD_DEFAULT),
//     so the injected library never links GLES/EGL at build time. On a
//     headless host these lookups fail and Start() reports a clean error.
//   * Geometry is rendered with a minimal immediate-mode GLES2 pipeline: one
//     ortho-projected shader, GL_LINES/GL_TRIANGLES batches rebuilt each
//     frame from the Renderer draw list.
//
// This keeps Berry::Render a strict module: no device GL headers are pulled
// into module.h, and the host harness (no GL) can link everything without
// the backend pulling in egl/gles3 at build time.

#include <atomic>
#include <mutex>
#include "berry/render_backend.h"
#include "berry/logger.h"
#include "berry/types.h"

#include <dlfcn.h>
#include <cstring>
#include <cstdio>
#include <cstdint>

#if defined(BERRY_PLATFORM_ANDROID) && !defined(BERRY_RENDER_BACKEND_NULL)

namespace Berry {

namespace {

//----------------------------------------------------------------------------
// Function-pointer table resolved via dlsym(RTLD_DEFAULT). Only the subset
// needed for the ortho overlay is declared. GLES2-style signatures only;
// Android's ES3 lib exports the superset under the same names.
//----------------------------------------------------------------------------
struct GlProcs {
  void* (*(eglGetProcAddress))(const char*);

  // EGL surface query, used to report the current surface size each frame.
  // Resolved from RTLD_DEFAULT alongside the GL entry points.
  void* (*(eglGetCurrentDisplay))(void);
  void* (*(eglGetCurrentSurface))(int32_t);
  int32_t (*(eglQuerySurface))(void*, void*, int32_t, int32_t*);

  void (*(glGenBuffers))(int32_t, uint32_t*);
  void (*(glBindBuffer))(uint32_t, uint32_t);
  void (*(glBufferData))(uint32_t, intptr_t, const void*, uint32_t);
  void (*(glGenVertexArrays))(int32_t, uint32_t*);
  void (*(glBindVertexArray))(uint32_t);
  void (*(glEnableVertexAttribArray))(uint32_t);
  void (*(glVertexAttribPointer))(uint32_t, int32_t, uint32_t, uint8_t, int32_t, const void*);
  void (*(glUseProgram))(uint32_t);
  void (*(glUniformMatrix4fv))(int32_t, int32_t, uint8_t, const float*);
  void (*(glUniform4f))(int32_t, float, float, float, float);
  void (*(glEnable))(uint32_t);
  void (*(glDisable))(uint32_t);
  void (*(glBlendFunc))(uint32_t, uint32_t);
  void (*(glDrawArrays))(uint32_t, int32_t, int32_t);
  void (*(glDeleteBuffers))(int32_t, const uint32_t*);
  void (*(glDeleteVertexArrays))(int32_t, const uint32_t*);
  void (*(glDeleteProgram))(uint32_t);
  void (*(glShaderSource))(uint32_t, int32_t, const char* const*, const int32_t*);
  void (*(glCompileShader))(uint32_t);
  void (*(glAttachShader))(uint32_t, uint32_t);
  void (*(glLinkProgram))(uint32_t);
  void (*(glGetShaderiv))(uint32_t, uint32_t, int32_t*);
  void (*(glGetShaderInfoLog))(uint32_t, int32_t, int32_t*, char*);
  void (*(glGetProgramiv))(uint32_t, uint32_t, int32_t*);
  void (*(glGetProgramInfoLog))(uint32_t, int32_t, int32_t*, char*);
  void (*(glUniform1i))(int32_t, int32_t);
  void (*(glViewport))(int32_t, int32_t, int32_t, int32_t);
  void (*(glScissor))(int32_t, int32_t, int32_t, int32_t);
  uint32_t (*(glCreateProgram))(void);
  uint32_t (*(glCreateShader))(uint32_t);
  void (*(glDeleteShader))(uint32_t);
  void (*(glBindAttribLocation))(uint32_t, uint32_t, const char*);
  int32_t (*(glGetUniformLocation))(uint32_t, const char*);
  void (*(glGetIntegerv))(uint32_t, int32_t*);
  uint8_t (*(glIsEnabled))(uint32_t);
};

constexpr int32_t  kGlArrayBuffer      = 0x8892;
constexpr uint32_t kGlStaticDraw       = 0x88E4;
constexpr uint32_t kGlFloat            = 0x1406;
constexpr uint32_t kGlUnsignedByte     = 0x1401;
constexpr uint32_t kGlTriangles        = 0x0004;
constexpr uint32_t kGlLines            = 0x0001;
constexpr uint32_t kGlBlend            = 0x0BE2;
constexpr uint32_t kGlOneMinusSrcAlpha = 0x0303;
constexpr uint32_t kGlSrcAlpha         = 0x0302;
constexpr uint32_t kGlCompileStatus    = 0x8B81;
constexpr uint32_t kGlLinkStatus       = 0x8B82;
constexpr uint32_t kGlVertexShader     = 0x8B31;
constexpr uint32_t kGlFragmentShader   = 0x8B30;

// Overlay state saved before a present and restored afterwards.
constexpr uint32_t kGlViewport          = 0x0BA2;
constexpr uint32_t kGlCurrentProgram    = 0x8B8D;
constexpr uint32_t kGlVertexArrayBinding = 0x85B5;
constexpr uint32_t kGlBlendSrcRgb       = 0x80C9;
constexpr uint32_t kGlBlendDstRgb       = 0x80CA;
// Tests that clip or discard an overlay drawn after the engine's own pass: a
// scissor box or a depth buffer left over from the 3D pass hides most of a HUD
// quad (the "thin band at the left edge" defect), so each is switched off for
// the present and put back afterwards.
constexpr uint32_t kGlScissorTest       = 0x0C11;
constexpr uint32_t kGlScissorBox        = 0x0C10;
constexpr uint32_t kGlDepthTest         = 0x0B71;
constexpr uint32_t kGlCullFace          = 0x0B44;
constexpr uint32_t kGlStencilTest       = 0x0B90;

// EGL enums for SurfaceSize(). EGL_DRAW = 0x3059, EGL_WIDTH = 0x3057,
// EGL_HEIGHT = 0x3056.
constexpr int32_t kEglDraw   = 0x3059;
constexpr int32_t kEglWidth  = 0x3057;
constexpr int32_t kEglHeight = 0x3056;

const char* g_vertexSrc =
    "attribute vec2 aPos;\n"
    "attribute vec4 aColor;\n"
    "uniform mat4 uProj;\n"
    "varying vec4 vColor;\n"
    "void main() {\n"
    "  vColor = aColor;\n"
    "  gl_Position = uProj * vec4(aPos, 0.0, 1.0);\n"
    "}\n";
const char* g_fragmentSrc =
    "precision mediump float;\n"
    "varying vec4 vColor;\n"
    "void main() {\n"
    "  gl_FragColor = vColor;\n"
    "}\n";

//----------------------------------------------------------------------------
// A tiny orthographic projection mapping pixel coords [0..w]x[h..0] to NDC.
//----------------------------------------------------------------------------
inline void Ortho(float* m, float w, float h) {
  m[0] = 2.0f / w;  m[4] = 0;         m[8]  = 0; m[12] = -1.0f;
  m[1] = 0;         m[5] = -2.0f / h; m[9]  = 0; m[13] = 1.0f;
  m[2] = 0;         m[6] = 0;         m[10] = 1; m[14] = 0;
  m[3] = 0;         m[7] = 0;         m[11] = 0; m[15] = 1;
}

//----------------------------------------------------------------------------
// GLES overlay backend.
//----------------------------------------------------------------------------
class GlesOverlayBackend final : public IRenderBackend {
 public:
  GlesOverlayBackend() = default;
  ~GlesOverlayBackend() override { Stop(); }

  bool Init() override {
    std::memset(&gl_, 0, sizeof(gl_));
    gl_.eglGetProcAddress =
        (void* (*)(const char*))dlsym(RTLD_DEFAULT, "eglGetProcAddress");
    if (!gl_.eglGetProcAddress) {
      // Android loads libEGL into the app's linker namespace, where RTLD_DEFAULT cannot see it.
      // Resolve it through an explicit handle instead of treating the host as headless.
      egl_ = dlopen("libEGL.so", RTLD_NOW | RTLD_GLOBAL);
      if (egl_ != nullptr) {
        gl_.eglGetProcAddress = (void* (*)(const char*))dlsym(egl_, "eglGetProcAddress");
      }
    }
    if (!gl_.eglGetProcAddress) {
      Log::Warn("GlesBackend: no eglGetProcAddress (headless?) — overlay off");
      return false;
    }
    if (gles_ == nullptr) {
      // Core GLES entry points live in libGLESv2/3, not in the eglGetProcAddress extension table.
      gles_ = dlopen("libGLESv2.so", RTLD_NOW | RTLD_GLOBAL);
      if (gles_ == nullptr) gles_ = dlopen("libGLESv3.so", RTLD_NOW | RTLD_GLOBAL);
    }
    Load("eglGetCurrentDisplay", &gl_.eglGetCurrentDisplay);
    Load("eglGetCurrentSurface", &gl_.eglGetCurrentSurface);
    Load("eglQuerySurface", &gl_.eglQuerySurface);
    Load("glGenBuffers",   &gl_.glGenBuffers);
    Load("glBindBuffer",   &gl_.glBindBuffer);
    Load("glBufferData",   &gl_.glBufferData);
    Load("glGenVertexArrays", &gl_.glGenVertexArrays);
    Load("glBindVertexArray", &gl_.glBindVertexArray);
    Load("glEnableVertexAttribArray", &gl_.glEnableVertexAttribArray);
    Load("glVertexAttribPointer", &gl_.glVertexAttribPointer);
    Load("glUseProgram",   &gl_.glUseProgram);
    Load("glUniformMatrix4fv", &gl_.glUniformMatrix4fv);
    Load("glUniform4f",    &gl_.glUniform4f);
    Load("glEnable",       &gl_.glEnable);
    Load("glDisable",      &gl_.glDisable);
    Load("glBlendFunc",    &gl_.glBlendFunc);
    Load("glDrawArrays",   &gl_.glDrawArrays);
    Load("glDeleteBuffers",&gl_.glDeleteBuffers);
    Load("glDeleteVertexArrays", &gl_.glDeleteVertexArrays);
    Load("glDeleteProgram",&gl_.glDeleteProgram);
    Load("glShaderSource", &gl_.glShaderSource);
    Load("glCompileShader",&gl_.glCompileShader);
    Load("glAttachShader", &gl_.glAttachShader);
    Load("glLinkProgram",  &gl_.glLinkProgram);
    Load("glGetShaderiv",  &gl_.glGetShaderiv);
    Load("glGetShaderInfoLog", &gl_.glGetShaderInfoLog);
    Load("glGetProgramiv", &gl_.glGetProgramiv);
    Load("glGetProgramInfoLog", &gl_.glGetProgramInfoLog);
    Load("glUniform1i",    &gl_.glUniform1i);
    Load("glViewport",     &gl_.glViewport);
    Load("glScissor",      &gl_.glScissor);
    Load("glCreateProgram",&gl_.glCreateProgram);
    Load("glCreateShader", &gl_.glCreateShader);
    Load("glDeleteShader", &gl_.glDeleteShader);
    Load("glBindAttribLocation", &gl_.glBindAttribLocation);
    Load("glGetUniformLocation", &gl_.glGetUniformLocation);
    Load("glGetIntegerv",  &gl_.glGetIntegerv);
    Load("glIsEnabled",    &gl_.glIsEnabled);

    if (!gl_.glShaderSource || !gl_.glGenBuffers || !gl_.glDrawArrays) {
      Log::Warn("GlesBackend: partial GLES2 symbols — overlay disabled");
      return false;
    }
    // Start() creates and binds a VAO unconditionally, so all three VAO entry
    // points must exist before the backend is allowed to run.
    if (!gl_.glGenVertexArrays || !gl_.glBindVertexArray ||
        !gl_.glDeleteVertexArrays) {
      Log::Warn("GlesBackend: no vertex-array objects — overlay disabled");
      return false;
    }
    return true;
  }

  bool Start() override {
    if (!running_) {
      if (!Init()) return false;
      // Start() runs when the client is built (the host's tick thread), where no EGL context is
      // current. Create the GL objects lazily on the first PresentBatch, on the render thread.
      running_ = true;
    }
    return running_;
  }

  void Stop() override {
    if (!running_) return;
    if (program_) gl_.glDeleteProgram(program_);
    if (vbo_) gl_.glDeleteBuffers(1, &vbo_);
    if (vao_) gl_.glDeleteVertexArrays(1, &vao_);
    vbo_ = vao_ = program_ = 0;
    running_ = false;
  }

  bool running() const override { return running_; }
  const char* name() const override { return "GLES-overlay"; }

  /// The dynamic-resolution scale. The overlay is drawn into a viewport of
  /// `screenSize * scale` physical pixels with the ortho projection still over
  /// the full logical screen, so fewer pixels are shaded and the embedder's
  /// compositor upscales the result. Clamped to (0, 1]; 1.0 is native.
  void SetRenderScale(f32 scale) override {
    renderScale_ = (scale > 0.0f && scale <= 1.0f) ? scale : 1.0f;
  }

  /// Query the current EGL draw surface's size. Returns (0,0) when there is no
  /// current surface or the EGL entry points are unavailable, so the client
  /// skips the frame rather than drawing at a bogus scale.
  Vec2 SurfaceSize() const override {
    if (!gl_.eglGetCurrentDisplay || !gl_.eglGetCurrentSurface ||
        !gl_.eglQuerySurface) {
      return CachedSize();
    }
    void* dpy = gl_.eglGetCurrentDisplay();
    void* surf = gl_.eglGetCurrentSurface(kEglDraw);
    if (!dpy || !surf) return CachedSize();
    int32_t w = 0, h = 0;
    if (!gl_.eglQuerySurface(dpy, surf, kEglWidth, &w)) return CachedSize();
    if (!gl_.eglQuerySurface(dpy, surf, kEglHeight, &h)) return CachedSize();
    if (w <= 0 || h <= 0) return CachedSize();
    cachedW_.store(w, std::memory_order_relaxed);
    cachedH_.store(h, std::memory_order_relaxed);
    return Vec2((f32)w, (f32)h);
  }

  /// Uploads the frame's coalesced geometry and issues the two draw calls.
  /// Triangles first (fills), then lines (strokes), both from the same vertex
  /// format and the same program, so a frame costs two `glDrawArrays` calls no
  /// matter how many primitives the script queued.
  Vec2 CachedSize() const {
    const int32_t w = cachedW_.load(std::memory_order_relaxed);
    const int32_t h = cachedH_.load(std::memory_order_relaxed);
    return (w > 0 && h > 0) ? Vec2((f32)w, (f32)h) : Vec2(0, 0);
  }

  void PresentBatch(const DrawBatch& batch, const Vec2& screenSize) override {
    (void)SurfaceSize();  // refresh the cache while the context is current
    if (!running_ || !EnsureProgram()) return;
    if (vbo_ == 0) gl_.glGenBuffers(1, &vbo_);
    if (vao_ == 0) gl_.glGenVertexArrays(1, &vao_);

    // Save the engine's GL state before changing it. The overlay draws into the
    // engine's current framebuffer, so every value it overwrites must be put
    // back or the engine's next draw inherits the overlay's viewport/program.
    int32_t prevViewport[4] = {0, 0, 0, 0};
    int32_t prevScissor[4] = {0, 0, 0, 0};
    int32_t prevProgram = 0, prevVao = 0;
    int32_t prevBlendSrc = (int32_t)kGlSrcAlpha, prevBlendDst = (int32_t)kGlOneMinusSrcAlpha;
    bool hadBlend = false, hadScissor = false, hadDepth = false;
    bool hadCull = false, hadStencil = false;
    if (gl_.glGetIntegerv) {
      gl_.glGetIntegerv(kGlViewport, prevViewport);
      gl_.glGetIntegerv(kGlScissorBox, prevScissor);
      gl_.glGetIntegerv(kGlCurrentProgram, &prevProgram);
      gl_.glGetIntegerv(kGlVertexArrayBinding, &prevVao);
      gl_.glGetIntegerv(kGlBlendSrcRgb, &prevBlendSrc);
      gl_.glGetIntegerv(kGlBlendDstRgb, &prevBlendDst);
    }
    if (gl_.glIsEnabled) {
      hadBlend = gl_.glIsEnabled(kGlBlend) != 0;
      hadScissor = gl_.glIsEnabled(kGlScissorTest) != 0;
      hadDepth = gl_.glIsEnabled(kGlDepthTest) != 0;
      hadCull = gl_.glIsEnabled(kGlCullFace) != 0;
      hadStencil = gl_.glIsEnabled(kGlStencilTest) != 0;
    }

    if (screenSize.x > 0 && screenSize.y > 0) {
      const int32_t vw = (int32_t)(screenSize.x * renderScale_);
      const int32_t vh = (int32_t)(screenSize.y * renderScale_);
      gl_.glViewport(0, 0, vw > 0 ? vw : 1, vh > 0 ? vh : 1);
      Ortho(proj_, screenSize.x, screenSize.y);
    }
    // The overlay is 2D screen geometry: nothing from the 3D pass may clip or
    // discard it. Each test is restored below.
    gl_.glDisable(kGlScissorTest);
    gl_.glDisable(kGlDepthTest);
    gl_.glDisable(kGlCullFace);
    gl_.glDisable(kGlStencilTest);
    gl_.glUseProgram(program_);
    gl_.glUniformMatrix4fv(projLoc_, 1, 0, proj_);
    gl_.glEnable(kGlBlend);
    gl_.glBlendFunc(kGlSrcAlpha, kGlOneMinusSrcAlpha);
    gl_.glBindVertexArray(vao_);

    if (!batch.triangles.empty()) {
      Upload(batch.triangles);
      gl_.glDrawArrays(kGlTriangles, 0, (int32_t)batch.triangles.size());
    }
    if (!batch.lines.empty()) {
      Upload(batch.lines);
      gl_.glDrawArrays(kGlLines, 0, (int32_t)batch.lines.size());
    }

    // Restore the engine's state.
    if (gl_.glGetIntegerv) {
      gl_.glViewport(prevViewport[0], prevViewport[1], prevViewport[2],
                     prevViewport[3]);
      gl_.glUseProgram((uint32_t)prevProgram);
      gl_.glBindVertexArray((uint32_t)prevVao);
      gl_.glBlendFunc((uint32_t)prevBlendSrc, (uint32_t)prevBlendDst);
    }
    if (gl_.glGetIntegerv) gl_.glScissor(prevScissor[0], prevScissor[1], prevScissor[2],
                                         prevScissor[3]);
    if (!hadBlend) gl_.glDisable(kGlBlend);
    if (hadScissor) gl_.glEnable(kGlScissorTest);
    if (hadDepth) gl_.glEnable(kGlDepthTest);
    if (hadCull) gl_.glEnable(kGlCullFace);
    if (hadStencil) gl_.glEnable(kGlStencilTest);
  }

 private:
  /// Uploads one vertex stream into the shared VBO and re-points the
  /// attributes at it. The stream is interleaved (x, y, r, g, b, a), so the
  /// stride is 6 floats and the colour attribute starts at offset 2.
  void Upload(const std::vector<PipelineVertex>& verts) {
    gl_.glBindBuffer(kGlArrayBuffer, vbo_);
    gl_.glBufferData(kGlArrayBuffer, (intptr_t)(verts.size() * sizeof(PipelineVertex)),
                     verts.data(), kGlStaticDraw);
    const int32_t stride = (int32_t)sizeof(PipelineVertex);
    gl_.glEnableVertexAttribArray(0);
    gl_.glVertexAttribPointer(0, 2, kGlFloat, 0, stride, (const void*)0);
    gl_.glEnableVertexAttribArray(1);
    gl_.glVertexAttribPointer(1, 4, kGlFloat, 0, stride,
                              (const void*)(2 * sizeof(float)));
  }

  /// Builds the shader program on first use. Deferred out of Start() so the
  /// context is current when it runs.
  bool EnsureProgram() {
    if (program_) return true;
    const uint32_t vs = Compile(kGlVertexShader, g_vertexSrc);
    if (!vs) return false;
    const uint32_t fs = Compile(kGlFragmentShader, g_fragmentSrc);
    if (!fs) {
      gl_.glDeleteShader(vs);
      return false;
    }
    program_ = gl_.glCreateProgram ? gl_.glCreateProgram() : 0;
    if (!program_) {
      gl_.glDeleteShader(vs);
      gl_.glDeleteShader(fs);
      return false;
    }
    gl_.glAttachShader(program_, vs);
    gl_.glAttachShader(program_, fs);
    gl_.glBindAttribLocation(program_, 0, "aPos");
    gl_.glBindAttribLocation(program_, 1, "aColor");
    gl_.glLinkProgram(program_);
    // The program keeps its own reference; delete the shader objects now.
    gl_.glDeleteShader(vs);
    gl_.glDeleteShader(fs);
    int32_t ok = 0;
    gl_.glGetProgramiv(program_, kGlLinkStatus, &ok);
    if (!ok) {
      Log::Warn("GlesBackend: program link failed");
      gl_.glDeleteProgram(program_);
      program_ = 0;
      return false;
    }
    projLoc_ = gl_.glGetUniformLocation(program_, "uProj");
    return true;
  }

  uint32_t Compile(uint32_t type, const char* src) {
    if (!gl_.glCreateShader) return 0;
    const uint32_t sh = gl_.glCreateShader(type);
    if (!sh) return 0;
    gl_.glShaderSource(sh, 1, &src, nullptr);
    gl_.glCompileShader(sh);
    int32_t ok = 0;
    gl_.glGetShaderiv(sh, kGlCompileStatus, &ok);
    if (!ok) {
      char log[256] = {0};
      if (gl_.glGetShaderInfoLog) gl_.glGetShaderInfoLog(sh, sizeof(log) - 1, nullptr, log);
      Log::Warn("GlesBackend: shader compile failed: %s", log);
      gl_.glDeleteShader(sh);
      return 0;
    }
    return sh;
  }

  template <typename Fn>
  void Load(const char* name, Fn* out) {
    void* p = dlsym(RTLD_DEFAULT, name);
    if (p == nullptr && gl_.eglGetProcAddress != nullptr) p = gl_.eglGetProcAddress(name);
    if (p == nullptr && egl_ != nullptr) p = dlsym(egl_, name);
    if (p == nullptr && gles_ != nullptr) p = dlsym(gles_, name);
    if (p) std::memcpy(out, &p, sizeof(p));
  }

  GlProcs gl_{};
  void* egl_ = nullptr;
  void* gles_ = nullptr;
  uint32_t vbo_ = 0, vao_ = 0, program_ = 0;
  int32_t projLoc_ = -1;
  float proj_[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
  bool running_ = false;
  f32 renderScale_ = 1.0f;
  // The tick thread has no current EGL context, so it cannot query the surface.
  // PresentBatch runs with the context current; it refreshes this cache, which
  // screenSize() then reads instead of falling back to (0,0).
  mutable std::atomic<int32_t> cachedW_{0};
  mutable std::atomic<int32_t> cachedH_{0};
};

}  // namespace

IRenderBackend* CreateRenderBackend() { return new GlesOverlayBackend(); }

}  // namespace Berry

#else
// Host / non-Android builds: the backend is a null stub.
#include "berry/render_backend.h"

namespace Berry {

class NullRenderBackend final : public IRenderBackend {
 public:
  bool Init() override { return false; }
  bool Start() override { return false; }
  void Stop() override {}
  void PresentBatch(const DrawBatch&, const Vec2&) override {}
  bool running() const override { return false; }
  const char* name() const override { return "null"; }
};

IRenderBackend* CreateRenderBackend() { return new NullRenderBackend(); }

}  // namespace Berry

#endif

//----------------------------------------------------------------------------
// The seam that turns a frame's primitives into one backend batch. It lives
// outside the platform guard: the host tests use it too, so the batch path is
// the same code on both.
//----------------------------------------------------------------------------
namespace Berry {
namespace {

class BackendSeam final : public RenderSeam {
 public:
  explicit BackendSeam(IRenderBackend* backend) : backend_(backend) {}

  void Present(const std::vector<Line2D>& lines,
               const std::vector<Text2D>& texts,
               const std::vector<Rect2D>& rects,
               const std::vector<Circle2D>& circles,
               const Vec2& screenSize) override {
    (void)texts;   // text is rasterised by the backend's own glyph path
    if (!backend_) return;
    // The tick thread that calls this has no current EGL context, so the batch
    // is staged here and presented by FlushPending() from the render thread's
    // present boundary, where the context is current.
    std::lock_guard<std::mutex> lk(mutex_);
    BatchBuilder::Build(lines, rects, circles, &batch_);
    pendingSize_ = screenSize;
    hasPending_ = true;
  }

  bool FlushPending() override {
    if (!backend_) return false;
    // Refresh the surface-size cache every swap, even with no batch pending: the
    // tick thread has no current context, and a 0x0 screen culls every rect
    // before it ever reaches this seam.
    (void)backend_->SurfaceSize();
    DrawBatch batch;
    Vec2 size;
    {
      std::lock_guard<std::mutex> lk(mutex_);
      if (!hasPending_) return false;
      batch = batch_;
      size = pendingSize_;
      hasPending_ = false;
    }
    if (!backend_) return false;
    if (size.x <= 0 || size.y <= 0) size = backend_->SurfaceSize();
    backend_->PresentBatch(batch, size);
    return true;
  }

  void SetRenderScale(f32 scale) override {
    if (backend_) backend_->SetRenderScale(scale);
  }

 private:
  IRenderBackend* backend_ = nullptr;
  std::mutex mutex_;
  DrawBatch batch_;
  Vec2 pendingSize_{0, 0};
  bool hasPending_ = false;
};

}  // namespace

RenderSeam* CreateBackendSeam(IRenderBackend* backend) {
  if (!backend) return nullptr;
  return new BackendSeam(backend);
}

}  // namespace Berry
