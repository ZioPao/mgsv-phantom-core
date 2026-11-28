# Building an add-on on the core

`phantom_fx_core` is the part of Phantom FX that more than one add-on uses. It is a static library: each add-on links
it and carries its own copy. There is no shared DLL, no ABI, no version handshake and no load-order coupling. An
add-on that was not built against the core cannot use it, and two add-ons never share state through it.

PhantomFX and the body blood add-on are its consumers; anything the core does not do yet is listed at the end.

## Linking it

The core is its own repository, `mgsv-phantom-core`, and a consumer mounts it as a **git submodule at `src/core`**. The
directory must be named `core`: the core's include root is its parent (`src`), so `#include "core/order.hpp"` resolves
from it.

```
git submodule add https://github.com/ZioPao/mgsv-phantom-core.git src/core
git submodule update --init --recursive      # in every fresh clone and in the release build
```

```cmake
add_subdirectory(src/core)

add_library(my_addon SHARED addons/my_addon.cpp src/...)
target_link_libraries(my_addon PRIVATE phantom_fx_core)
target_compile_options(my_addon PRIVATE /W4 /WX /permissive- /utf-8)
set_target_properties(my_addon PROPERTIES OUTPUT_NAME MyAddon SUFFIX .addon64)
```

A consumer pins a commit of the core and moves it on purpose: `git -C src/core fetch`, check out the tag, commit the
pointer. The core fetches MinHook itself when the consumer does not already have it, and builds with the consumer's
runtime (`/MT` in PhantomFX). Its tests are built when it is the top-level project, or when `PHANTOM_FX_CORE_TESTS` is on.

It can also be built alone, from a checkout of this repository: `cmake -S . -B build`, then `ctest --test-dir build`.
`phantom_fx_core` publishes:

| What | Value |
| --- | --- |
| Include directories | the consumer's `src`, `src/core`, `src/core/game`, `src/core/capture` |
| Language | C++20 |
| Definitions | `WIN32_LEAN_AND_MEAN`, `NOMINMAX` |
| Libraries | `d3d11`, `d3dcompiler`, `minhook` |

ReShade's exports stay yours: `NAME`, `DESCRIPTION`, `AddonInit`, `AddonUninit` in `addons/<name>.cpp`. `AddonInit`
and `AddonUninit` are the add-on's own. The core registers no ReShade events, draws no overlay and opens no log by
itself.

Two add-ons replace different things. ReShade delivers events in load order and offers no priorities between add-ons,
so there is no ordering to rely on across DLL boundaries.

## Namespaces

- `fxcore` ΓÇö the core's own: `Slot`, `Chain`, `DrawClaim`, `FrameLatch`, `fxcore::settings`.
- `phantom_fx` ΓÇö code that moved out of the add-on unchanged: the log, the clock, `check`, the Direct3D helpers,
  `shader_bytecode`, the game's constants, lights and shaders, `device_check`, `constant_capture`.

The moved files kept their names, so `#include "game_shaders.hpp"` or `#include "log.hpp"` resolves in either add-on.
New core code is included by path: `#include "core/order.hpp"`, `#include "core/settings/ini.hpp"`.

## What is in it

| Header | What it gives |
| --- | --- |
| `core/order.hpp` | `Slot`, the slots a feature can work in; `Chain`, the steps of one slot in priority order; `DrawClaim`, one owner per draw |
| `core/gpu_timer.hpp` | What an add-on's passes cost on the GPU: `registerPass`, `Timed`, the costs averaged over half a second |
| `core/command_list_notes.hpp` | What a feature notes while the game records, by deferred context and then by command list |
| `core/frame_latch.hpp` | `FrameLatch<T>`: the settings a frame started with, so a frame never mixes two settings sets |
| `core/settings/ini.hpp` | The settings file format: `Values`, `read`, `parseLine`, `trim`, `number<T>`, `readFlag`, `readFloat` |
| `core/log.hpp` | `PhantomFX.log` beside the add-on, `log`, `hex`, `logOnce`; one file per process |
| `core/clock.hpp` | `QueryPerformanceCounter` ticks and milliseconds |
| `core/hresult.hpp` | `check`: a failed Direct3D or Windows call as an exception naming the step |
| `core/d3d11_helpers.hpp` | `Shader` from precompiled bytecode (or, in a development build, its `.hlsl`), `pixelShader`, `computeShader`, `vertexShader`, `geometryShader`, dynamic constant buffers, compute textures, texture sizes |
| `core/shader_bytecode.hpp` | DXBC checksum, the instruction walk, the output saturation and dither patches |
| `core/game/game_code.hpp` | The game's image, code checks, hooks and patches, on one MinHook instance |
| `core/game/game_constants.hpp` | The game's constant buffers by name, and a light pass's view space |
| `core/game/game_shaders.hpp` | The game's pixel and vertex shaders in one table, and `DrawnShader`, a draw's lookup |
| `core/game/game_lights.hpp` | What a point or spot light shader is: kind, falloff, twin, range |
| `core/game/device_check.hpp` | Lets the game start under ReShade, and the build check |
| `core/capture/constant_capture.hpp` | What the game's threads last wrote to the constant buffers, read by type |

## Shaders

An add-on's shaders are `.hlsl` files, compiled once at build time with `fxc`:

```cmake
add_subdirectory(src/core)
include(${PHANTOM_FX_CORE_CMAKE_DIR}/phantom_shaders.cmake)
phantom_precompile_shader(my_addon
    SOURCE   src/features/example/shaders/example.ps.hlsl
    PROFILE  ps_5_0
    VARIABLE g_example_ps)
phantom_forbid_runtime_compile(my_addon)
```

