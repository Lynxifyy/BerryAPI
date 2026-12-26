# Default animated capes

Every cape Berry registers animates by default. A pack author does not have to
name a clip, and a script does not have to drive one: a `Back`-slot asset (or any
asset tagged `"cape"`) with no authored clip is resolved to `builtin.cape.flap`
and gets a slack trail at registration.

This is Berry's own procedural flap, not a Molang or `.brarchive` interpreter.
It follows the shape of Bedrock's `animation.player.cape` so a converted cape
looks familiar, but it reads Berry's own inputs (player velocity and the
cosmetic animation clock). The mapping is listed below.

## What the defaults are

`ApplyCapeDefaults` in `core/modules/cosmetic.cpp` runs inside
`CosmeticRegistry::Register` and `RegisterAll`, before validation, so the stored
asset is exactly the one that was checked:

| Condition | Result |
| --- | --- |
| slot is `Back`, or `tags` contains `"cape"` | treated as a cape |
| cape with `animation == ""` | `animation = "builtin.cape.flap"` |
| that cape also has `trail <= 0` | `trail = 0.85` |
| a hat, wings or other asset | untouched |
| a cape that authored `animation` / `trail` | untouched |

The function is idempotent, a batch registration applies the same rule, and a
non-cape can never gain a clip by accident.

## The procedural flap

`CosmeticCapePhysicsPose(flapStrength, windSpeed, maxAngle, velocity, time)`
returns a `CosmeticAnimPose` (pitch and roll in degrees). With

```
speed = |velocity|
k     = clamp(speed / 6, 0, 1)          // 6 b/s is the trail "full speed"
lean  = maxAngle * k
vert  = clamp(-velocity.y * 6 * k, -25, 25)
freq  = (4 + 10 * k) * windSpeed
amp   = (2.5 + 8 * k) * flapStrength * k
pitch = clamp(lean + vert + sin(time * freq) * amp, 0, maxAngle)
roll  = sin(time * freq * 0.5) * 2 * flapStrength * k
```

Properties that matter:

* **Pure.** The same `(tunables, velocity, time)` always yields the same pose, so
  a replay reproduces a cape exactly. There is no hidden clock inside the
  function.
* **Still is a no-op.** A stationary player yields an invalid pose, so a cloak
  hanging still is not pushed off its static attach transform. Trailing sway
  (`trail`) can still apply.
* **Bounded and validated.** `maxAngle` is clamped to `[1, 179]` degrees,
  `flapStrength` to `[0, 3]`, `windSpeed` to `[0, 8]`, and any non-finite input
  returns an invalid pose instead of a NaN rotation.
* **Layered, not replacing.** If an asset authored its own clip, that clip is
  sampled first and the flap is added on top: the clip keeps a fifth of its
  pitch, its yaw/roll are preserved, and the flap contributes the rest. An asset
  with no source falls back to the flap alone.

## Mapping from `Cape Animation v2` Molang

| Bedrock query | Berry input | Notes |
| --- | --- | --- |
| `q.modified_move_speed` | `k` from `velocity` | Berry has no speed query seam, so velocity stands in |
| `q.vertical_speed` | `velocity.y` | falling raises the pitch, rising lowers it |
| `q.life_time` | `CosmeticService::animationTime()` | advanced once per frame by the `ScriptApi` frame hook |
| `q.cape_flap_amount` | `flapStrength` | a script tunable, not a game read |
| `q.is_sneaking` / `q.is_sprinting` / `q.is_on_ground` | not read | no client seam for these; velocity and `k` approximate them |
| `q.body_y_rotation` / `q.head_y_rotation` | not read | the cape is attached to the bone, so bone yaw already applies |

This is deliberate: the core has no engine pointers and no Molang evaluator.
A pack that needs the exact Bedrock curve can still author a clip and layer the
flap as secondary motion.

## Script API

