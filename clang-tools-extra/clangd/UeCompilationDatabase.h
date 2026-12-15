//===--- UeCompilationDatabase.h ---------------------------------*- C++-*-===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#ifndef CLANGD_UECOMPILATIONDATABASE_H_
#define CLANGD_UECOMPILATIONDATABASE_H_

#include "clang/Tooling/CompilationDatabase.h"
#include "llvm/ADT/StringMap.h"
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace clang {
namespace clangd {

/// UClangd: Unreal Engine-aware compilation database wrapper.
///
/// Epic's compile_commands.json flavors are incomplete for clangd's purposes:
///  - "-vscode" flavor: `clang++ @X.0.rsp` where the rsp carries only -I/-include
///    paths — no -std, no -D defines, no sysroot. clangd then falls back to
///    driver-inferred defaults (wrong language standard, missing UE defines).
///  - UBT flavor: per-TU `@X.cpp.o.rsp` files under Intermediate/Build contain
///    the real flags, but paths inside are relative to <Engine>/Source (UBT's
///    working directory) and may nest further @Shared.rsp files.
///
/// This wrapper post-processes commands at CDB load:
///  - detects UE-minimal commands (Intermediate -include, no -std) and merges in
///    the matching .o.rsp flags, absolutizing engine-relative paths;
///  - synthesizes commands for engine/project TUs missing from the CDB when a
///    same-named .o.rsp exists (basename match under */Intermediate/Build).
///
/// Stock clangd behavior is preserved for non-UE commands.
class UeCompilationDatabase : public tooling::CompilationDatabase {
public:
  /// Takes ownership of `Base`. `CDBPath` is the path of the underlying
  /// compile_commands.json/compile_flags.txt, used to anchor project lookup.
  UeCompilationDatabase(std::unique_ptr<tooling::CompilationDatabase> Base,
                        llvm::StringRef CDBPath);
  ~UeCompilationDatabase() override;

  std::vector<tooling::CompileCommand>
  getCompileCommands(llvm::StringRef FilePath) const override;

  std::vector<tooling::CompileCommand>
  getAllCompileCommands() const override;

  std::vector<std::string> getAllFiles() const override;

private:
  struct Impl;
  std::unique_ptr<Impl> UeImpl;
};

} // namespace clangd
} // namespace clang

#endif // CLANGD_UECOMPILATIONDATABASE_H_
