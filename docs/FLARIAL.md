# BerryAPI vs Flarial scripting

This is a capability comparison, not a benchmark. BerryAPI rows were checked
against this repository. Flarial rows were checked against
[`flarialmc/scripting-wiki`](https://github.com/flarialmc/scripting-wiki) on
2026-11-28: `api/script.md`, `api/client/client.md`, `api/client/network.md`,
`api/gui/settings.md`, and the `autocomplete/` tree. Flarial behaviour not
visible in those files is marked "not verified here" rather than guessed.

## Matrix

| Capability | Flarial (public wiki) | BerryAPI (this repo) | Verdict |
| --- | --- | --- | --- |
| Module metadata | `name`, `description`, `author`, `debug` globals | `Mod.create(name, description)`, `Mod.set_meta` | parity |
| Enable/disable | `onEnable`, `onDisable` | `Mod.set_enabled`, `Mod.enabled`; reload hooks | parity |
| Typed settings | `settings.addToggle`, `addSlider`, `addButton`, `addHeader` | `Mod.add_toggle/slider/select/keybind/text/button`, `Mod.get` | Berry wider (select/text/typed validation) |
| Settings UI | rendered by Flarial ClickGUI | `Mod` overlay plus `Ui` immediate mode; `Hud` retained mode | Berry exposes both models |
| Chat commands | `execute(args)`, `aliases` | **no command registry in the IDL** | Flarial ahead; gap |
| Key events | not verified here | `Input.is_key_down` polling; keybind setting exists, **no callback dispatch** | partial; gap |
| Frame hook | `onEnable`/`onDisable`/`onLoad` only in `api/script.md` | `on_load`, `on_tick`, `on_frame` | Berry explicit |
| 2D UI | `gui`, `imgui`, `drawlist` | `Hud`, `Ui`, `Render` primitives | parity |
| HTTP | `network.get/post`, `getAsync/postAsync` | `Network.get/post` (sync, verified TLS, egress policy) | Flarial async ergonomics; Berry stricter transport |
| WebSocket | not verified here | `Ws.connect/pump/poll` | Berry ahead |
| Packet access | not verified here; your brief says events | `packets` read-only metadata, no payload | Berry deliberately narrower |
| Event bus | not verified here | `Events.on/once/emit` with bounded delivery | Berry ahead if Flarial has no bus |
| Codegen / autocomplete | Lua autocomplete generated from docs | one IDL -> C++ table, Luau, TS, Python, docs | Berry wider targets |
| Sandbox | not verified here | capabilities per call, instruction/fuel budgets, memory caps, signed manifests | Berry ahead |
| Multiple scripts | Flarial modules imply many | **one `LoadedScript` in `BerryClient`** | gap |

Two conclusions:

1. Berry's foundation is stronger where it counts for a client mod that loads
   untrusted scripts: capability gating, budgets, signing, cross-language
   codegen, and sanitizer-tested networking. This is not a claim that Flarial
   lacks all of these; it is that Berry's are in-tree and tested here.
2. Flarial's ergonomic lead is narrower than the brief assumed. Berry already
   has the declarative module/settings registry (`Mod`) and a frame hook. The
   real gaps are commands, key-event dispatch, multiple simultaneous scripts,
   and async HTTP ergonomics.

## What to build next, in order

### 1. Multi-script host (real gap)

`BerryClient` owns one `std::unique_ptr<LoadedScript> script_`
(`include/berry/client.h`). Running a HUD script, a PvP script and a cape script
at once needs more than a `std::vector`: each script needs its own `LuauVm`,
capability set, consent record, async runtime and fault state, and the tick/frame
hooks must iterate them without letting one fault stop the others. The current
`ScriptApi` also assumes one active host for binding calls and deprecated-use
tracking. Do this as a dedicated change with tests for isolation and fault
containment; do not patch it into `Tick`.

### 2. Finish the settings/UI bridge (already half done)

`Mod` already declares typed settings and draws its own overlay. The remaining
work is an adapter that hands those declarations to a native mod menu (for
example CaramelClient's ImGui UI) instead of Berry's overlay. That adapter is
embedder code; the core should keep `ScriptModuleRegistry` as pure, testable
data. Do not add a second settings model to the IDL.

### 3. Commands and key dispatch (real gap)

Add a small, bounded registry:

```lua
Command.register("cape", "Toggle the cape", function(args) end)
Input.on_key(key, function(down) end)      -- or an event channel
```

Both need capability gating and a bounded handler list. A command handler should
run on the script worker, not the render thread, and a key handler should be
edge-triggered so a held key does not repeat every frame.

### 4. Async HTTP ergonomics (parity, not architecture)

`network.get_async`/`post_async` can be thin wrappers over the existing async
layer and `HttpRequest`, keeping the same verified TLS and egress policy. This
closes Flarial's `getAsync`/`postAsync` gap without weakening transport rules.

### 5. Packet and chat hooks: narrow, not cancellable

Your brief asks for `on_packet_in(id, bytes) -> bool` and a cancellable
`on_chat`. Berry's existing `packets` module is deliberately metadata-only:
"never payload bytes, so it cannot become a collection surface". Exposing raw
payloads to every script, and letting a script cancel outbound packets, would
turn a diagnostic client into a packet-manipulation platform and contradicts
the documented no-injection posture. A safer version is:

* an `Events` delivery of the existing metadata records (id, direction, length,
  time), non-cancellable;
* a local-only `chat` event carrying messages the client already received,
  non-cancellable.

If a cancellable outbound hook is ever required, it needs a separate threat
model, a distinct capability, and an explicit server-policy gate; it should not
ride on `packets`.

### 6. Molang expressions (skip the interpreter)

`Animator` already ships keyframed clips and `CosmeticCapePhysicsPose` ships the
default cape curve. A `Animator.add_expression(clip, bone, expr)` would require a
new parser and evaluator in the trusted core. Prefer script-side procedural poses
that call `animator.add_key`/`set_key`, or a tiny whitelisted expression subset
if a real use case appears. Do not embed a general Molang evaluator for one
cape formula.

## Do not regress

* `packets` stays metadata-only unless a separate security decision says
  otherwise.
* Every new binding gets a capability; `Capability::NoCap()` is explicit.
* Every new IDL binding is a minor `api_version` bump and regenerates Luau, TS,
  Python and docs.
* Script work stays on the worker; render-thread hooks stay bounded and must not
  block on a script lock.
