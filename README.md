# vein

`vein` is a Smithay-equivalent Wayland compositor library written in
[Blood](https://github.com/anomalyco/blood) 0.0.21. It provides the protocol
bindings, Wayland display/surface/compositor primitives, seats and input,
DMA-BUF handling, rendering backends (GLES / Vulkan / headless mock), desktop
layout helpers, and XWayland integration needed to build a Wayland compositor,
with thin C shims around the Linux/desktop libraries that Blood calls through
FFI.

## Workspace layout

The Blood workspace is declared in `workspace.blood` and pins toolchain
`0.0.21`:

| Path | Role |
| --- | --- |
| `workspace.blood` | Workspace manifest; members are `pkg/vein` and `tools/scanner`. |
| `pkg/vein/` | The `vein` compositor library package (Blood sources, C FFI shims, generated protocol bindings). |
| `tools/scanner/` | The `vein.scanner` XML protocol scanner (`vein.scanner.main`) that generates C and Blood protocol tables. |
| `protocols/` | Vendored Wayland protocol XML files (wlroots/GTK/vendor extensions) used alongside `wayland-protocols`. |
| `scripts/gen-protocols.sh` | Regenerates the committed protocol bindings; supports `--check`. |
| `package.lock` | Pins workspace package dependencies (the `xml` package from Blood v0.0.21). |
| `flake.nix`, `flake.lock` | Nix flake for the pinned Blood 0.0.21 toolchain, C dependencies, dev shell, package, and checks. |
| `LICENSE` | MIT license. |

## Subsystem map

`pkg/vein/` is organized by compositor subsystem:

| Path | Responsibility |
| --- | --- |
| `pkg/vein/sys.blood` | Capability and FFI declarations for platform services. |
| `pkg/vein/wl/` | Wayland display, registry, and core type handling. |
| `pkg/vein/compositor/` | Core compositor state: surfaces, subsurfaces, SHM buffers, regions, single-pixel buffers, presentation, and commit blockers. |
| `pkg/vein/loop/` | Event loop built on epoll, timerfd, and eventfd. |
| `pkg/vein/dmabuf/` | DMA-BUF import/feedback and Linux DRM syncobj support. |
| `pkg/vein/backend/` | Backends and sessions: DRM, GBM, headless, nested, udev, session, input, XKB, and libei. |
| `pkg/vein/seat/` | Seat and input devices: pointers, keyboards, touch, tablets, cursor, and modifiers. |
| `pkg/vein/render/` | Rendering abstractions and backends: GLES, Vulkan, damage tracking, and mock renderer. |
| `pkg/vein/desktop/` | Desktop/window-management helpers: output and space models, windows, layers, and popups. |
| `pkg/vein/handlers/` | Protocol handlers: xdg-shell, layer-shell, session lock, screencopy, selection, foreign toplevel, output management, workspace, color, background effects, input extensions, and security context. |
| `pkg/vein/xwayland/` | XWayland process management, FFI, and X11 window-manager integration. |
| `pkg/vein/proto/` | Generated protocol interface/request/event/enum constants (`protocols.gen.blood`). |
| `pkg/vein/util/` | Geometry, clock, and slot-table utilities. |
| `pkg/vein/c/` | C FFI shims and generated protocol tables: Wayland core, event loop, DRM/GBM, GLES, Vulkan, input, session/udev, nested backend, XWayland, probe, and test client. |
| `pkg/vein/*_tests.blood` | Blood test suites (core plus v2–v5 suites). |
| `tools/scanner/` | XML parser/model and C/Blood emitters for `vein.scanner`. |

## Nix workflow

The flake pins the Blood 0.0.21 toolchain and all required C libraries and
packages. A Nix environment with flakes enabled is assumed.

```sh
# Enter the development shell: pinned blood toolchain, clang/lld/compiler-rt,
# pkg-config, wayland-scanner, the blood-cc wrapper, C libraries, and
# WAYLAND_XML / WAYLAND_PROTOCOLS_DIR for the protocol script.
nix develop

# Build the default package (library sources plus vein-scanner binary at
# result/bin/vein-scanner).
nix build

# Run all flake checks.
nix flake check
```

`nix flake check` runs:

- `blood-check` — `blood check --all-errors` workspace type/ownership check.
- `blood-test` — `blood test pkg/vein tools/scanner`.
- `gen-protocols` — `scripts/gen-protocols.sh --check`.
- `c-compile` — strict `clang -std=c11 -Wall -Wextra -Werror` compilation of
  `pkg/vein/c/*.c` against the required pkg-config include flags.

The `devShells.default` shell exposes `bloodToolchain`, so `blood` comes from
the pinned Nix toolchain; `bloodCc` wires the pkg-config flags into Blood's C
compilation. `pkg-config` lookups for required C libraries fail fast during
`veinCFlags` generation if a dependency is missing.

## Protocol generation

`scripts/gen-protocols.sh` uses `vein.scanner` to regenerate the committed
bindings from the Wayland core XML, `wayland-protocols`, and the vendored XMLs
in `protocols/`:

- `pkg/vein/c/vein_wl_protocols.gen.h`
- `pkg/vein/c/vein_wl_protocols.gen.c`
- `pkg/vein/proto/protocols.gen.blood`

The input list contains **56 protocol XMLs** plus the core `wayland.xml` (57
XML inputs total). The generated bindings currently define 175 interfaces and
**176 `IFACE_` constants** (175 `IFACE_*` interface constants plus
`IFACE_COUNT`).

Before invoking the scanner, the script validates that every XML in its input
list exists and fails with a clear error if any are missing.

```sh
# Regenerate the committed bindings in place (uses build/vein-scanner).
scripts/gen-protocols.sh

# Verify the committed bindings without touching build/ or generated files:
# builds the scanner into a temporary directory, generates twice to verify
# byte-identical deterministic output, and diffs the result against the
# committed files.
scripts/gen-protocols.sh --check
```

Run the script from `nix develop` (or any environment that sets
`WAYLAND_XML` and `WAYLAND_PROTOCOLS_DIR` and provides `blood`).

## Vendoring from Artery

`vein` is the standalone upstream for the `pkg/vein` library vendored into the
Artery compositor. Artery's checkout owns the sync driver
(`scripts/sync-vein.sh`); it copies `pkg/vein` and `LICENSE` from this
repository into Artery's `pkg/vein` tree and records the upstream revision in
`pkg/vein/UPSTREAM_COMMIT`.

From the Artery checkout, verify the vendored copy against upstream without
changing it:

```sh
scripts/sync-vein.sh --check
```

Run `scripts/sync-vein.sh` without `--check` when updating the vendored copy,
then review and commit the resulting changes in Artery.
