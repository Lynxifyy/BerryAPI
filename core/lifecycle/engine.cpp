#include "berry/engine.h"
#if defined(__ANDROID__)
#include <android/log.h>
#define BERRY_PROBE(...) __android_log_print(ANDROID_LOG_INFO, "BerryProbe", __VA_ARGS__)
#else
#define BERRY_PROBE(...) ((void)0)
#endif
#include "berry/client.h"
#include "berry/event.h"
#include "berry/services.h"
#include "berry/session_recorder.h"
#include "berry/replay_service.h"
#include "berry/thread.h"
#include "berry/crash.h"

#include <chrono>
#include <condition_variable>
#include <cstring>
#include <mutex>

namespace {

// A struct equal to defaults but with size + abi_version stamped, so the
// no-arg paths can call the same validated C ABI entry point.
BerryConfigC DefaultConfigC() {
  BerryConfigC cfg{};
  cfg.size = sizeof(cfg);
  cfg.abi_version = BERRY_ABI_VERSION;
  cfg.auto_attach_modules = 1;
  cfg.enable_render = 1;
  cfg.enable_client = 1;
  return cfg;
}

}  // namespace

namespace Berry {

Engine& Engine::Instance() {
  static Engine eng;
  return eng;
}

Engine::Engine()
    : recorder_(std::make_unique<SessionRecorder>()),
      replay_(std::make_unique<ReplayService>()) {}

Engine::~Engine() {
  Detach();
}

void Engine::ApplyConfig(const EngineConfig& cfg) {
  cfg_ = cfg;
  if (cfg.logLevel) {
    if (strcmp(cfg.logLevel, "trace") == 0) Log::SetLevel(LogLevel::Trace);
    else if (strcmp(cfg.logLevel, "debug") == 0) Log::SetLevel(LogLevel::Debug);
    else if (strcmp(cfg.logLevel, "warn") == 0) Log::SetLevel(LogLevel::Warn);
    else if (strcmp(cfg.logLevel, "error") == 0) Log::SetLevel(LogLevel::Error);
    else Log::SetLevel(LogLevel::Info);
  }
  Log::Capture(cfg.captureLog);
}

namespace {
const char* LogLevelNameC(int level) {
  switch (level) {
    case BerryLogTraceC: return "trace";
    case BerryLogDebugC: return "debug";
    case BerryLogInfoC:  return "info";
    case BerryLogWarnC:  return "warn";
    case BerryLogErrorC: return "error";
    default:             return nullptr;
  }
}
}  // namespace

bool Engine::Bootstrap() {
  return Bootstrap(DefaultConfigC());
}

bool Engine::Bootstrap(const BerryConfigC& cfg) {
  if (cfg.abi_version != BERRY_ABI_VERSION) {
    Log::Error("BerryAPI config ABI mismatch: library=%u caller=%u",
               (unsigned)BERRY_ABI_VERSION, (unsigned)cfg.abi_version);
    return false;
  }
  if (cfg.size == 0 || cfg.size < sizeof(cfg)) {
    Log::Error("BerryAPI config too small or empty: got %u bytes, need %zu",
               (unsigned)cfg.size, sizeof(cfg));
    return false;
  }

  EngineConfig internal;
  internal.logLevel = LogLevelNameC(cfg.log_level);
  internal.captureLog = cfg.capture_log != 0;
  internal.autoAttachModules = cfg.auto_attach_modules != 0;
  internal.enableRender = cfg.enable_render != 0;
  internal.enableClient = cfg.enable_client != 0;
  internal.devMode = cfg.dev_mode != 0;
  if (cfg.script_directory) internal.scriptDirectory = cfg.script_directory;
  if (cfg.script_anchor_key) internal.scriptAnchorKey = cfg.script_anchor_key;
  internal.localPlayerId = cfg.local_player_id;
  internal.enableCosmeticSync = cfg.enable_cosmetic_sync != 0;
  if (cfg.sync_verify_key) internal.syncVerifyKey = cfg.sync_verify_key;
  if (cfg.sync_self_id) internal.syncSelfId = cfg.sync_self_id;
  if (cfg.sync_sign_secret) internal.syncSignSecret = cfg.sync_sign_secret;
  internal.syncUseHmac = cfg.sync_use_hmac != 0;
  if (cfg.sync_relay_host) internal.syncRelayHost = cfg.sync_relay_host;
  if (cfg.sync_relay_port != 0) internal.syncRelayPort = cfg.sync_relay_port;
  if (cfg.sync_room) internal.syncRoom = cfg.sync_room;
  if (cfg.sync_room_secret) internal.syncRoomSecret = cfg.sync_room_secret;
  internal.enableVoice = cfg.enable_voice != 0;
  if (cfg.voice_self_id) internal.voiceSelfId = cfg.voice_self_id;
  if (cfg.voice_identity_seed) internal.voiceIdentitySeed = cfg.voice_identity_seed;
  if (cfg.voice_peer_keys) {
    // Comma-separated hex Ed25519 public keys; a malformed entry is skipped so
    // one bad key cannot disable the whole anchor (the rest still verify).
    std::string keys = cfg.voice_peer_keys;
    size_t start = 0;
    while (start <= keys.size()) {
      const size_t comma = keys.find(',', start);
      const size_t end = (comma == std::string::npos) ? keys.size() : comma;
      std::string one = keys.substr(start, end - start);
      // Trim surrounding whitespace so a config file can be spaced.
      size_t b = one.find_first_not_of(" \t\r\n");
      size_t e = one.find_last_not_of(" \t\r\n");
      if (b != std::string::npos) one = one.substr(b, e - b + 1);
      if (!one.empty() && !internal.voiceTrust.AddPublicKeyHex(one)) {
        Log::Warn("engine: voice peer key '%s' is not a 32-byte hex key; skipped",
                  one.c_str());
      }
      if (comma == std::string::npos) break;
      start = comma + 1;
    }
    if (!internal.voiceTrust.publicKeys.empty()) {
      internal.voiceTrust.kind = VoiceTrustAnchor::Kind::Ed25519Keys;
    }
  }
  if (cfg.voice_room_key && cfg.voice_room_key[0] != '\0') {
    if (!internal.voiceTrust.SetRoomKey(cfg.voice_room_key)) {
      Log::Warn("engine: voice room key too short; ignored");
    }
  }
  if (cfg.voice_group) internal.voiceGroup = cfg.voice_group;
  if (cfg.voice_port != 0) internal.voicePort = cfg.voice_port;
  if (cfg.voice_relay_host) internal.voiceRelayHost = cfg.voice_relay_host;
  if (cfg.voice_relay_port != 0) internal.voiceRelayPort = cfg.voice_relay_port;
  if (cfg.voice_room) internal.voiceRoom = cfg.voice_room;
  if (cfg.voice_room_secret) internal.voiceRoomSecret = cfg.voice_room_secret;
  if (cfg.lan_iface) internal.lanIface = cfg.lan_iface;
  if (cfg.script_data_directory) {
    internal.scriptDataDirectory = cfg.script_data_directory;
  }
  if (cfg.cosmetic_pack_directory) {
    internal.cosmeticPackDirectory = cfg.cosmetic_pack_directory;
  }
  if (cfg.cosmetic_asset_directory) {
    internal.cosmeticAssetDirectory = cfg.cosmetic_asset_directory;
  }
  ApplyConfig(internal);
  Log::Info("BerryAPI v%s bootstrapped (abi %u)", BERRY_VERSION_STRING,
            (unsigned)BERRY_ABI_VERSION);

  // Safe mode (improvement 88): install the crash handler and consult the
  // consecutive-startup-crash counter. A prior crash loop forces safe mode, so
  // hooks and scripts stay off until the host clears it. The handler is
  // installed once; the counter is only advisory.
  if (!CrashHandlerInstalled()) {
    InstallCrashHandler({});
  }
  const int priorCrashes = BeginStartup();
  if (priorCrashes >= 2) {
    Log::Warn("BerryAPI: %d consecutive startup crashes; entering safe mode "
              "(hooks and scripts disabled)", priorCrashes);
    ForceSafeMode(true);
  }
  if (SafeModeForced()) {
    internal.autoAttachModules = false;
    internal.enableClient = false;
  }

  // Register core signatures used by module seams. The combat/render/world
  // modules register their own per-version tables; engine here just resolves
  // the local runtime symbol the modules need.
  ResolveCoreSignatures();
  return true;
}

void Engine::ResolveCoreSignatures() {
  // Fail-closed default: until a module registers its per-version signature
  // table AND pins the expected build fingerprint, no signature rule may
  // resolve. An empty expected build permanently closes the table.
  SigCache::Instance().SetExpectedBuild({});
}

bool Engine::Attach() {
  if (attached_.load()) return true;
  Log::Info("BerryAPI attaching…");
  auto backend = Hooks().Backend();
  if (!backend->CanHook()) {
    Log::Error("No usable hook backend (host shim or Dobby). Abort attach.");
    return false;
  }
  // Register the strict modules if nothing has registered them yet.
  if (Modules().Count() == 0 && cfg_.autoAttachModules) {
    for (auto& m : CreateDefaultModules()) {
      if (!Modules().Register(m)) Log::Warn("Failed to register %s", m->Name());
    }
  }
  if (cfg_.autoAttachModules) {
    Modules().AttachAll(*this);
  }
  // Build the client composition root: it owns the client services and the
  // script host. It binds the World/Render/Combat handles the modules just
  // exposed, so it must be built after AttachAll. A client that fails to attach
  // is not fatal to the module set, but the failure is reported.
  if (cfg_.enableClient && !client_) {
    ClientConfig ccfg;
    ccfg.scriptDirectory = cfg_.scriptDirectory;
    ccfg.requireSignature = !cfg_.devMode;
    ccfg.requireSourceHash = !cfg_.devMode;
    // The trust anchor a manifest signature is verified against. An empty key
    // leaves the anchor invalid, which (with requireSignature on) refuses every
    // manifest: the fail-closed default for a build not provisioned with a key.
    if (!cfg_.scriptAnchorKey.empty()) {
      ccfg.anchor = TrustAnchor::Ed25519Key(cfg_.scriptAnchorKey);
    }
    ccfg.localPlayer.raw = cfg_.localPlayerId;
    // The LAN channels are opt-in. The verify key is hex, parsed into the key
    // struct the channel takes; an empty/blank key leaves the channel
    // unconfigured, so Receive fails closed.
    ccfg.enableCosmeticSync = cfg_.enableCosmeticSync;
    if (!cfg_.syncVerifyKey.empty()) {
      ccfg.syncVerifyKey = cfg_.syncUseHmac
          ? CosmeticSyncKey::HmacSecret(cfg_.syncVerifyKey)
          : CosmeticSyncKey::Ed25519PublicKey(cfg_.syncVerifyKey);
    }
    ccfg.syncSelfId = cfg_.syncSelfId;
    ccfg.syncSignSecret = cfg_.syncSignSecret;
    ccfg.syncUseHmac = cfg_.syncUseHmac;
    ccfg.syncRelayHost = cfg_.syncRelayHost;
    ccfg.syncRelayPort = cfg_.syncRelayPort;
    ccfg.syncRoom = cfg_.syncRoom;
    ccfg.syncRoomSecret = cfg_.syncRoomSecret;
    ccfg.enableVoice = cfg_.enableVoice;
    ccfg.voiceSelfId = cfg_.voiceSelfId;
    ccfg.voiceIdentitySeed = cfg_.voiceIdentitySeed;
    ccfg.voiceTrust = cfg_.voiceTrust;
    ccfg.voiceGroup = cfg_.voiceGroup;
    ccfg.voicePort = cfg_.voicePort;
    ccfg.voiceRelayHost = cfg_.voiceRelayHost;
    ccfg.voiceRelayPort = cfg_.voiceRelayPort;
    ccfg.voiceRoom = cfg_.voiceRoom;
    ccfg.voiceRoomSecret = cfg_.voiceRoomSecret;
    ccfg.lanIface = cfg_.lanIface;
    ccfg.scriptDataDirectory = cfg_.scriptDataDirectory;
    ccfg.cosmeticPackDirectory = cfg_.cosmeticPackDirectory;
    ccfg.cosmeticAssetDirectory = cfg_.cosmeticAssetDirectory;
    client_ = std::make_unique<BerryClient>();
    if (!client_->Attach(*this, ccfg)) {
      Log::Error("BerryClient failed to attach; detaching modules");
      client_.reset();
      Modules().DetachAll(*this);
      return false;
    }
  }
  attached_.store(true);
  // A successful attach clears the consecutive-crash counter, so the safe-mode
  // gate only trips on a real crash loop (improvement 88).
  MarkStartupHealthy();
  Log::Info("BerryAPI attached (%zu modules)", Modules().Count());
  return true;
}

void Engine::Detach() {
  if (!attached_.load()) return;
  // Tear the client down first: it owns the script worker and the services that
  // hold the module handles, so it must stop before the modules do.
  if (client_) {
    client_->Detach();
    client_.reset();
  }
  Modules().DetachAll(*this);
  attached_.store(false);
  Log::Info("BerryAPI detached");
}

void Engine::OnGameTick(GameTick tick) {
  ThreadModel::Instance().Enter(ThreadRole::GameTick);
  ThreadModel::Instance().AssertTick();
  currentTick_.store(tick);
  sched_.SetCurrentTick(tick);
  sched_.Tick(tick);
  Modules().TickAll(tick);
  // Published after the modules have run, so a listener sees the tick's world
  // state settled. The combat-state layer uses it to age hit predictions and
  // record hitbox history; it carries the tick number as the payload.
  EventBus::Instance().Emit("berry:tick", &tick, nullptr);
  // The client's script tick runs on its own worker (posted, never inline on
  // this thread), so the game tick never blocks on script code.
  if (client_) client_->Tick(tick);
  ThreadModel::Instance().Leave();
}

void Engine::OnFrame() {
  if (!attached_.load()) return;
  static int fp = 0;
  ThreadModel::Instance().Enter(ThreadRole::Render);
  ThreadModel::Instance().AssertRender();
  frames_.fetch_add(1, std::memory_order_relaxed);
  // The replay mod's frame work: pump the loopback playback server and advance
  // the local review on the frame clock. Both are driven here, so playback and
  // the review work whether or not a script is loaded. The review's own draw
  // goes through the Render module's frame hook (it needs the frame's camera and
  // the renderer), which is the same order every other overlay uses.
  if (replay_) {
    if (fp < 3) Log::Info("OnFrame: before replay");
    replay_->PumpServer();
    const u64 now = NowMs();
    if (lastReplayFrameMs_ != 0 && now > lastReplayFrameMs_) {
      f32 dt = (f32)(now - lastReplayFrameMs_) / 1000.0f;
      if (dt > 0.1f) dt = 0.1f;   // a stall must not fast-forward a review
      replay_->AdvanceReview(dt);
    }
    lastReplayFrameMs_ = now;
  }
  if (fp < 3) Log::Info("OnFrame: after replay");
  // Render module's frame hook gets installed by Berry::Render on Attach.
  // Scripts never run on this thread; only render work + overlay.
  // Bracket the client frame around the hook: open the renderer frame and
  // publish the frame timing first (so a synchronous script read and the
  // governor see this frame), then emit `berry:frame` so every overlay draws
  // into that frame, then present. The frame delta is measured here, so the
  // governor's clock is the real presentation cadence.
  f32 frameMs = 0.0f;
  const u64 now = NowMs();
  if (lastFrameMs_ != 0 && now > lastFrameMs_) {
    frameMs = (f32)(now - lastFrameMs_);
    // A long stall (a breakpoint, a paused client) must not be read as a real
    // frame time by the governor; clamp it to a plausible worst case.
    if (frameMs > 1000.0f) frameMs = 1000.0f;
  }
  lastFrameMs_ = now;
  if (fp < 3) Log::Info("OnFrame: before begin");
  if (client_) client_->BeginFrame(frameMs, client_->screenSize());
  if (fp < 3) Log::Info("OnFrame: after begin");
  EventBus::Instance().Emit("berry:frame", nullptr, nullptr);
  if (fp < 3) Log::Info("OnFrame: after emit");
  if (client_) client_->EndFrame();
  if (fp < 3) { Log::Info("OnFrame: after end"); ++fp; }
  ThreadModel::Instance().Leave();
}

}  // namespace Berry

