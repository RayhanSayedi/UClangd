//===--- UeSpecifiers.h - UE reflection specifier support for clangd ------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// UE reflection macros (UCLASS/UFUNCTION/UPROPERTY/...) take specifier
// arguments that are invisible to the C++ AST — the macros expand to
// nothing clangd can complete inside. This module detects when the cursor
// sits inside such an argument list purely from the source text and
// produces specifier-name/value completions and hover documentation.
//
//===----------------------------------------------------------------------===//

#ifndef CLANGD_UESPECIFIERS_H
#define CLANGD_UESPECIFIERS_H

#include "Protocol.h"
#include "llvm/ADT/StringRef.h"
#include <optional>
#include <string>
#include <vector>

namespace clang {
class ASTContext;

namespace clangd {

struct CodeCompletion;
struct Diag;

/// Syntactic context of a position inside a UE specifier macro invocation.
struct UeSpecifierContext {
  /// Macro name, e.g. "UCLASS", "UPROPERTY".
  std::string Macro;
  /// Cursor is inside a `meta=(...)` group rather than the top level.
  bool InMeta = false;
  /// Identifier fragment immediately before the cursor (may be empty).
  std::string Partial;
  /// In `Key=` value position: the key text (e.g. "config", "Within").
  /// Empty in name position.
  std::string ValueKey;
  /// Byte offsets [TokenBegin, TokenEnd) of the token being completed —
  /// used for the completion textEdit range. TokenEnd extends past the
  /// cursor to the end of the identifier so mid-word completion replaces
  /// the whole word.
  size_t TokenBegin = 0;
  size_t TokenEnd = 0;
  /// LSP range form of [TokenBegin, TokenEnd); stamped onto every
  /// CodeCompletion so its textEdit targets the token, not 0,0.
  std::optional<Range> TokenRange;
};

/// If Pos lies inside the argument list of a UE specifier macro
/// (UCLASS/USTRUCT/UENUM/UINTERFACE/UFUNCTION/UPROPERTY/UDELEGATE), returns
/// the syntactic context. Returns nullopt for ordinary code positions.
std::optional<UeSpecifierContext>
detectUeSpecifierContext(llvm::StringRef Contents, Position Pos);

/// Completion items appropriate for Ctx. Returns an empty vector when the
/// context has no meaningful UE completions (e.g. an arbitrary `Key=` value)
/// — callers should then fall back to regular AST completion.
std::vector<CodeCompletion>
ueSpecifierCompletions(const UeSpecifierContext &Ctx);

/// Documentation for the specifier token under Pos, if it names a known
/// UE specifier or meta specifier. Used by hover.
std::optional<std::string>
ueSpecifierDocumentation(llvm::StringRef Contents, Position Pos);

/// Diagnostics for specifier names inside UE macro invocations that are
/// not in the known specifier tables, plus UHT cross-specifier rules.
/// Mostly text-based so it works even when the AST cannot see inside the
/// macro arguments; when Ctx is provided, type-dependent rules (e.g.
/// BlueprintCallable only on multicast delegate properties) are checked
/// against the parsed declarations.
std::vector<Diag> ueSpecifierDiagnostics(llvm::StringRef Contents,
                                        llvm::StringRef FileName,
                                        const clang::ASTContext *Ctx);

} // namespace clangd
} // namespace clang

#endif // CLANGD_UESPECIFIERS_H
