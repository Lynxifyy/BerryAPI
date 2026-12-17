// Host tests for the live script-host status and the present-boundary flush.
//
// Covers:
//   * ScriptHost's tick/frame counters: on_tick and on_frame are counted, and
//     the other hooks are not.
//   * The render seam's stage/flush split: Present stages without drawing (the
//     tick thread has no GL context) and FlushPending draws exactly once.
//   * The C entries: BERRY_ScriptStatus validates size and ABI before writing
//     and reports "no host" when nothing is attached; BERRY_ScriptReload and
//     BERRY_PresentPending are safe with no engine.
#include "berry/draw.h"
#include "berry/engine.h"
#include "berry/render.h"
#include "berry/render_backend.h"
#include "berry/script.h"

#include <cstdio>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

using namespace Berry;

static int g_fail = 0;
#define CHECK(cond) do { if (!(cond)) { \
  printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); ++g_fail; } } while (0)

namespace {

//----------------------------------------------------------------------------
// Counters
//----------------------------------------------------------------------------

static void TestHostCounters() {
  auto vm = std::unique_ptr<IScriptVm>(CreateLuauVm());
  ScriptHost host("status-test", CapabilitySet(), std::move(vm));
  // Hooks live in the exports table (the chunk's return value); the global
  // table is readonly, so a top-level `function on_tick` would not load.
  const char* src =
      "local M = {}\n"
      "local ticks = 0\n"
      "function M.on_load() end\n"
      "function M.on_tick(t) ticks = ticks + 1 end\n"
      "function M.on_frame() end\n"
      "return M\n";
  ScriptError err;
  CHECK(host.Load(src, "status-test", &err));
  CHECK(host.loaded());
  CHECK(host.Ticks() == 0);
  CHECK(host.Frames() == 0);

  CHECK(host.RunHook(ScriptHooks::OnLoad()) == ScriptStatus::Ok);
  CHECK(host.Ticks() == 0);   // only the ticking hooks are counted

  CHECK(host.RunHook(ScriptHooks::OnTick(), {ScriptValue::Num(1)}) == ScriptStatus::Ok);
  CHECK(host.RunHook(ScriptHooks::OnTick(), {ScriptValue::Num(2)}) == ScriptStatus::Ok);
  CHECK(host.RunHook(ScriptHooks::OnFrame()) == ScriptStatus::Ok);
  CHECK(host.Ticks() == 2);
  CHECK(host.Frames() == 1);

  // A hook the script does not implement never ran, so it is not counted.
  CHECK(host.RunHook("on_event") == ScriptStatus::NoFunction);
  CHECK(host.Ticks() == 2);
  CHECK(host.Frames() == 1);
}

//----------------------------------------------------------------------------
// Stage / flush
//----------------------------------------------------------------------------

class FakeBackend final : public IRenderBackend {
 public:
  bool Init() override { return true; }
  bool Start() override { return true; }
  void Stop() override {}
  void PresentBatch(const DrawBatch&, const Vec2& screenSize) override {
    ++presents;
    lastSize = screenSize;
  }
  bool running() const override { return true; }
  const char* name() const override { return "fake"; }

  int presents = 0;
  Vec2 lastSize;
};

static void TestSeamStagesThenFlushes() {
  FakeBackend backend;
  RenderSeam* seam = CreateBackendSeam(&backend);
  CHECK(seam != nullptr);

  seam->Present({}, {}, {}, {}, Vec2(640, 360));
  // Nothing is drawn on the tick thread: that is the bug this split fixes.
  CHECK(backend.presents == 0);

  seam->FlushPending();
  CHECK(backend.presents == 1);
  CHECK(backend.lastSize.x == 640.0f);
  CHECK(backend.lastSize.y == 360.0f);

  // A second present with nothing staged draws nothing, so a caller may fire
  // the flush every swap without paying for a duplicate batch.
  seam->FlushPending();
  CHECK(backend.presents == 1);

  delete seam;
}

//----------------------------------------------------------------------------
// C entries
//----------------------------------------------------------------------------

static void TestStatusEntriesFailClosed() {
  // A null pointer is refused before anything is read.
  CHECK(BERRY_ScriptStatus(nullptr) == 0);

  BerryScriptStatusC status;
  std::memset(&status, 0, sizeof(status));
  status.size = sizeof(status);
  status.abi_version = 0;   // an ABI that is not ours
  CHECK(BERRY_ScriptStatus(&status) == 0);

  status.size = 1;          // an older, smaller header
  status.abi_version = BERRY_ABI_VERSION;
  CHECK(BERRY_ScriptStatus(&status) == 0);

  // Valid struct, nothing attached: "no host", not a zeroed host that reads as
  // "loaded = false" for a running script.
  status.size = sizeof(status);
  status.abi_version = BERRY_ABI_VERSION;
  CHECK(BERRY_ScriptStatus(&status) == 0);

  CHECK(BERRY_ScriptReload() == 0);
  BERRY_PresentPending();   // no engine, no client: must not crash
}

}  // namespace

int main() {
  TestHostCounters();
  TestSeamStagesThenFlushes();
  TestStatusEntriesFailClosed();
  if (g_fail == 0) printf("test_script_status: ALL OK\n");
  return g_fail == 0 ? 0 : 1;
}
