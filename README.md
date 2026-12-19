# UClangd

**clangd for Unreal Engine** — a fork of [LLVM](https://llvm.org/)'s clangd that
understands UE C++ semantics natively, pinned to the clang generation shipped
with **Unreal Engine 5.9** and distributed through **UConnect**, a UE-focused
VS Code extension.

UClangd is a **drop-in, stock-LSP-compatible clangd**: it speaks the standard
clangd protocol unchanged, so it works with VS Code (via UConnect), Neovim,
Emacs, and any LSP client — no custom protocol, no lock-in.

## Why a fork?

Stock clangd treats Unreal headers as generic C++ and misses UE semantics:

- `UCLASS(...)` / `UPROPERTY(...)` macro arguments aren't valid C++ — clangd
  can't complete or hover specifiers inside them
- `.generated.h` reflection headers appear/disappear as UHT runs — clangd
  reports phantom "file not found" errors
- UHT contracts (`OnRep`, `BlueprintImplementableEvent`, `exec<>`) aren't
  understood
- UE's huge compile commands (thousands of `-I`/`-D` flags, `@file.rsp`
  response files) make first-completion and indexing needlessly slow
- UE shared PCHs embed absolute paths — a stale `.pch` poisons every TU that
  consumes it

UClangd fixes these **inside the language server** instead of layering
workarounds on top in the editor.

## Features

### UE-aware compilation

- **Compile-command normalization** — merges UBT `compile_commands.json` with
  hybrid compdb entries, resolves `@file.rsp` response files, dedups flags
  pair-aware, and strips redundant `-D<Module>_API=` defines
- **Shared PCH support** — consumes UClangd-generated `.pch` files for UE's
  shared precompiled headers, with `.clangsrc` sidecars that auto-invalidate
  when the producing clangd/clang install changes (fixes `fe_pch_malformed`
  from stale PCHs)
- **`.generated.h` awareness** — injects stubs for headers UHT hasn't emitted
  yet, detects stale generated headers, and hints at meta-key specifiers

### UE specifier intelligence

- **Native completion + hover** for UE specifiers inside macro arguments
  (`UPROPERTY`, `UFUNCTION`, `UCLASS`, …)
- **UHT-parity specifier tables** — regenerated from UHT source, keyed by the
  `Extends` attribute so specifier validity follows the actual class hierarchy
- **Semantic validation** — BlueprintCallable/Assignable/AuthorityOnly property
  types, replicated-parameter rules (`UPARAM`), `OnRep`/`BlueprintImplementable`
  contracts, named-function references
- **Unknown-specifier diagnostics** — warns (error on request) on specifiers
  UHT wouldn't accept

### clangd improvements (upstream-contributed style)

- Signature help that stays useful while template arguments are invalid;
  relocates out of template-arg lists, shows representative overloads picked
  by fitness + genericness
- Snippet completions with Allman-brace statement bodies, template-arg
  snippets for overloads, indented bodies, parens for declarator-ids
- Unused-include diagnostics downgraded to hint severity
- Translation units invalidated on `workspace/didChangeWatchedFiles`

### Engine static index (`clangd-indexer`)

A companion binary that builds a **shared static index of the UE engine
source tree** — one index per engine version, reused by every project.
clangd resolves engine headers (`CoreUObject`, `Engine`, …) through it instead
of re-parsing them per translation unit: faster go-to-definition /
find-references / hover into engine code, lower RAM per file.

`--merge-chunks` mode splits the build into ~200-TU chunks with resumable
state — an interrupted index build picks up where it left off.

### Identity & protocol

- `--version` reports `UClangd <ver> (LLVM 20.1.8)`; `uclangd/serverInfo` LSP
  notification advertises the UE feature set on `initialize`

## Installation

