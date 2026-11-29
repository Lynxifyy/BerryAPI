# Audit verification: BerryAPI-main

This document records what was verified against the repository, what was fixed,
and which suggested fixes in the audit report were **not** applied because they
were wrong or incomplete. It is intentionally narrower than the original report:
only claims checked in this tree are marked verified.

## Method

* Read the cited files at the current revision.
* Reproduced each structural claim (state mutation, lock coverage, call order,
  ownership) before editing.
* Built and ran the affected suites after each change; the full `make test` run
  is recorded at the end.
* Treated the report's proposed code as a hypothesis, not a patch. Several
  proposals would have introduced a new bug.

## Verdict table

| # | Claim | Verdict | What was actually wrong | Fix |
| --- | --- | --- | --- | --- |
| 1.1 | `cosmetic_gles.cpp` corrupts game GL state, leaks shaders | **Verified** | Saved no program/buffer/texture/blend/depth/cull state; leaked `vs`/`fs`; no VAO isolation | Saves and restores program, array/element buffers, active texture and its 2D binding, blend enable + factors, depth test + mask, cull face; uses its own VAO when available; deletes shaders after link and on every failure path |
| 1.2 | `render_backend.cpp` overwrites viewport/program/VAO, leaks shaders | **Verified** | Same class of state leak; shader objects never deleted | Saves/restores viewport (4 ints), current program, VAO binding, blend factors and blend enable; deletes shaders after link and on failure |
| 1.3 | `ws_client.cpp` data race on `Conn::inbox` | **Verified, with a correction** | `inbox`, `error` and the `Pump` size bookkeeping were unsynchronised. `open` was **already** `std::atomic<bool>`, contrary to the report's framing | Adds `stateMutex`; locks `OnMessage`, `OnClose`, `Poll`, `Pending`, `LastError` and both `Pump` reads; moves the front message out instead of copying |
| 1.4 | `crash.cpp` calls async-signal-unsafe functions | **Verified** | `CounterPath()` did `getenv` + `std::string`; `Log::LastMessage()` locked and allocated; `snprintf` was used in the handler | Freezes both paths with `memcpy` at install; adds `Log::CopyLastMessageSignalSafe` (fixed buffer + atomic length) ; replaces `snprintf` with fixed-buffer decimal/hex writers; retries `EINTR` |
| 1.5 | `tls.cpp` misses Android 14+ CA path and latches failure | **Partly verified** | The APEX path was missing. The "permanent latch before `SetCaDirectory`" claim is wrong: `SetCaDirectory` calls `ResetTrustStore`. The real defect is that a transient failure (store not mounted yet) is never retried | Adds `/apex/com.android.conscrypt/cacerts` and, on Android, loads both APEX and system stores; retries a failed load up to 3 times and rebuilds a clean chain; success still latches |
| 1.6 | `backend_dobby.cpp` unsynchronised backend swap | **Verified** | `delete backend_` ran without the backend mutex and with no check for live hooks | Takes `backendMutex_` and **refuses** the swap while `ActiveCount() != 0`; deleting the backend would otherwise orphan every installed trampoline |
| 1.7 | `luau_vm.cpp` leaves `inCall_ = true` after completion | **Verified** | `Categorize` does clear `inCall_` on a terminal status, then `Resume` unconditionally sets it back to `true` | `Step` clears `inCall_` after reporting a terminal status. `Resume` still sets it so the host's `Drive(Running)` loop can read that status exactly once |
| 1.8 | `client.cpp` unbounded tick queue; one script only | **Queue: verified. Script count: true but out of scope** | `Tick` posted one lambda per game tick with no in-flight guard. `BerryClient` owns one `script_` | Coalesces to the newest tick and drains in a loop on the worker, with an atomic in-flight/queued handshake. Multi-script ownership is documented as a separate change, not patched here |

## Suggested fixes that were rejected or corrected

### 1.7 — `inCall_ = (st == Yielded)` would break the host

The report proposed, inside `Resume`:

```cpp
const ScriptStatus st = Categorize(rawResume);
inCall_ = (st == ScriptStatus::Yielded);
```

That looks right in isolation and is wrong in this host. `ScriptHost::Drive`
is entered as `Drive(ScriptStatus::Running, ...)` after a resume and immediately
checks `if (!vm_->inCall()) break;`. Clearing the flag inside `Resume` makes the
loop break before calling `Step`, so a successfully completed resume is reported
as `Error` (`st` stays `Running` and is mapped to `Error`). The flag must stay
set for exactly one `Step`, which is where the terminal status is read; `Step`
then clears it. Tests cover both a terminal resume and a yielded one.

### 1.6 — lock-then-delete still orphans patches

The report proposed:

```cpp
std::lock_guard<std::mutex> lk(mutex_);
delete backend_;
backend_ = new DobbyBackend();
```