```lua
-- Cosmetic capability.
cosmetic.set_cape_physics(flap_strength, wind_speed, max_angle) -> bool
cosmetic.cape_physics() -> { flap_strength, wind_speed, max_angle }
```

`set_cape_physics` refuses a non-finite or out-of-range value and changes
nothing; the defaults are `1, 1, 110`. Bumping a value clears the cosmetic
resolve cache, because cached poses used the old tunables.

```lua
local ok = cosmetic.set_cape_physics(1.4, 2.0, 95)
if ok then
  print(cosmetic.cape_physics().max_angle)   -- 95
end

-- A calmer cape in a windy biome.
cosmetic.set_cape_physics(0.4, 0.6, 40)
```

The binding is in `api/berry.idl`, so `generated/berry.luau`,
`generated/berry.d.ts`, `generated/berry_client.py` and `docs/API.md` all carry
it after `make idl`.

## Authoring a pack

The default applies to an asset with no `animation` field:

```json
{
  "format": 1,
  "name": "my-capes",
  "author": "you",
  "assets": [
    { "id": "my.cape.red", "slot": "back", "geometry": 1, "texture": 2 }
  ]
}
```

To replace the flap with a hand-authored clip, set `animation` (and optionally
`animation_speed` and `trail`). The flap still layers on top as secondary motion.

## Cache and clock

The cosmetic resolve cache is keyed on the skeleton pose revision, loadout key,
injected velocity **and** the animation clock. A loadout that contains a cape
therefore never reuses a resolve across a clock change, so a cape cannot freeze
between frames. A loadout with no cape keys on `0` and caches exactly as before.

The clock is advanced only by `CosmeticService::AdvanceAnimations(dt)`, which the
`ScriptApi` frame hook calls once per frame. There is no second clock: a script
cannot double-step a cape by calling an advance function.

## Scope and limits

* This animates capes drawn through Berry's cosmetic path. A vanilla cape the
  berry client does not own or draw is outside the library and stays as the
  engine draws it.
* No Molang, no `.brarchive` reader, no `q.*` table. The module never invents a
  game read it does not have.
* The flap is local-only, like every cosmetic: it reveals nothing a client was
  not already sent.
* `kMaxAnimationNameLen`, the registry's asset cap and every tunable bound still
  apply after the defaults are applied.

## Tests

`tests/test_cosmetic.cpp` covers registration defaults (Back, tag, authored clip,
batch), the pure pose (still, sprint, falling vs rising, clamped angle, NaN), the
service layering and cache invalidation on clock advance, tunable validation, and
the two script bindings.

```sh
make build/test_test_cosmetic && ./build/test_test_cosmetic
```

## The built-in cape mesh

The `builtin.cape.red` asset no longer borrows the generic `Plane`. It uses
`BuiltinShape::Cape`, a rigid `10×16×1`-pixel slab (`MakeCape` in
`core/modules/cosmetic_assets.cpp`) that hangs from the shoulder hinge:

* modelled in blocks: `10/16` wide, `1` tall, `1/16` deep;
* top edge at `y = 0` (the hinge the bone transform places), hem at `y = -1`;
* six faces UV-mapped from the official 64×32 unwrap — the `10×16` back and
  inside panels plus the four `1×1`-wide edge strips — so an authored sheet
  wraps the silhouette instead of sampling one hardcoded tint;
* double-sided, because a slab this thin is seen from both sides.

Because the geometry is real, an equipped cape draws through `cosmetic_gles.cpp`
even if the preloader's image-swap seam misses: the render hook always has a
slab to texture. The exact UV rects and the `FACE_OUTER`/`FACE_INNER` decision
are documented in [`COSMETIC_BINARY_FORMAT.md`](COSMETIC_BINARY_FORMAT.md); the
launcher's `CapeAtlas.java` carries the same constants.

Packs compiled to `.caramelcos` carry their own mesh instead; the built-in is
the fallback that makes a fresh client show a cape at all.