The generated `phantom_shaders/<name>.hpp` holds the byte array; declare a `Shader{g_<name>, sizeof(g_<name>),
"features/example/shaders/example.ps.hlsl", "ps_5_0"}` and create it with `pixelShader`, `computeShader`,
`vertexShader` or `geometryShader` (without stream output). `phantom_forbid_runtime_compile` fails a release build that imports `D3DCompile*`.

A dev preset sets `PHANTOM_DEV_SHADERS`: then `compileShaderFile` compiles `Shader::source` from the add-on's
`src/` at run time, so a shader edit needs no rebuild. `source` is relative to `src/`, and its `#include`s are
read next to it and from `src/`.

## The order a frame runs in

A feature declares the slot it works in and a priority inside it. Lower priority runs first; equal priorities keep the
order they were added in. The first step that takes the work ends the list, so a draw is drawn in the game's place
exactly once.

```cpp
using DrawOwners = fxcore::Chain<ID3D11DeviceContext*, const ui_redirect::DrawCall&, game_shaders::DrawnShader&>;
DrawOwners owners;

void registerDrawOwners()
{
    owners.add(10, "atmosphere", atmosphere::draw);
    owners.add(20, "hdr", hdr::draw);
    owners.add(30, "upscaler", upscaler::draw);
}

// In the draw event:
const bool drawn = owners.run(context, call, shader) != nullptr;
```

`DrawClaim` covers work claimed outside a chain: `take(owner)` is true for the first owner, false for a second, and
the caller logs the refusal. `clear()` starts the next draw.

The slots: `FrameStart`, `GameDraw` (the game's draws, before lighting), `ShadersBound`, `SceneReady`,
`BeforeUpscale`, `BeforePresent`, `Overlay`. A feature that needs an ordering the slots do not express is a reason to
add a slot, not to invent one locally.

## Settings

The core owns the file format, not the settings. Each add-on keeps its own structs and applies the values itself:

```cpp
std::ifstream input(directory / "MyAddon.ini");
const auto values = fxcore::settings::read(input);   // throws when the stream fails
for (const auto& [key, text] : values)
    apply(key, text);                                 // invalid text leaves the setting as it was
```

`readFlag` takes only `0` and `1`; `readFloat` clamps to the range the caller gives; `number<T>` takes the whole text.
PhantomFX's `SettingVisitor` is PhantomFX's: it describes PhantomFX's effects, and it is not part of the core.

## GPU timer

`core/gpu_timer.hpp` times an add-on's own GPU work with timestamp queries, without waiting for the GPU. While no one
looks, a timed pass costs one atomic load.

```cpp
namespace gpu = fxcore::gpu;

const auto pool = gpu::registerPass("Pool");     // once, at start-up; the same name is the same pass

gpu::attach(device, immediate);                   // the thread running the immediate context
gpu::watch();                                     // each second someone looks; or gpu::showOverlay(true)

{
    gpu::Timed timed(context, pool);              // any thread, on the context the work is recorded in
    // ... the pass's draws ...
}                                                 // or timed.next(otherPass) to time the next part

gpu::present();                                   // in the present event, after the add-on's own work
const auto costs = gpu::status().costs;           // frame, gpuFrame, and every pass's milliseconds
```

The game records a frame on deferred contexts while the immediate context runs the one before, so the add-on hands the
timer three ReShade events: `execute_secondary_command_list` (on the immediate list: `executing(secondary)`; on a deferred
list: `recorded(list, secondary)`) and `destroy_command_list` (`forget(list)`). Without them only work recorded on the
immediate context is counted.

- **Averaging:** about half a second. A GPU clock that changed speed during a frame (a power state change) drops that
  frame.
- **Passes:** 32 at most; more share the last.
- **What it does not do:** it times the add-on's draws, not what the add-on changes in the game's own work. A
  measurement that leaves one effect out and compares whole frames is the add-on's to run (PhantomFX does).
- **Tests:** `core_gpu_timer` runs real timestamp queries on a software device and is skipped where there is none.

## Threads and lifetime

- `FrameLatch<T>` locks: settings arrive on the overlay's thread, the frame's copy is taken at present, and the
  recording reads that copy.
- `log` is safe to call from any thread.
- There is no other shared state. Two add-ons each have their own copy of everything, including the log's file handle
  and any caches in `game_shaders` or `constant_capture`.

## What the core does not provide yet

- ReShade event dispatch: each add-on registers its own events.
- The overlay and its pages (the costs are `gpu::status()`; drawing them is the add-on's).
- The texture registry (`GameTexture`, `gameTextureOf`, `currentLevelOf`).
- Ordering between add-ons, or a build hash that refuses a mismatch between DLLs.

Each waits for a second add-on to need it.

## Testing

Tests follow the rest of the repository: `expect()` helpers, one executable per suite, CTest, no framework. Link the
library rather than listing its sources:

```cmake
add_executable(my_tests tests/my_tests.cpp)
target_link_libraries(my_tests PRIVATE phantom_fx_core)
target_compile_options(my_tests PRIVATE /W4 /WX /permissive- /utf-8)
add_test(NAME my COMMAND my_tests)
```

Keep tests to what runs without the game: ordering, settings parsing, bytecode, formats. Anything that needs a device
or the game's memory belongs in an in-game case.
