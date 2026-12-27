# Host auto-attach, the `/tmp` startup counter, and safe mode

This note records why a short-lived **host** process that `dlopen`s
`libBerryAPI.so`, calls `BERRY_LoadCaramelCos`, and exits can appear to hang,
and why the same sequence cannot reproduce on an Android device.

## The host sequence

`libBerryAPI.so` is built with `BERRY_BUILD_SHARED`. That enables the ELF
constructor in `core/lifecycle/engine.cpp`:

* `BerryLibraryInit()` runs under the loader lock, sets `g_attachScheduled`,
  registers `std::atexit(BerryAtExit)`, and starts `BerryWorkerAttach` on a
  **detached** thread.
* `BerryWorkerAttach` takes `g_injectMutex`, bootstraps and attaches the engine,
  then sets `g_attachDone` and notifies `g_attachCv`.
* `BerryAtExit` calls `WaitForAutoAttach()` (bounded at 30 s) and then
  `Detach()` under `g_injectMutex`.

`BERRY_LoadCaramelCos` (`core/modules/cosmetic_c.cpp`) deliberately does **not**
wait for attach: it delegates to `LoadCaramelCosBytes`, which only touches the
process-wide `CosmeticAssetLoader` / `CosmeticAssetStore`. The comment on that
function says the store outlives any one session, and the load is safe before,
during, or after attach.

The hang is in **teardown**, not in the load. A host process that exits while
`BerryWorkerAttach` is still running reaches `BerryAtExit`:
`WaitForAutoAttach` waits up to 30 s for a worker that may be blocked in a
headless attach (network services, script host, or a hook backend that cannot
start), and then `Detach` contends for `g_injectMutex`, which the worker holds.
`dlclose`/process exit also waits for the detached thread's code. With a short
external timeout the process looks hung after the load has already succeeded.
Observed on the cross-check: `bytes=11852 status=0 geometry=1 texture=1` was
printed, then the process sat after the `no render backend` log until
`timeout` killed it.

## Why the host shows a false "safe mode"

`core/lifecycle/crash.cpp` derives both paths from the environment:

```
CounterPath()      = ${TMPDIR:-/tmp}/berry_startup_count
DefaultReportPath()= ${TMPDIR:-/tmp}/berry_crash_report.txt
```

On a host, `/tmp` is shared by every process. Any host binary that links the
library and dies from a handled signal (SIGSEGV/SIGBUS/SIGABRT/SIGILL/SIGFPE/
SIGSYS) increments that one counter. `BeginStartup()` reads it on the next
process start; after two, `ForceSafeMode(true)` logs "entering safe mode". That
is what produced the warning in the cross-check: it was a shared `/tmp` counter
left by earlier host runs, not a property of `BERRY_LoadCaramelCos`.

There is also a real ordering bug in the safe-mode path, independent of the
host: `Engine::Bootstrap` builds `EngineConfig internal`, calls
`ApplyConfig(internal)` (which copies it to `cfg_`), and only **then** runs the
crash-counter block that sets `internal.autoAttachModules = false` and
`internal.enableClient = false`. `Attach()` reads `cfg_.autoAttachModules` and
`cfg_.enableClient`, so the safe-mode override has no effect on the attach. The
log says "hooks and scripts disabled" while the client still attaches. This did
not cause the hang (the client did attach), but it is why safe mode is currently
advisory only. A follow-up should apply the override to `cfg_` (move
`ApplyConfig` after the block, or copy the fields again) and add a test that
safe mode leaves the engine detached without modules.

## Android

The host quirk cannot occur on a device:

* Android has no writable `/tmp` in the app sandbox, and the platform does not
  set `TMPDIR` for an app process. `fopen("/tmp/berry_startup_count", "r")`
  fails, so `BeginStartup()` returns 0 and the consecutive-crash counter can
  never force safe mode. (The same failed path means the crash report is not
  written unless the host supplies `CrashHandlerConfig::reportPath`; that is an
  observability gap, not a safe-mode trigger.)
* The library is loaded once and stays loaded for the app's lifetime. The
  launcher/preloader calls `BERRY_Inject` or `BERRY_IsAttached` (both call
  `WaitForAutoAttach`), and there is no `dlclose`/`atexit` race. `BERRY_LoadCaramelCos`
  is safe to call before attach because it only touches the asset store.
* If a launcher ever sets `TMPDIR` to app-private storage, the counter is then
  per-app: only real startup crashes increment it, which is the intended
  behaviour, not the shared-host false positive.

The safe-mode ordering bug is Android-relevant **only** if the counter can
reach 2, which requires two real startup crashes in the app's private counter
file. It should still be fixed, but it is not a path by which
`BERRY_LoadCaramelCos` can trip safe mode on a device.