The mutex makes the pointer swap well-defined but does not make the deletion
safe: `DobbyBackend::active_` is the only record of installed trampolines, so
deleting it with live hooks leaks every install and makes `Uninstall`
impossible. The fixed code refuses the swap while `ActiveCount() != 0` and logs
why. A caller that wants a different backend must uninstall first.

### 1.5 — retrying forever is a CPU denial of service

The report proposed `if (g_caLoaded && g_caOk) return true;`, which retries on
every `Connect` for the lifetime of the process when the CA store is permanently
unreadable, and re-parses a directory each time. The fix keeps retries but bounds
them at three and latches success. It also rebuilds the chain before a retry so a
partial parse cannot accumulate anchors.

### 1.4 — a fixed buffer alone is not a signal-safe snapshot

The report proposed a `g_lastLogAtomicBuf` copied by the handler. Copying a
shared buffer in a signal handler still races a writer, and the report kept
`snprintf` in the crash path. The implemented path publishes a fixed snapshot
from the logger (bytes first, then an atomic length with release semantics) and
uses only `open`/`read`/`lseek`/`ftruncate`/`write`/`close` plus hand-written
integer formatting in the handler.

### 1.1 / 1.2 — the proposed GL restore is incomplete

The reports saved program, buffers and a viewport, but not:

* the enabled blend/depth/cull bits (the original code enables/disables them),
* the blend *factors* (the original changes `glBlendFunc`),
* the depth write mask (the original changes `glDepthMask`),
* the active texture and its 2D binding (the original binds a texture),
* the vertex-array binding (the original can change attribute state).

The fixes save all of those. They also delete shader objects after a successful
link **and** on every early-return failure path; deleting only after a successful
link still leaks on a compile or program-creation failure.

### 1.3 — locking only `Poll` is not enough

The report added a mutex around `Poll`'s read but not around `Pending`,
`LastError`, `OnClose`'s `error` write, or `Pump`'s `inbox.size()` bookkeeping.
Those are the other readers and writers of the same state. The implemented fix
covers every access, and keeps `open` atomic rather than moving it under the
mutex.

### 1.8 — the proposed multi-script patch does not compile against this host

The report's snippet refers to `scripts_`, which does not exist, and posts
`RunTickOnWorker(tick)` directly. `RunTickOnWorker` uses the single `script_`
member, so the snippet would either not build or still run one script. The
coalescing part is real and is fixed; multi-script ownership needs a separate
design (see `docs/FLARIAL.md`).

## Claim that was already false

**"`Categorize(rawResume)` does not clear `inCall_`."** It does:
`Categorize` sets `inCall_ = false` on every terminal branch
(`luau_vm.cpp`, the `memoryDenied_`/error/OK paths all fall through to the same
assignment). The bug is the unconditional `inCall_ = true` after the call, not a
missing clear inside `Categorize`. The verdict is unchanged; the explanation in
the report was inverted.

## Additional observations, not fixed here

These are design changes, not defects, and are tracked in `docs/FLARIAL.md`:

* `BerryClient` runs one script; a multi-script host needs per-script VMs,
  capability sets, consent and fault isolation.
* There is no command registry or key-event dispatch in the IDL. Keybind
  *settings* exist (`Mod.add_keybind`), but nothing delivers a key edge to a
  script.
* Packet access is deliberately metadata-only. Payload and cancellation hooks
  would contradict the documented no-injection posture; a non-cancellable
  metadata event is the safe version.
* `docs/CAPE.md` covers the new default cape behaviour and its Molang mapping.

## Verification

Baseline before edits: `make test` green.

After edits:

```
make idl                       # regenerated header, Luau, TS, Python, docs, schema
make idl-check                 # generator self-test + golden test + drift check
make test                      # all host suites + tools + dlopen ABI + samples
```

The final `make test` run builds the full library and runs every suite. The
focused suites below were also run directly while iterating:

```
./build/test_test_cosmetic        # ALL OK
./build/test_test_api_bindings    # ALL OK
./build/test_test_script          # ALL OK
./build/test_test_logger          # ALL OK
./build/test_test_crash           # ALL OK
./build/test_test_client_lan      # ALL OK
```

`make test-sanitize` itself was not run in full. The sanitizer builds of the
suites that exercise the changed code were built and run directly:

```
ASAN_OPTIONS=detect_leaks=1 UBSAN_OPTIONS=print_stacktrace=1 \
  ./build/san/test_test_cosmetic   # ALL OK
  ./build/san/test_test_logger     # ALL OK
  ./build/san/test_test_crash      # ALL OK
  ./build/san/test_test_net        # ALL OK
```

The rest of the sanitizer suite should still be run before release, because the
GL path is host-stubbed and the crash handler cannot be exercised by a normal
unit test.