//----------------------------------------------------------------------------
// Export entry points
//----------------------------------------------------------------------------

// The inject mutex guards the whole lifecycle. The exported entries read it
// too, so a detach on one thread cannot race an attach on another (bug 48).
static std::mutex g_injectMutex;

// Auto-attach coordination. When the ELF constructor schedules an attach on a
// worker thread (so no hook install runs under the loader lock, bug 49), the
// first exported call waits for it to finish, so the observable contract is
// unchanged: once dlopen returns and the host calls BERRY_IsAttached, the
// attach has completed.
static std::mutex g_attachMutex;
static std::condition_variable g_attachCv;
static bool g_attachScheduled = false;
static bool g_attachDone = false;

/// Waits (bounded) for a scheduled auto-attach to complete. A no-op when no
/// auto-attach was scheduled (a host-driven test build).
static void WaitForAutoAttach() {
  std::unique_lock<std::mutex> lk(g_attachMutex);
  if (!g_attachScheduled) return;
  g_attachCv.wait_for(lk, std::chrono::seconds(30),
                      []() { return g_attachDone; });
}

extern "C" {

BERRY_API int BERRY_Inject() {
  // A std::bad_alloc (or any other exception) must not escape a C entry point:
  // that calls std::terminate. Every exported entry catches and reports a
  // failure instead (bug 51).
  try {
    WaitForAutoAttach();
    std::lock_guard<std::mutex> lk(g_injectMutex);
    auto& e = Berry::Engine::Instance();
    if (!e.Bootstrap()) return 0;
    return e.Attach() ? 1 : 0;
  } catch (...) {
    return 0;
  }
}

BERRY_API int BERRY_InjectWithConfig(const BerryConfigC* cfg) {
  try {
    if (!cfg) return BERRY_Inject();   // null config fails safe to defaults
    WaitForAutoAttach();
    std::lock_guard<std::mutex> lk(g_injectMutex);
    auto& e = Berry::Engine::Instance();
    if (!e.Bootstrap(*cfg)) return 0;
    return e.Attach() ? 1 : 0;
  } catch (...) {
    return 0;
  }
}

BERRY_API void BERRY_OnGameTick(std::int64_t tick) {
  try {
    Berry::Engine::Instance().OnGameTick(static_cast<Berry::GameTick>(tick));
  } catch (...) {
    // A script or module fault must not unwind through the game's tick.
  }
}

bool Berry::Engine::PresentPending() {
  if (!client_) return false;
  return client_->PresentPending();
}

BERRY_API void BERRY_PresentPending() {
  try {
    Berry::Engine::Instance().PresentPending();
  } catch (...) {
    // A render fault must not unwind through the game's present.
  }
}

BERRY_API void BERRY_OnFrame() {
  try {
    Berry::Engine::Instance().OnFrame();
  } catch (const std::exception& ex) {
    BERRY_PROBE("OnFrame threw: %s", ex.what());
    // A render fault must not unwind through the game's frame.
  } catch (...) {
    BERRY_PROBE("OnFrame threw: unknown");
    // A render fault must not unwind through the game's frame.
  }
}

BERRY_API int BERRY_ScriptStatus(BerryScriptStatusC* out) {
  if (out == nullptr || out->size != sizeof(BerryScriptStatusC) ||
      out->abi_version != BERRY_ABI_VERSION) {
    return 0;
  }
  out->loaded = 0;
  out->suspended = 0;
  out->name = "";
  out->version = "";
  out->last_error = "";
  out->ticks = 0;
  out->frames = 0;
  try {
    Berry::Engine& engine = Berry::Engine::Instance();
    out->ticks = static_cast<std::uint64_t>(engine.Tick());
    out->frames = static_cast<std::uint64_t>(engine.FrameCount());
    Berry::BerryClient* client = engine.Client();
    if (client == nullptr) return 1;
    if (Berry::LoadedScript* script = client->script()) {
      if (Berry::ScriptHost* host = script->host()) {
        out->loaded = host->loaded() ? 1 : 0;
        out->suspended = host->suspended() ? 1 : 0;
        if (host->lastError().occurred) out->last_error = host->lastError().message.c_str();
      }
      out->name = script->manifest().name.c_str();
      out->version = script->manifest().version.c_str();
    }
    if (!client->lastScriptError().empty()) out->last_error = client->lastScriptError().c_str();
    return 1;
  } catch (...) {
    return 0;
  }
}

BERRY_API int BERRY_ScriptReload() {
  try {
    Berry::BerryClient* client = Berry::Engine::Instance().Client();
    return (client != nullptr && client->ReloadScript()) ? 1 : 0;
  } catch (...) {
    return 0;
  }
}

BERRY_API void BERRY_Detach() {
  try {
    WaitForAutoAttach();
    std::lock_guard<std::mutex> lk(g_injectMutex);
    Berry::Engine::Instance().Detach();
  } catch (...) {
    // Nothing to report through a void entry; swallowing keeps the ABI safe.
  }
}

BERRY_API int BERRY_IsAttached() {
  try {
    WaitForAutoAttach();
    std::lock_guard<std::mutex> lk(g_injectMutex);
    return Berry::Engine::Instance().attached() ? 1 : 0;
  } catch (...) {
    return 0;
  }
}

BERRY_API const char* BERRY_Version() {
  // No allocation, no lock: this must always succeed.
  return BERRY_VERSION_STRING;
}

}  // extern "C"

