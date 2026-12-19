# UClangd

**UE-specialized clangd** — a fork of [LLVM](https://llvm.org/)'s clangd, tuned for
[Unreal Engine](https://www.unrealengine.com/) C++ development and maintained as part of
[UConnect](https://github.com/) (the UE-focused VS Code extension).

UClangd is a **drop-in, stock-LSP-compatible clangd**: it speaks the standard clangd
protocol, so it works with VS Code (via UConnect), Neovim, Emacs, and any LSP client —
no custom protocol, no lock-in.

## Why a fork?

Stock clangd treats Unreal headers as generic C++ and misses UE semantics:

- `UCLASS(...)` / `UPROPERTY(...)` macro arguments aren't valid C++ — clangd can't
  complete or hover specifiers inside them
- `.generated.h` reflection headers appear/disappear as UHT runs — clangd reports
  phantom "file not found" errors
- UHT contracts (`OnRep`, `BlueprintImplementableEvent`, `exec<>`) aren't understood
- UE's huge compile commands (thousands of `-I`/`-D` flags, `@file.rsp` response
  files) make first-completion and indexing needlessly slow

UClangd fixes these **inside the language server** instead of layering workarounds
on top in the editor.

## Base version

Pinned to **`llvmorg-20.1.8`** — the exact clang generation shipped with
**Unreal Engine 5.9** (`v26_clang-20.1.8`). UE5.x is the last Unreal generation to
use clangd (UE6 moves to Verse), so this pin is stable long-term.

## Building from source

### Prerequisites

- **Linux**: `clang`/`clang++` or `g++`, `cmake >= 3.20`, `ninja`, ~10 GB disk
- **Windows**: Visual Studio 2022 (C++ workload) or clang-cl, `cmake`, `ninja`
- **macOS**: Xcode Command Line Tools, `cmake`, `ninja`
- Optional: `ccache`/`sccache` for fast rebuilds

### Build (all platforms)

```bash
git clone --filter=blob:none --branch llvmorg-20.1.8 \
  https://github.com/llvm/llvm-project.git uclangd-src
cd uclangd-src
git sparse-checkout init --cone
git sparse-checkout set clang clang-tools-extra cmake llvm utils third-party
git checkout

cmake -G Ninja -S llvm -B build \
  -DCMAKE_BUILD_TYPE=Release \
  -DLLVM_ENABLE_PROJECTS="clang;clang-tools-extra" \
  -DCMAKE_C_COMPILER=clang -DCMAKE_CXX_COMPILER=clang++

ninja -C build clangd clangd-indexer
```

Binaries land in `build/bin/` (`clangd`, `clangd-indexer`). UConnect's setup wizard
automates all of this, including portable cmake/ninja downloads.

## Feature roadmap

| Phase | Feature | Status |
|---|---|---|
| 1 | UClangd identity (`--version`, `uclangd/serverInfo` LSP notification) | ✅ |
| 2 | UE compile-flag normalization (rsp files, PCH args, UE defines) | 🚧 |
| 3 | Preparse-include curation (fast first-completion) | 📋 |
| 4 | Response-file matchers for engine source | 📋 |
| 5 | Native `.generated.h` awareness | 📋 |
| 6 | UHT contract diagnostics (OnRep/BNE/`exec<>`) | 📋 |
| 7 | Specifier completion inside macro args | 📋 |
| 8 | Header reload on UHT regen (no clangd restart) | 📋 |
| 9 | Shared UE preamble across translation units | 📋 |

## License

Apache-2.0 with LLVM Exceptions — same as upstream LLVM (see `LICENSE.TXT`).
UE-specific patches are original work © Rayhan Sayedi, contributed under the
same license.

## Acknowledgments

Built on the LLVM project. Prior art that informed the design:
[boocs/unreal-clangd](https://github.com/boocs/unreal-clangd) (VS Code extension —
preparse-include curation, rsp matchers), `unreal-sense.nvim`, and the
[clangd issue tracker](https://github.com/clangd/clangd).
