# Vein — Agent Guide (Blood 0.0.21)

`vein` is a Smithay-equivalent Wayland compositor library in **Blood `0.0.21`** (`workspace.blood:3`) with thin C11 FFI shims and a protocol scanner (`vein.scanner`).
**Read this file before editing any `.blood` file.** Blood looks like Rust, **but it is NOT Rust** — never guess Rust syntax.

---

## 1. Blood 0.0.21 Syntax Rules (Rust Traps)

| Concept | WRONG (Rust) | RIGHT (Blood) |
|---|---|---|
| Paths / imports | `Option::Some(x)`, `use ...;` | Dot paths (`std.text.join(...)`) or bare prelude (`Vec`, `Map`, `Option`). **No `::`, no `use`.** |
| Mutable local | `let mut x = 0` | `let x = 0u64` (`let` is always mutable; `let mut` is a syntax error) |
| Casts | `x as u64` | **No `as`.** Use `x.to_u64()`, `x.to_i32()`, `x.to_u32()`, `x.to_f64()`, etc. |
| Comments / `;` | `/* ... */`, `stmt;` | **No `/* */`.** Use `//` or `///`. Omit `;` (newlines end statements). |
| Struct / impl | `#[derive(...)]`, `impl Trait` | `@derive(Copy, Eq, Show)`, `@repr(C)` (attributes use `@`, never `#[...]`). |
| Mutable / move args | `f(&mut x)`, `v.push(x)` | `f(mut x)` / `f(move x)` — mark `mut`/`move` in **both** signature and call site (`self` dot-calls auto-mut). |
| Pattern matching | `Some(v) =>` | `.Some(v) =>`, `.None =>` (leading dot on variants); `if opt is .Some(v) { ... }`, `let .Some(v) = opt else { return }` |
| Strings / ints | `String`, `usize`, `format!` | `str`, `u64` (`.len()` and indices are `u64`), `"$a=${expr}"`, suffix literals `0u64` / `0i32`. |
| Iteration | `xs.iter()`, `xs[i]` move | `for x in xs`, `for x in mut xs`, `for x in move xs`. Cannot move out of `xs[i]` or read-borrow params; use `std.mem.take(mut x)` or `.clone()`. |

### `@derive` Conventions
- Value types / enums: `@derive(Copy, Eq, Show)` (or `@derive(Copy)` on `@repr(C)` ABI structs; `@derive(Eq, Show)` for non-`Copy` error/data types).
- **NEVER derive `Clone`** — `.clone()` is built in. Do not `impl` structural traits (`std.Clone`, `std.Copy`).

### Effects (`needs`) & Failures (`fails`)
- Signature order is **`fn name(...) -> T needs { Caps } fails { Errs }`** (`-> T` ALWAYS precedes `needs`/`fails`; both optional when empty):
  ```blood
  pub fn Waker.drain(w: Waker) -> u64 needs { VeinLoopSys } { ... }
  pub fn parse_protocol(bytes: [u8]) -> Protocol fails { ScanError } { ... }
  ```
- `needs` lists required capabilities/services (`std.sys.Fs`, `vein.loop.VeinLoopSys`, `VeinSys`, etc.). Propagate them up callers until discharged by `provide { VeinSys } { ... }` at the host/test root (see `pkg/vein/sys.blood` for `VeinSys` and the `VeinHost` bundle).
- Calling `extern service` methods requires that service in `needs` (e.g. `needs { vein.VeinSys }` or unqualified `VeinSys` inside `namespace vein`).
- Failures propagate with `?`, fall back with `??`, and are raised with `fail ErrType ...` (`fail ScanError.Io { msg: "..." }`). Handle with `try { ... } catch { ErrType { .. } => ..., _ => ? }` (never swallow errors in empty catches). `defer`/`errdefer` run on exit/failure.
- `test "name" { ... }` blocks infer `fails` automatically (omit `fails`); wrap service calls in `provide { VeinSys } { assert ... }` (see `pkg/vein/vein_tests.blood`). Assert with `assert a == b`.

### Modules, Namespaces & Batches
- Files start with `namespace vein.<sub>;` (or `namespace vein` / `namespace vein.scanner`); `pub` exports, `priv` hides.
- New files in a **new directory** must be added to a `Batch.include` glob in that package's `package.blood` (`pkg/vein/package.blood` or `tools/scanner/package.blood`).
- Package tests live in `pkg/vein/*_tests.blood` and `tools/scanner/*_tests.blood` — the `tests` batches only glob `*_tests.blood` at package root.

---

## 2. C ABI Rules (Critical)

1. **Keep `pkg/vein/c/vein_abi.h` and `pkg/vein/sys.blood` in sync.** Every change to a `vein_abi.h` prototype, struct, or `#define` must be mirrored in:
   - `pkg/vein/sys.blood` (`pub shareable extern service VeinSys`, `fn ... = "vein_*"` declarations and bundles),
   - `pkg/vein/wl/types.blood` (`@repr(C)` mirrors: `RawArg` ↔ `VeinWlArg`, `RawEvent` ↔ `VeinWlEvent` with `args: [RawArg; 8]` ↔ `args[VEIN_MAX_ARGS]`, `ClientCreds` ↔ `VeinClientCreds`, `ShmCopyMeta` ↔ `VeinShmCopyMeta`, plus `CAP_*`/`EV_*`/`ARG_*` constants ↔ `VEIN_*` macros).
   - The same rule applies to other C ABI families: `@repr(C)` structs in `pkg/vein/{backend,render,loop,xwayland}/ffi.blood` and their `extern service` blocks must match their C headers (`pkg/vein/c/*.h`) **field-for-field, type-for-type, in order, including `_pad` fields**.