// Optional ELF constructor — auto-attach when this TU is built into the
// actual shared library (libBerryAPI.so) that gets dlopen'd. Disabled for
// host test binaries where main() drives the lifecycle explicitly.
#if defined(BERRY_BUILD_SHARED) && (defined(__clang__) || defined(__GNUC__))

#include <cstdlib>
#include <thread>

namespace {

// The attach runs on a worker thread so no signature scan, hook install or
// thread creation happens under the dynamic-loader lock (bug 49). The worker
// takes the inject mutex, so it also cannot race an explicit BERRY_Inject
// (bug 48). It signals g_attachCv when done so the first exported call can
// wait for a deterministic result.
void BerryWorkerAttach() {
  {
    try {
      std::lock_guard<std::mutex> lk(g_injectMutex);
      auto& e = Berry::Engine::Instance();
      if (!e.attached()) {
        if (e.Bootstrap()) e.Attach();
      }
    } catch (...) {
      // A failed background attach leaves the library detached; the host can
      // still call BERRY_Inject explicitly.
    }
  }
  {
    std::lock_guard<std::mutex> lk(g_attachMutex);
    g_attachDone = true;
  }
  g_attachCv.notify_all();
}

// Registered with atexit so a process exit (or, where the loader runs
// destructors, a dlclose) detaches cleanly: hooks are removed and threads
// joined before the code they point into is unmapped (bug 50).
void BerryAtExit() {
  try {
    WaitForAutoAttach();
    std::lock_guard<std::mutex> lk(g_injectMutex);
    Berry::Engine::Instance().Detach();
  } catch (...) {
  }
}

}  // namespace

__attribute__((constructor))
static void BerryLibraryInit() {
  // Do NOT attach here; schedule it off the loader lock and record that a
  // caller must wait for it.
  {
    std::lock_guard<std::mutex> lk(g_attachMutex);
    g_attachScheduled = true;
  }
  std::atexit(BerryAtExit);
  std::thread(BerryWorkerAttach).detach();
}

#endif