**Easiest: [UConnect](https://github.com/RayhanSayedi/UClangd)** — the setup
wizard offers a one-click prebuilt download for Linux (x86_64, arm64),
Windows (x86_64) and macOS (arm64), or builds from source with portable
tooling.

**Manual prebuilt:** grab the archive for your platform from
[Releases](https://github.com/RayhanSayedi/UClangd/releases/tag/uclangd-latest)
— `uclangd-<platform>-ue-5.9.tar.gz` (Linux/macOS) or `.zip` (Windows). Each
archive ships `bin/` (`clangd`, `clangd-indexer`, `clang`), `lib/clang/`
(resource headers — required), and `LICENSE.TXT`. The `clang` driver is used
for PCH generation; keep the `bin/`+`lib/` layout intact.

## Building from source

Pinned to **`llvmorg-20.1.8`** — the exact clang generation shipped with
Unreal Engine 5.9 (`v26_clang-20.1.8`).

### Prerequisites

- **Linux**: `clang`/`clang++` or `g++`, `cmake >= 3.20`, `ninja`, ~10 GB disk
- **Windows**: Visual Studio 2022+ (C++ workload) or clang-cl, `cmake`, `ninja`
- **macOS**: Xcode Command Line Tools, `cmake`, `ninja`
- Optional: `ccache`/`sccache` for fast rebuilds

### Build (all platforms)

```bash
git clone --filter=blob:none --branch uclangd-ue-5.9 \
  https://github.com/RayhanSayedi/UClangd.git uclangd-src
cd uclangd-src
git sparse-checkout init --cone
git sparse-checkout set clang clang-tools-extra cmake llvm utils third-party
git checkout

cmake -G Ninja -S llvm -B build \
  -DCMAKE_BUILD_TYPE=Release \
  -DLLVM_ENABLE_PROJECTS="clang;clang-tools-extra" \
  -DCMAKE_C_COMPILER=clang -DCMAKE_CXX_COMPILER=clang++ \
  -DCMAKE_C_COMPILER_LAUNCHER=ccache -DCMAKE_CXX_COMPILER_LAUNCHER=ccache

ninja -C build clangd clangd-indexer clang
```

Binaries land in `build/bin/` (`clangd`, `clangd-indexer`, `clang`); resource
headers in `build/lib/clang`. Install layout expected by consumers:

```
<prefix>/bin/clangd          # language server
<prefix>/bin/clangd-indexer  # engine static index builder
<prefix>/bin/clang           # PCH generation driver
<prefix>/lib/clang/<ver>/    # resource headers (required sibling of bin/)
<prefix>/LICENSE.TXT
```

UConnect's setup wizard automates all of this, including portable
cmake/ninja/python downloads and resumable builds.

## Release model

Every push to the `uclangd` branch runs CI across Linux x86_64/arm64,
Windows x86_64 and macOS arm64 and republishes the rolling
[`uclangd-latest`](https://github.com/RayhanSayedi/UClangd/releases/tag/uclangd-latest)
release. Asset names carry a UE-compatibility suffix (`-ue-5.9`) and a
`latest.json` manifest records the commit SHA and publish date — UConnect
compares it against its install stamp to offer "Update available".

When a new UE version ships, `UCLANGD_VER` bumps the suffix and
`UCLANGD_KEEP` retains older assets during pruning — multi-version releases
are supported.

## Roadmap

| Feature | Status |
|---|---|
| UClangd identity (`--version`, `uclangd/serverInfo`) | ✅ shipped |
| UE compile-flag normalization (rsp files, PCH args, UE defines) | ✅ shipped |
| Shared PCH consumption + auto-invalidation | ✅ shipped |
| `.generated.h` stubs + stale-header detection | ✅ shipped |
| Native UE specifier completion + hover | ✅ shipped |
| UHT-parity specifier tables + semantic validation | ✅ shipped |
| `clangd-indexer` shared engine static index | ✅ shipped |
| Preparse-include curation (fast first-completion) | 📋 planned |
| Response-file matchers for engine source | 📋 planned |
| Header reload on UHT regen (no clangd restart) | 📋 planned |
| Shared UE preamble across translation units | 📋 planned |

## License

Apache-2.0 with LLVM Exceptions — same as upstream LLVM (see `LICENSE.TXT`,
also shipped inside every release archive). UE-specific patches are original
work © Rayhan Sayedi, contributed under the same license.

## Acknowledgments

Built on the LLVM project. Prior art that informed the design:
[boocs/unreal-clangd](https://github.com/boocs/unreal-clangd) (VS Code extension —
preparse-include curation, rsp matchers), `unreal-sense.nvim`, and the
[clangd issue tracker](https://github.com/clangd/clangd).