2. **Symbol & source registration:** Every `"vein_*"` symbol must match `ffi.symbols` (`["vein_*"]`) in `pkg/vein/package.blood`. Any new `.c` file in `pkg/vein/c/` must be added to `linux.c_sources` there (already-present generated `vein_wl_protocols.gen.c` stays listed).
3. **FFI parameter mapping** (see `sys.blood`):
   - `std.ffi.CStr` ↔ `const char *` (`c"literal"` for static strings; `Option<std.ffi.CStr>` to allow NULL).
   - `mut out: T` on a `@repr(C)` struct ↔ `T *out` (out-param); plain `x: T` on `@repr(C)` passes `const T *`.
   - `@ptr [T]` / `@ptr mut [T]` ↔ flat `T *` / `const T *` with a separate explicit length (`u32`/`std.ffi.CSize`); without `@ptr`, `[T]` slices pass `(ptr, len)` pairs. Pass lengths explicitly when C expects `size_t` (`std.ffi.CSize`).
   - Never assume layouts match by eye alone — preserve field order and integer widths (`u32`↔`uint32_t`, `i32`↔`int32_t`, `u64`↔`uint64_t`).

---

## 3. Generated Files & Protocol Scanner — DO NOT HAND-EDIT

Never edit these by hand (headers say `Generated by vein.scanner — do not edit.`):
- `pkg/vein/proto/protocols.gen.blood`
- `pkg/vein/c/vein_wl_protocols.gen.c`
- `pkg/vein/c/vein_wl_protocols.gen.h`

Instead, edit the generator in `tools/scanner/` (`parser.blood`, `model.blood`, `emit_blood.blood`, `emit_c.blood`, `main.blood`), the XML list in `scripts/gen-protocols.sh`, or custom XMLs in `protocols/`, then regenerate inside the devshell:

```bash
nix develop --command bash scripts/gen-protocols.sh
```

`gen-protocols.sh` builds `build/vein-scanner` (`vein.scanner.main`) and uses `WAYLAND_XML` and `WAYLAND_PROTOCOLS_DIR` exported by `nix develop`. `tools/scanner` depends on Blood's `xml` package (locked in `package.lock`); run `nix develop --command blood pkg fetch` if package deps are not yet fetched.

---

## 4. Verification Workflow

Run all Blood commands inside `nix develop` (the devshell exports `BLOOD_CC` and Wayland paths and prepends `$HOME/.blood/bin` to `PATH`; `blood` must be 0.0.21):

```bash
# Fast type, effect & ownership check (always pass --all-errors)
nix develop --command blood check --all-errors

# Targeted tests during iteration
nix develop --command blood test -k "shm"

# Required gate before finishing any change
nix develop --command bash -c 'blood check --all-errors && blood test'
```

Inspect unfamiliar stdlib/compiler behavior with `nix develop --command blood guide traps` (also `std`, `language`, `ownership`, `effects`, `ffi`), `blood show <sym> --sig`, or `blood map --sig '<pattern>'`. If scanner/protocol output changed, regenerate (Section 3) and run the full gate.

---

## 5. Repository Map

- `workspace.blood` — workspace definition (`toolchain: "0.0.21"`, members `pkg/vein` and `tools/scanner`).
- `pkg/vein/` — `vein` library package (`package.blood` batches cover `wl/`, `loop/`, `compositor/`, `dmabuf/`, `backend/`, `seat/`, `render/`, `desktop/`, `handlers/`, `xwayland/`, `util/`, `proto/`).
  - `sys.blood` — top-level `VeinSys` extern service and `VeinHost` bundle.
  - `c/` — C11 shims (`vein_*.c`, `vein_abi.h`, generated `vein_wl_protocols.gen.{c,h}`); `ffi` links Wayland-server, DRM/GBM, EGL/GLESv2, Vulkan, libseat, udev, libinput, xkbcommon, and XCB libs (`package.blood`).
- `tools/scanner/` — `vein.scanner` XML → C/Blood protocol bindings generator.
- `scripts/gen-protocols.sh` — regeneration entry point; `protocols/` — vendored non-standard XML protocols.
- `flake.nix` — devshell (toolchain on `~/.blood/bin`, C flags wrapper, Wayland XML env) and pure `nix build` package (pins `blood-0.0.21`).

---

## 6. Commit Hygiene

- **Atomic commits:** one coherent logical change per commit; keep unrelated refactors/formatting out. Never commit `build/` artifacts.
- Commit with `git commit --no-verify` and include a trailing trailer naming your model:
  ```
  Assisted-by: <your model name>
  ```
- Push **only** your worktree branch: `git push -u origin wt/<task-id>` — **NEVER push `main`**.
