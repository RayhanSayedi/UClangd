//===--- UeSpecifiers.cpp - UE reflection specifier support ---------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "UeSpecifiers.h"
#include "CodeComplete.h"
#include "Diagnostics.h"
#include "SourceCode.h"
#include "clang/AST/ASTContext.h"
#include "clang/AST/Decl.h"
#include "clang/AST/DeclCXX.h"
#include "clang/AST/Type.h"
#include "clang/Basic/SourceManager.h"
#include "support/Markup.h"
#include "llvm/ADT/StringExtras.h"
#include "llvm/Support/raw_ostream.h"
#include <cctype>
#include <limits>
#include <map>
#include <set>

namespace clang {
namespace clangd {
namespace {

//===----------------------------------------------------------------------===//
// Specifier value kinds (mirrors UhtSpecifierValueType in EpicGames.UHT)
//===----------------------------------------------------------------------===//

enum class UhtVal {
  None,             // flag — `=value` is an error
  Str,              // `=value` required
  OptStr,           // value optional
  SingleStr,        // exactly one value required (=x or =(x))
  StrList,          // =(a,b,...) — any count incl. none
  NonEmptyStrList,  // =(a,b,...) — at least one value required
  KVList,           // =(k=v,...) required — `meta`
  OptEqKVList,      // (k=v,...) — `=` optional
};

struct UhtSpec {
  const char *Name;
  UhtVal Kind;
  const char *Doc;
};

// Tables generated from EpicGames.UHT/Specifiers/*.cs — see UeUhtTables.inc.
#include "UeUhtTables.inc"

/// `config=` values accepted by UE's config system specifier.
const std::vector<std::pair<const char *, const char *>> &configValues() {
  static const std::vector<std::pair<const char *, const char *>> V = {
      {"DoNotExport", "Never exported to any config file."},
      {"Engine", "Engine-wide config (BaseEngine.ini etc.)."},
      {"Editor", "Editor-only config."},
      {"Developer", "Developer-only config."},
      {"Game", "Game (non-editor) config."},
      {"Program", "Program config."},
      {"Server", "Server config."},
      {"Client", "Client config."},
      {"ServerOnly", "Server-only config."},
      {"ClientOnly", "Client-only config."},
      {"Shipping", "Shipping build config."},
      {"Test", "Test build config."},
      {"DebugGame", "Debug game config."},
  };
  return V;
}

/// Meta (key=value inside `meta=(...)`) specifiers — these are editor/HUD
/// metadata keys, NOT UHT specifiers; UHT accepts arbitrary keys, so they
/// are only used for completion/hover, never diagnostics.
struct SpecEntry {
  const char *Name;
  const char *Doc;
};

static constexpr SpecEntry kMeta[] = {
    {"AllowPrivateAccess",
     "Allows Blueprints to access private/protected members."},
    {"AllowAbstract",
     "Allows abstract classes/functions where normally forbidden."},
    {"AllowPreserveOrder",
     "Preserves member order in serialized data."},
    {"ArrayClamp",
     "Clamps array index in editor widgets."},
    {"ArraySize",
     "Fixes the array size in the editor."},
    {"AssetBundles",
     "Declares asset bundle rules for this property."},
    {"BlueprintGetter",
     "Getter used for this property in Blueprints."},
    {"BlueprintSetter",
     "Setter used for this property in Blueprints."},
    {"BlueprintSpawnableComponent",
     "Component can be added via the Blueprint component palette."},
    {"BlueprintType",
     "Overrides Blueprint type visibility for this member."},
    {"Categories",
     "Restricts valid category values (comma-separated)."},
    {"ClampMin",
     "Minimum value for numeric editor widgets."},
    {"ClampMax",
     "Maximum value for numeric editor widgets."},
    {"CompactNodeTitle",
     "Uses a compact title for this node in Blueprints."},
    {"ContentDir",
     "Restricts the asset picker to a content directory."},
    {"DeprecatedFunction",
     "Marks the function deprecated with an optional message."},
    {"DeprecationMessage",
     "Message shown when using a deprecated member."},
    {"DisplayName",
     "Display name override for editor/Blueprint UI."},
    {"DisplayPriority",
     "Ordering priority in editor panels."},
    {"EditCondition",
     "Boolean expression gating editability of the property."},
    {"EditConditionHides",
     "Hides the property entirely when EditCondition is false."},
    {"ExpandEnumAsByteFlags",
     "Treats the enum as bit flags in the editor."},
    {"ExposeFunctionCategories",
     "Exposes function categories on the actor in Blueprints."},
    {"ExposeOnSpawn",
     "Exposes the property on actor spawn in Blueprints."},
    {"FilePathFilter",
     "File-extension filter for file picker widgets."},
    {"ForceAsFunction",
     "Forces the member to appear as a function node."},
    {"FullyExpand",
     "Struct property is fully expanded in the editor."},
    {"GetByRef",
     "Blueprint getter returns by reference."},
    {"HideInDetailPanel",
     "Hides the property from the details panel."},
    {"InlineEditConditionToggle",
     "Renders EditCondition as an inline toggle."},
    {"IsBlueprintBase",
     "Marks the class as a Blueprint base class."},
    {"KeyFriendlyName",
     "Display name for an input key in the editor."},
    {"Latent",
     "Function is a latent (latent-action) Blueprint node."},
    {"MakeEditWidget",
     "Renders the property with an inline edit widget."},
    {"MakeVisibleDefaults",
     "Shows defaults for this property inline."},
    {"MultiSelect",
     "Allows multi-selection for enum properties."},
    {"MustImplement",
     "Requires the outer class to implement the given interface."},
    {"NoResetToDefault",
     "Removes the reset-to-default context menu entry."},
    {"NotPlaceable",
     "Prevents placement in levels for this member."},
    {"PinHidden",
     "Hides this pin on Blueprint nodes."},
    {"PrioritizeCategories",
     "Orders category sections by the given priority."},
    {"RelativePath",
     "Makes file paths relative to the project content dir."},
    {"RestrictKeys",
     "Restricts which input keys trigger the function."},
    {"ScriptName",
     "Renames the member for the Python/script API."},
    {"ShowOnlyInnerProperties",
     "Shows only inner properties in the details panel."},
    {"ShortTooltip",
     "Short tooltip text for editor UI."},
    {"SortPriority",
     "Sorting priority within its category."},
    {"ToolTip",
     "Tooltip text for editor UI."},
    {"UIMax",
     "Maximum value for numeric spin boxes."},
    {"UIMin",
     "Minimum value for numeric spin boxes."},
    {"UnsafeDuringActorConstruction",
     "Marks the function unsafe to call during actor construction."},
    {"WorldContext",
     "Marks a parameter as the world-context object."},
};

/// Effective specifier set for a macro = UHT "Default" table + the
/// macro's leaf table. UHT table inheritance resolves to exactly this —
/// Object/Field/Struct/ClassBase carry no specifiers of their own.
/// UDELEGATE shares the Function table; UPROPERTY uses PropertyMember.
const std::vector<UhtSpec> &specsForMacro(llvm::StringRef Macro) {
  static std::map<std::string, std::vector<UhtSpec>> Cache;
  std::string Key = Macro.str();
  auto It = Cache.find(Key);
  if (It != Cache.end())
    return It->second;

  const UhtSpec *Leaf = nullptr;
  size_t LeafN = 0;
  if (Macro == "UCLASS") {
    Leaf = kUhtClass;
    LeafN = std::size(kUhtClass);
  } else if (Macro == "UINTERFACE") {
    Leaf = kUhtInterface;
    LeafN = std::size(kUhtInterface);
  } else if (Macro == "UENUM") {
    Leaf = kUhtEnum;
    LeafN = std::size(kUhtEnum);
  } else if (Macro == "UFUNCTION" || Macro == "UDELEGATE") {
    Leaf = kUhtFunction;
    LeafN = std::size(kUhtFunction);
  } else if (Macro == "USTRUCT") {
    Leaf = kUhtScriptStruct;
    LeafN = std::size(kUhtScriptStruct);
  } else if (Macro == "UPROPERTY") {
    Leaf = kUhtPropertyMember;
    LeafN = std::size(kUhtPropertyMember);
  } else if (Macro == "UPARAM") {
    Leaf = kUhtPropertyArgument;
    LeafN = std::size(kUhtPropertyArgument);
  }
  std::vector<UhtSpec> V(kUhtDefault, kUhtDefault + std::size(kUhtDefault));
  if (Leaf)
    V.insert(V.end(), Leaf, Leaf + LeafN);
  return Cache.emplace(std::move(Key), std::move(V)).first->second;
}

/// UHT specifier lookup is OrdinalIgnoreCase.
bool specNameEq(llvm::StringRef A, llvm::StringRef B) {
  if (A.size() != B.size())
    return false;
  for (size_t I = 0; I < A.size(); ++I)
    if (tolower(A[I]) != tolower(B[I]))
      return false;
  return true;
}

const UhtSpec *findUhtSpec(const std::vector<UhtSpec> &V, llvm::StringRef Name) {
  for (const UhtSpec &S : V)
    if (specNameEq(S.Name, Name))
      return &S;
  return nullptr;
}

//===----------------------------------------------------------------------===//
// Source scanning
//===----------------------------------------------------------------------===//

/// UE specifier macros and the names we complete for.
bool isUeSpecifierMacro(llvm::StringRef Name) {
  return Name == "UCLASS" || Name == "USTRUCT" || Name == "UENUM" ||
         Name == "UINTERFACE" || Name == "UFUNCTION" || Name == "UPROPERTY" ||
         Name == "UDELEGATE" || Name == "UPARAM";
}

/// Produce a same-length copy of Src with comments and string/char literal
/// contents blanked out (structure characters preserved). This makes paren
/// and comma scanning immune to `Category="A,B("` style contents.
std::string maskNonCode(llvm::StringRef Src) {
  std::string Out(Src.begin(), Src.end());
  enum class St { Code, LineComment, BlockComment, Str, Char, RawStr };
  St State = St::Code;
  size_t RawHashLen = 0;
  auto Blank = [&](size_t I) {
    if (Out[I] != '\n')
      Out[I] = ' ';
  };
  for (size_t I = 0; I < Out.size(); ++I) {
    char C = Src[I];
    switch (State) {
    case St::Code:
      if (C == '/' && I + 1 < Src.size() && Src[I + 1] == '/') {
        Blank(I);
        Blank(I + 1);
        State = St::LineComment;
        ++I;
      } else if (C == '/' && I + 1 < Src.size() && Src[I + 1] == '*') {
        Blank(I);
        Blank(I + 1);
        State = St::BlockComment;
        ++I;
      } else if (C == '"') {
        Blank(I);
        State = St::Str;
      } else if (C == '\'') {
        Blank(I);
        State = St::Char;
      } else if (C == 'R' && I + 1 < Src.size() && Src[I + 1] == '"' &&
                 I + 2 < Src.size() && Src[I + 2] == '(') {
        // Raw string R"delim( ... )delim" — find the opening paren.
        size_t J = I + 3, D0 = J;
        while (J < Src.size() && Src[J] != '(' && J - D0 < 16)
          ++J;
        if (J < Src.size() && Src[J] == '(') {
          for (size_t K = I; K <= J; ++K)
            Blank(K);
          State = St::RawStr;
          RawHashLen = J - D0; // delimiter length (chars between R" and ()
          I = J;
        }
      }
      break;
    case St::LineComment:
      Blank(I);
      if (C == '\n')
        State = St::Code;
      break;
    case St::BlockComment:
      Blank(I);
      if (C == '*' && I + 1 < Src.size() && Src[I + 1] == '/') {
        Blank(I + 1);
        State = St::Code;
        ++I;
      }
      break;
    case St::Str:
      Blank(I);
      if (C == '\\' && I + 1 < Src.size()) {
        Blank(I + 1);
        ++I;
      } else if (C == '"') {
        State = St::Code;
      }
      break;
    case St::Char:
      Blank(I);
      if (C == '\\' && I + 1 < Src.size()) {
        Blank(I + 1);
        ++I;
      } else if (C == '\'') {
        State = St::Code;
      }
      break;
    case St::RawStr: {
      Blank(I);
      // )delim" terminates; delim is RawHashLen chars before ')'.
      if (C == ')' && I + RawHashLen + 1 < Src.size() &&
          Src[I + 1 + RawHashLen] == '"') {
        for (size_t K = 1; K <= RawHashLen + 1 && I + K < Src.size(); ++K)
          Blank(I + K);
        I += RawHashLen + 1;
        State = St::Code;
      }
      break;
    }
    }
  }
  return Out;
}

struct MacroSpan {
  llvm::StringRef Name;
  size_t OpenParen;  // index of '('
  size_t CloseParen; // index of matching ')'
};

/// Find all UE specifier macro invocations in Masked (already masked).
std::vector<MacroSpan> findSpecifierMacros(llvm::StringRef Masked) {
  std::vector<MacroSpan> Out;
  for (size_t I = 0; I < Masked.size();) {
    if (!isalpha(Masked[I]) && Masked[I] != '_') {
      ++I;
      continue;
    }
    size_t J = I + 1;
    while (J < Masked.size() &&
           (isalnum(Masked[J]) || Masked[J] == '_'))
      ++J;
    llvm::StringRef Word = Masked.substr(I, J - I);
    // Skip if preceded by identifier char, '.', '>' (->) or ':' (:: *).
    bool Preceded =
        I > 0 && (isalnum(Masked[I - 1]) || Masked[I - 1] == '_' ||
                  Masked[I - 1] == '.' || Masked[I - 1] == '>' ||
                  Masked[I - 1] == ':');
    if (!Preceded && isUeSpecifierMacro(Word) && J < Masked.size() &&
        Masked[J] == '(') {
      // Match parens. If the close paren is missing (user is mid-typing),
      // bound the span at the next ';' '{' or '}' at argument depth — spec
      //ifier lists never contain those, so this keeps the span sane without
      // swallowing the rest of the file.
      int Depth = 0;
      size_t K = J;
      bool Closed = false;
      for (; K < Masked.size(); ++K) {
        char C = Masked[K];
        if (C == '(')
          ++Depth;
        else if (C == ')') {
          if (--Depth == 0) {
            Closed = true;
            break;
          }
        } else if (Depth == 1 && (C == ';' || C == '{' || C == '}')) {
          break; // unclosed invocation — K is the terminator
        }
      }
      if (Closed || K > J + 1) {
        Out.push_back({Word, J, K});
        I = Closed ? K + 1 : K;
        continue;
      }
    }
    I = J;
  }
  return Out;
}

/// Context for an offset strictly inside (OpenParen, CloseParen) of Masked.
/// Determines whether the offset is in a `meta=(...)` subgroup and extracts
/// the name/value context at that nesting level.
UeSpecifierContext analyzeArgs(llvm::StringRef Masked,
                               const MacroSpan &Span, size_t Offset) {
  UeSpecifierContext Ctx;
  Ctx.Macro = Span.Name.str();

  // Find a `meta = (` group at depth 1 containing Offset, if any.
  size_t MetaOpen = llvm::StringRef::npos, MetaClose = llvm::StringRef::npos;
  {
    int Depth = 0;
    for (size_t I = Span.OpenParen; I < Span.CloseParen && I < Masked.size();
         ++I) {
      char C = Masked[I];
      if (C == '(') {
        ++Depth;
        if (Depth == 2) {
          // Check whether this paren is preceded by `meta =` at depth 1.
          size_t P = I;
          while (P > Span.OpenParen && isspace(Masked[P - 1]))
            --P;
          bool IsMeta = false;
          if (P > Span.OpenParen && Masked[P - 1] == '=') {
            --P;
            while (P > Span.OpenParen && isspace(Masked[P - 1]))
              --P;
            size_t E = P;
            while (P > Span.OpenParen &&
                   (isalnum(Masked[P - 1]) || Masked[P - 1] == '_'))
              --P;
            IsMeta = specNameEq(Masked.substr(P, E - P), "meta");
          }
          // Match this group's close paren.
          int D2 = 0;
          size_t K = I;
          for (; K < Masked.size(); ++K) {
            if (Masked[K] == '(')
              ++D2;
            else if (Masked[K] == ')') {
              if (--D2 == 0)
                break;
            }
          }
          if (IsMeta && Offset > I && Offset <= K) {
            MetaOpen = I;
            MetaClose = K;
            break;
          }
          if (K < Masked.size()) {
            I = K;    // skip the whole nested group
            --Depth; // account for its close paren we jumped over
          }
        }
      } else if (C == ')') {
        --Depth;
      }
    }
  }

  // Working bounds: inside meta group if Offset is within it, else the
  // outer parens.
  size_t Lo = Span.OpenParen + 1;
  if (MetaOpen != llvm::StringRef::npos && Offset > MetaOpen &&
      Offset <= MetaClose) {
    Ctx.InMeta = true;
    Lo = MetaOpen + 1;
    (void)MetaClose;
  }

  // Walk backwards from Offset to find the current "segment": the text
  // since the last ',' or '(' at this nesting level.
  int Depth = 0;
  size_t SegStart = Lo;
  for (size_t I = Offset; I-- > Lo;) {
    char C = Masked[I];
    if (C == ')')
      ++Depth;
    else if (C == '(') {
      if (Depth == 0) {
        SegStart = I + 1;
        break;
      }
      --Depth;
    } else if (C == ',' && Depth == 0) {
      SegStart = I + 1;
      break;
    }
  }

  llvm::StringRef Seg = Masked.substr(SegStart, Offset - SegStart);
  Seg = Seg.rtrim(' ');
  // Is the segment `Ident = partial` or `Ident=`? Find top-level '='.
  int D2 = 0;
  size_t Eq = llvm::StringRef::npos;
  for (size_t I = 0; I < Seg.size(); ++I) {
    if (Seg[I] == '(')
      ++D2;
    else if (Seg[I] == ')')
      --D2;
    else if (Seg[I] == '=' && D2 == 0)
      Eq = I;
  }
  if (Eq != llvm::StringRef::npos) {
    Ctx.ValueKey = Seg.substr(0, Eq).rtrim(' ').str();
    Ctx.Partial = Seg.substr(Eq + 1).rtrim(' ').str();
  } else {
    Ctx.Partial = Seg.str();
  }
  // Strip a leading partial-word boundary: Partial may contain spaces if
  // the segment was e.g. `BlueprintCallable ` — keep only trailing word.
  size_t W0 = Ctx.Partial.find_last_of(" \t");
  if (W0 != std::string::npos)
    Ctx.Partial = Ctx.Partial.substr(W0 + 1);
  // Trim Ctx.ValueKey to its trailing identifier too.
  size_t K0 = Ctx.ValueKey.find_last_of(" \t");
  if (K0 != std::string::npos)
    Ctx.ValueKey = Ctx.ValueKey.substr(K0 + 1);

  // Token range for the completion textEdit: from the start of the partial
  // word through the end of the identifier under/after the cursor.
  Ctx.TokenBegin = Ctx.Partial.empty() ? Offset : Offset - Ctx.Partial.size();
  Ctx.TokenEnd = Offset;
  while (Ctx.TokenEnd < Masked.size() &&
         (isalnum(Masked[Ctx.TokenEnd]) || Masked[Ctx.TokenEnd] == '_'))
    ++Ctx.TokenEnd;
  return Ctx;
}

//===----------------------------------------------------------------------===//
// Specifier-use parsing for diagnostics
//===----------------------------------------------------------------------===//

/// One top-level specifier occurrence inside a macro invocation.
struct SpecUse {
  llvm::StringRef Written;   // as written (masked source)
  llvm::StringRef Canon;     // canonical table name, "" if unknown
  const UhtSpec *Spec = nullptr;
  size_t NameBegin = 0, NameEnd = 0;
  bool HasEq = false;        // `=` present after the name
  bool ValueIsList = false;  // value is `(...)` (with or without `=`)
  int ListItems = -1;        // top-level items inside the list, -1 unknown
  std::string Value;         // masked value text (trimmed) for flag checks
};

/// Count top-level comma-separated items inside Masked[Open+1, Close).
int countListItems(llvm::StringRef Masked, size_t Open, size_t Close) {
  // Find matching close for Open.
  int Depth = 0;
  size_t End = Masked.size();
  for (size_t I = Open; I < Masked.size(); ++I) {
    if (Masked[I] == '(')
      ++Depth;
    else if (Masked[I] == ')') {
      if (--Depth == 0) {
        End = I;
        break;
      }
    }
  }
  if (Close != llvm::StringRef::npos && Close < End)
    End = Close;
  int Commas = 0;
  bool Any = false;
  Depth = 0;
  for (size_t I = Open + 1; I < End; ++I) {
    char C = Masked[I];
    if (C == '(')
      ++Depth;
    else if (C == ')')
      --Depth;
    else if (C == ',' && Depth == 0)
      ++Commas;
    else if (!isspace(C))
      Any = true;
  }
  return Any ? Commas + 1 : 0;
}

/// Parse every top-level comma-separated segment of Span's argument list
/// into a SpecUse (name + value shape). Works on the masked source.
std::vector<SpecUse> parseSpecUses(llvm::StringRef Masked,
                                   const MacroSpan &Span,
                                   const std::vector<UhtSpec> &Table) {
  std::vector<SpecUse> Out;
  size_t End = std::min(Span.CloseParen, Masked.size());
  int Depth = 0;
  size_t Seg = Span.OpenParen + 1;
  auto Flush = [&](size_t B, size_t E) {
    size_t I = B;
    while (I < E && isspace(Masked[I]))
      ++I;
    if (I >= E || !(isalpha(Masked[I]) || Masked[I] == '_'))
      return;
    size_t J = I + 1;
    while (J < E && (isalnum(Masked[J]) || Masked[J] == '_'))
      ++J;
    SpecUse U;
    U.Written = Masked.substr(I, J - I);
    U.NameBegin = I;
    U.NameEnd = J;
    U.Spec = findUhtSpec(Table, U.Written);
    U.Canon = U.Spec ? U.Spec->Name : "";

    // Analyze what follows the name: `=`, `(...)`, or nothing.
    size_t P = J;
    while (P < E && isspace(Masked[P]))
      ++P;
    if (P < E && Masked[P] == '=') {
      U.HasEq = true;
      ++P;
      while (P < E && isspace(Masked[P]))
        ++P;
    }
    if (P < E && Masked[P] == '(') {
      U.ValueIsList = true;
      U.ListItems = countListItems(Masked, P, E);
      // Value text for flag checks: inner of the list is rarely needed;
      // keep the whole parenthesized text trimmed.
      size_t Q = P;
      int D = 0;
      for (; Q < E; ++Q) {
        if (Masked[Q] == '(')
          ++D;
        else if (Masked[Q] == ')') {
          if (--D == 0)
            break;
        }
      }
      U.Value = Masked.substr(P, std::min(Q + 1, E) - P).str();
    } else {
      U.Value = Masked.substr(P, E - P).rtrim(' ').str();
    }
    Out.push_back(std::move(U));
  };
  for (size_t I = Span.OpenParen + 1; I < End; ++I) {
    char C = Masked[I];
    if (C == '(') {
      ++Depth;
    } else if (C == ')') {
      if (Depth == 0) {
        Flush(Seg, I);
        return Out;
      }
      --Depth;
    } else if (C == ',' && Depth == 0) {
      Flush(Seg, I);
      Seg = I + 1;
    }
  }
  Flush(Seg, End);
  return Out;
}

bool hasSpec(const std::vector<SpecUse> &Uses, llvm::StringRef Canon) {
  for (const SpecUse &U : Uses)
    if (U.Canon == Canon)
      return true;
  return false;
}

//===----------------------------------------------------------------------===//
// AST-assisted checks (type-dependent UHT rules)
//===----------------------------------------------------------------------===//

/// Collect VarDecl/FieldDecl begin offsets (byte offsets into the main
/// file) for every declarator in the TU, sorted by offset.
void collectMainFileDecls(
    const DeclContext *DC, const SourceManager &SM,
    std::vector<std::pair<uint32_t, const DeclaratorDecl *>> &Out) {
  for (const Decl *D : DC->decls()) {
    const DeclaratorDecl *DD = dyn_cast<DeclaratorDecl>(D);
    if (DD && DD->getBeginLoc().isValid() &&
        SM.isWrittenInMainFile(DD->getBeginLoc()))
      Out.push_back({SM.getFileOffset(DD->getBeginLoc()), DD});
    if (const auto *ND = dyn_cast<NamespaceDecl>(D))
      collectMainFileDecls(ND, SM, Out);
    else if (const auto *RD = dyn_cast<RecordDecl>(D))
      collectMainFileDecls(RD, SM, Out);
    else if (const auto *FD = dyn_cast<FunctionDecl>(D)) {
      // Parameters are not in decls() — collect them explicitly.
      collectMainFileDecls(FD, SM, Out);
      for (const ParmVarDecl *P : FD->parameters())
        if (P->getBeginLoc().isValid() &&
            SM.isWrittenInMainFile(P->getBeginLoc()))
          Out.push_back({SM.getFileOffset(P->getBeginLoc()), P});
    } else if (const auto *LD = dyn_cast<LinkageSpecDecl>(D))
      collectMainFileDecls(LD, SM, Out);
  }
}

/// The declarator immediately following a macro invocation's close paren —
/// i.e. the member/function the UPROPERTY/UFUNCTION annotates.
const DeclaratorDecl *
declAfterOffset(const std::vector<std::pair<uint32_t, const DeclaratorDecl *>>
                    &Decls,
                size_t Offset) {
  auto It = std::lower_bound(Decls.begin(), Decls.end(), (uint32_t)Offset,
                             [](const auto &E, uint32_t V) {
                               return E.first < V;
                             });
  return It != Decls.end() ? It->second : nullptr;
}

bool isTemplateNamed(const TemplateName &TN, llvm::StringRef Name) {
  const auto *TD = TN.getAsTemplateDecl();
  return TD && TD->getName() == Name;
}

/// Canonical class-template specialization with the given template name —
/// covers `TMulticastDelegate<...>`/`TDynamicMulticastDelegate<...>` whose
/// canonical type is a RecordType, not a TemplateSpecializationType.
bool recordTemplateNamed(const CXXRecordDecl *RD, llvm::StringRef Name) {
  const auto *CTSD = dyn_cast<ClassTemplateSpecializationDecl>(RD);
  return CTSD && CTSD->getSpecializedTemplate()->getName() == Name;
}

bool isMulticastTemplateType(QualType T) {
  QualType Canon = T.getCanonicalType();
  if (const auto *TST = Canon->getAs<TemplateSpecializationType>())
    if (isTemplateNamed(TST->getTemplateName(), "TMulticastDelegate") ||
        isTemplateNamed(TST->getTemplateName(), "TDynamicMulticastDelegate"))
      return true;
  if (const auto *RD = Canon->getAsCXXRecordDecl())
    if (recordTemplateNamed(RD, "TMulticastDelegate") ||
        recordTemplateNamed(RD, "TDynamicMulticastDelegate"))
      return true;
  return false;
}

/// Does this type denote a multicast delegate? Covers both shapes UE
/// generates: `TMulticastDelegate<...>` (typedef) and classes deriving
/// from `TDynamicMulticastDelegate<...>` (DECLARE_DYNAMIC_MULTICAST_*).
bool isMulticastDelegateType(QualType T) {
  if (isMulticastTemplateType(T))
    return true;
  QualType Canon = T.getCanonicalType();
  if (const auto *RD = Canon->getAsCXXRecordDecl()) {
    for (const CXXBaseSpecifier &B : RD->bases())
      if (isMulticastTemplateType(B.getType()))
        return true;
  }
  return false;
}

//===----------------------------------------------------------------------===//
// Property-type classification (UHT PropertyCaps approximation)
//===----------------------------------------------------------------------===//

enum class UePropKind {
  Unknown,   // can't tell — don't diagnose
  NotObject, // scalar/enum/string/struct — definitely not a UObject
  UObject,   // raw UObject-derived pointer/reference (incl. in containers)
  UClass,    // UClass*/TSubclassOf — config OK, not instanced
  SoftWeak,  // TSoftObjectPtr/TWeakObjectPtr — not instanced, config OK
  Interface, // interface pointer — no config
};

bool cxxRecordDerivesFrom(const CXXRecordDecl *RD, llvm::StringRef Name,
                          unsigned Depth = 0) {
  if (!RD || Depth > 8)
    return false;
  if (RD->getName() == Name)
    return true;
  for (const CXXBaseSpecifier &B : RD->bases()) {
    const auto *BRD = B.getType()->getAsCXXRecordDecl();
    // Canonicalize through typedefs.
    if (!BRD)
      BRD = B.getType().getCanonicalType()->getAsCXXRecordDecl();
    if (cxxRecordDerivesFrom(BRD, Name, Depth + 1))
      return true;
  }
  return false;
}

/// Classify the ultimate value type of a UPROPERTY for the UHT
/// CanBeInstanced/CanHaveConfig rules. Containers recurse into their
/// element (TMap uses the value type), pointers/references are stripped.
UePropKind classifyPropValueType(QualType T, unsigned Depth = 0) {
  if (Depth > 6 || T.isNull())
    return UePropKind::Unknown;
  const Type *TP = T.getCanonicalType().getTypePtrOrNull();
  if (!TP)
    return UePropKind::Unknown;

  if (TP->isPointerType() || TP->isReferenceType() ||
      TP->isMemberPointerType())
    return classifyPropValueType(TP->getPointeeType(), Depth + 1);
  if (TP->isArrayType())
    return classifyPropValueType(TP->getAsArrayTypeUnsafe()->getElementType(),
                                 Depth + 1);
  if (TP->isEnumeralType() || TP->isBuiltinType())
    return UePropKind::NotObject;

  const auto *RD = TP->getAsCXXRecordDecl();
  if (!RD)
    return UePropKind::Unknown;

  // Class template specializations: containers and smart pointers.
  if (const auto *CTSD = dyn_cast<ClassTemplateSpecializationDecl>(RD)) {
    llvm::StringRef TN = CTSD->getSpecializedTemplate()->getName();
    if (TN == "TArray" || TN == "TSet" || TN == "TInlineSet" ||
        TN == "TSparseArray" || TN == "TChunkedArray" || TN == "TStaticArray") {
      if (CTSD->getTemplateArgs().size() >= 1)
        return classifyPropValueType(CTSD->getTemplateArgs()[0].getAsType(),
                                     Depth + 1);
      return UePropKind::Unknown;
    }
    if (TN == "TMap") {
      if (CTSD->getTemplateArgs().size() >= 2)
        return classifyPropValueType(CTSD->getTemplateArgs()[1].getAsType(),
                                     Depth + 1);
      return UePropKind::Unknown;
    }
    if (TN == "TObjectPtr") {
      if (CTSD->getTemplateArgs().size() >= 1)
        return classifyPropValueType(CTSD->getTemplateArgs()[0].getAsType(),
                                     Depth + 1);
      return UePropKind::Unknown;
    }
    if (TN == "TSoftObjectPtr" || TN == "TSoftClassPtr" || TN == "TWeakObjectPtr" ||
        TN == "TPersistentObjectPtr")
      return UePropKind::SoftWeak;
    if (TN == "TSubclassOf")
      return UePropKind::UClass;
    if (TN == "TScriptInterface")
      return UePropKind::Interface;
    // Other templates (TOptional, custom) — be conservative.
    return UePropKind::Unknown;
  }

  if (cxxRecordDerivesFrom(RD, "UClass"))
    return UePropKind::UClass;
  if (cxxRecordDerivesFrom(RD, "UObject"))
    return UePropKind::UObject;
  if (cxxRecordDerivesFrom(RD, "UInterface"))
    return UePropKind::Interface;
  return UePropKind::NotObject;
}

//===----------------------------------------------------------------------===//
// Enclosing-type detection
//===----------------------------------------------------------------------===//

bool findTypeBody(llvm::StringRef Masked, const MacroSpan &Span,
                  size_t &BodyBegin, size_t &BodyEnd);

enum class UeEncKind { None, Class, Struct, Enum, Interface };

/// Innermost UE type body containing Offset, if any. Optionally returns
/// the body's brace range.
UeEncKind enclosingKind(const std::vector<MacroSpan> &Spans,
                        llvm::StringRef Masked, size_t Offset,
                        size_t *OutB = nullptr, size_t *OutE = nullptr) {
  size_t Best = std::numeric_limits<size_t>::max();
  UeEncKind Kind = UeEncKind::None;
  size_t KB = 0, KE = 0;
  for (const MacroSpan &T : Spans) {
    size_t B, E;
    if (!findTypeBody(Masked, T, B, E))
      continue;
    if (Offset > B && Offset < E && E - B < Best) {
      Best = E - B;
      KB = B;
      KE = E;
      Kind = T.Name == "UCLASS"   ? UeEncKind::Class
             : T.Name == "USTRUCT" ? UeEncKind::Struct
             : T.Name == "UENUM"   ? UeEncKind::Enum
             : T.Name == "UINTERFACE" ? UeEncKind::Interface
                                   : UeEncKind::None;
    }
  }
  if (OutB && OutE && Kind != UeEncKind::None) {
    *OutB = KB;
    *OutE = KE;
  }
  return Kind;
}

/// Specifier-derived flags of a UFUNCTION, used to validate references to
/// it (BlueprintGetter/Setter, ReplicatedUsing) and UPARAM rules.
struct UeFuncInfo {
  bool Net = false;         // any client/server/netmulticast/remote
  bool ServiceRequest = false;
  bool ServiceResponse = false;
  bool BlueprintCallable = false;
  bool BlueprintPure = false;
  bool BlueprintEvent = false; // implementable or native event
};

using UeFuncMap = std::map<const FunctionDecl *, UeFuncInfo>;

/// Everything the AST provides for semantic checks, bundled so
/// validateMacroUse stays readable. All fields may be null/empty when no
/// AST is available (e.g. failed parses).
struct UeAstInfo {
  const std::vector<std::pair<uint32_t, const DeclaratorDecl *>> *Decls =
      nullptr;
  const UeFuncMap *FuncMap = nullptr;
  const std::set<std::string> *RecordNames = nullptr;
  const SourceManager *SM = nullptr;
  bool EngineModule = false; // file lives under Engine/Source
};

/// Names of all CXXRecordDecls in the main file (for Within= checks).
void collectRecordNames(const DeclContext *DC,
                        std::set<std::string> &Out) {
  for (const Decl *D : DC->decls()) {
    if (const auto *RD = dyn_cast<CXXRecordDecl>(D))
      Out.insert(RD->getName().str());
    if (const auto *ND = dyn_cast<NamespaceDecl>(D))
      collectRecordNames(ND, Out);
    else if (const auto *RD = dyn_cast<RecordDecl>(D))
      collectRecordNames(RD, Out);
    else if (const auto *FD = dyn_cast<FunctionDecl>(D)) {
      if (FD->hasBody())
        collectRecordNames(FD, Out);
    } else if (const auto *LD = dyn_cast<LinkageSpecDecl>(D))
      collectRecordNames(LD, Out);
  }
}

/// Scan `meta=(...)` groups inside a macro invocation and hint when a
/// "key" is actually a reflection specifier name — a common mistake,
/// since meta keys and specifiers look alike.
void checkMetaKeys(llvm::StringRef Contents, llvm::StringRef FileName,
                   const MacroSpan &Span, llvm::StringRef Masked,
                   const std::vector<UhtSpec> &Table, std::vector<Diag> &Out) {
  // Find `meta = (` groups at argument depth 1. We start inside the macro's
  // parens, so argument depth is already 1.
  int Depth = 1;
  for (size_t I = Span.OpenParen + 1; I < Span.CloseParen &&
                                 I < Masked.size();
       ++I) {
    char C = Masked[I];
    if (C == '(') {
      ++Depth;
      continue;
    }
    if (C == ')') {
      --Depth;
      continue;
    }
    if (Depth != 1 || !(isalpha(C) || C == '_'))
      continue;
    // Candidate identifier at depth 1 — check for `meta = (`.
    size_t J = I + 1;
    while (J < Masked.size() && (isalnum(Masked[J]) || Masked[J] == '_'))
      ++J;
    if (!specNameEq(Masked.substr(I, J - I), "meta")) {
      I = J - 1;
      continue;
    }
    size_t P = J;
    while (P < Masked.size() && isspace(Masked[P]))
      ++P;
    if (P >= Masked.size() || Masked[P] != '=') {
      I = J - 1;
      continue;
    }
    ++P;
    while (P < Masked.size() && isspace(Masked[P]))
      ++P;
    if (P >= Masked.size() || Masked[P] != '(') {
      I = J - 1;
      continue;
    }
    // Match the meta group's close paren.
    int D2 = 0;
    size_t K = P;
    for (; K < Masked.size(); ++K) {
      if (Masked[K] == '(')
        ++D2;
      else if (Masked[K] == ')') {
        if (--D2 == 0)
          break;
      }
    }
    if (K >= Masked.size())
      break;
    // Iterate top-level segments inside (P, K): each `Key` or `Key=...`.
    int GD = 0;
    size_t Seg = P + 1;
    auto CheckKey = [&](size_t B, size_t E) {
      size_t A = B;
      while (A < E && isspace(Masked[A]))
        ++A;
      size_t Z = A;
      while (Z < E && (isalnum(Masked[Z]) || Masked[Z] == '_'))
        ++Z;
      if (Z == A)
        return;
      llvm::StringRef Key = Masked.substr(A, Z - A);
      for (const UhtSpec &S : Table)
        if (specNameEq(Key, S.Name)) {
          Diag D;
          D.Source = Diag::Clangd;
          D.Severity = DiagnosticsEngine::Remark;
          D.InsideMainFile = true;
          D.File = FileName.str();
          D.AbsFile = FileName.str();
          D.Message =
              "'" + Key.str() +
              "' is a reflection specifier, not a meta key — did you mean "
              "to move it outside meta=(...)?";
          D.Range = {offsetToPosition(Contents, A),
                     offsetToPosition(Contents, Z)};
          Out.push_back(std::move(D));
          return;
        }
    };
    for (size_t M = P + 1; M <= K; ++M) {
      char MC = M < K ? Masked[M] : ',';
      if (MC == '(') {
        ++GD;
      } else if (MC == ')') {
        --GD;
      } else if ((MC == ',' && GD == 0) || M == K) {
        CheckKey(Seg, M);
        Seg = M + 1;
      }
    }
    I = K;
  }
}

} // namespace

std::optional<UeSpecifierContext>
detectUeSpecifierContext(llvm::StringRef Contents, Position Pos) {
  auto Offset = positionToOffset(Contents, Pos,
                                 /*AllowColumnsBeyondLineLength=*/true);
  if (!Offset || *Offset >= Contents.size())
    return std::nullopt;
  std::string Masked = maskNonCode(Contents);
  auto Spans = findSpecifierMacros(Masked);
  // Innermost span strictly containing the offset.
  const MacroSpan *Best = nullptr;
  for (const MacroSpan &S : Spans) {
    // `<= CloseParen`: a cursor parked just before the closing ')' (the
    // common `UPROPERTY(|)` / `..., |)` case) is still inside the arg list.
    if (*Offset > S.OpenParen && *Offset <= S.CloseParen &&
        (!Best || (S.CloseParen - S.OpenParen) <
                       (Best->CloseParen - Best->OpenParen)))
      Best = &S;
  }
  if (!Best)
    return std::nullopt;
  auto Ctx = analyzeArgs(Masked, *Best, *Offset);
  Ctx.TokenRange = Range{offsetToPosition(Contents, Ctx.TokenBegin),
                         offsetToPosition(Contents, Ctx.TokenEnd)};
  return Ctx;
}

namespace {

CodeCompletion makeCompletion(llvm::StringRef Name, llvm::StringRef Doc,
                              CompletionItemKind Kind,
                              llvm::StringRef SnippetSuffix = "",
                              std::optional<Range> TokenRange =
                                  std::nullopt) {
  CodeCompletion Item;
  Item.Name = Name.str();
  Item.FilterText = Name.str();
  Item.Kind = Kind;
  Item.SnippetSuffix = SnippetSuffix.str();
  if (TokenRange)
    Item.CompletionTokenRange = *TokenRange;
  if (!Doc.empty()) {
    markup::Document D;
    D.addParagraph().appendText(Doc);
    Item.Documentation = std::move(D);
  }
  return Item;
}

llvm::StringRef snippetForKind(UhtVal Kind) {
  switch (Kind) {
  case UhtVal::None:
    return "";
  case UhtVal::Str:
  case UhtVal::OptStr:
  case UhtVal::SingleStr:
    return "=${0}";
  case UhtVal::StrList:
  case UhtVal::NonEmptyStrList:
  case UhtVal::KVList:
  case UhtVal::OptEqKVList:
    return "=(${0})";
  }
  return "";
}

} // namespace

std::vector<CodeCompletion>
ueSpecifierCompletions(const UeSpecifierContext &Ctx) {
  std::vector<CodeCompletion> Out;

  if (Ctx.InMeta) {
    for (const SpecEntry &E : kMeta)
      Out.push_back(makeCompletion(E.Name, E.Doc,
                                   CompletionItemKind::Property, "",
                                   Ctx.TokenRange));
    return Out;
  }

  if (!Ctx.ValueKey.empty()) {
    // Value position: offer known values for keys we understand.
    if (specNameEq(Ctx.ValueKey, "config")) {
      for (const auto &[V, D] : configValues())
        Out.push_back(makeCompletion(V, D, CompletionItemKind::Value, "",
                                     Ctx.TokenRange));
      return Out;
    }
    return {}; // unknown value domain → let caller fall back
  }

  for (const UhtSpec &S : specsForMacro(Ctx.Macro)) {
    Out.push_back(makeCompletion(S.Name, S.Doc,
                                 CompletionItemKind::Property,
                                 snippetForKind(S.Kind), Ctx.TokenRange));
  }
  return Out;
}

std::optional<std::string>
ueSpecifierDocumentation(llvm::StringRef Contents, Position Pos) {
  auto Ctx = detectUeSpecifierContext(Contents, Pos);
  if (!Ctx)
    return std::nullopt;
  // Figure out the token under the cursor: scan the masked segment around
  // the offset for the identifier being hovered.
  std::string Masked = maskNonCode(Contents);
  auto Offset = positionToOffset(Contents, Pos,
                                 /*AllowColumnsBeyondLineLength=*/true);
  if (!Offset)
    return std::nullopt;
  size_t O = *Offset;
  // Expand to the identifier boundaries around O.
  auto IsId = [](char C) { return isalnum(C) || C == '_'; };
  size_t B = O, E = O;
  while (B > 0 && IsId(Masked[B - 1]))
    --B;
  while (E < Masked.size() && IsId(Masked[E]))
    ++E;
  if (B == E)
    return std::nullopt;
  std::string TokStr = Masked.substr(B, E - B);
  llvm::StringRef Tok = TokStr;

  if (Ctx->InMeta) {
    for (const SpecEntry &S : kMeta)
      if (specNameEq(Tok, S.Name))
        return std::string(S.Doc);
    if (specNameEq(Ctx->ValueKey, "config"))
      for (const auto &[V, D] : configValues())
        if (specNameEq(Tok, V))
          return std::string(D);
    return std::nullopt;
  }

  for (const UhtSpec &S : specsForMacro(Ctx->Macro))
    if (specNameEq(Tok, S.Name))
      return S.Doc[0] ? std::string(S.Doc)
                      : std::string("UE specifier");
  if (specNameEq(Ctx->ValueKey, "config"))
    for (const auto &[V, D] : configValues())
      if (specNameEq(Tok, V))
        return std::string(D);
  return std::nullopt;
}

namespace {

Diag makeSpecDiag(llvm::StringRef Contents, llvm::StringRef FileName,
                  DiagnosticsEngine::Level Sev, llvm::StringRef Msg,
                  size_t Begin, size_t End) {
  Diag D;
  D.Source = Diag::Clangd;
  D.Severity = Sev;
  D.InsideMainFile = true;
  D.File = FileName.str();
  D.AbsFile = FileName.str();
  D.Message = Msg.str();
  D.Range = {offsetToPosition(Contents, Begin),
             offsetToPosition(Contents, End)};
  return D;
}

/// Case-insensitive "is this written specifier one of Canon...".
bool isAny(const SpecUse &U, std::initializer_list<const char *> Names) {
  for (const char *N : Names)
    if (U.Canon == N)
      return true;
  return false;
}

/// Value of a specifier written as `=false`/`=0` (BlueprintPure-style
/// negation). Masked source keeps identifiers, blanks string literals.
bool isFalseValue(const SpecUse &U) {
  llvm::StringRef V = U.Value;
  V = V.trim();
  if (V.starts_with("("))
    V = V.drop_front().take_while([](char C) { return C != ')'; }).trim();
  V = V.trim();
  if (V.ends_with(")"))
    V = V.drop_back().rtrim();
  return specNameEq(V, "false") || specNameEq(V, "0");
}

/// Body range {Begin,End} of a type macro's `{...}` (brace-matched on the
/// masked source). Begin/End are offsets of the braces.
bool findTypeBody(llvm::StringRef Masked, const MacroSpan &Span,
                  size_t &BodyBegin, size_t &BodyEnd) {
  if (Span.Name != "UCLASS" && Span.Name != "USTRUCT" && Span.Name !=
                               "UENUM" && Span.Name != "UINTERFACE")
    return false;
  // First '{' or ';' after the arg list — ';' means a declaration w/o body.
  size_t I = Span.CloseParen + 1;
  while (I < Masked.size() && Masked[I] != '{' && Masked[I] != ';' &&
         Masked[I] != '}')
    ++I;
  if (I >= Masked.size() || Masked[I] != '{')
    return false;
  int Depth = 0;
  for (size_t K = I; K < Masked.size(); ++K) {
    if (Masked[K] == '{')
      ++Depth;
    else if (Masked[K] == '}') {
      if (--Depth == 0) {
        BodyBegin = I;
        BodyEnd = K;
        return true;
      }
    }
  }
  return false;
}

/// Extract UHT-equivalent flags from a UFUNCTION's specifier uses.
UeFuncInfo funcInfoFromUses(const std::vector<SpecUse> &Uses) {
  UeFuncInfo I;
  bool SawPure = false, SawImpure = false;
  for (const SpecUse &U : Uses) {
    if (isAny(U, {"Client", "Server", "NetMulticast", "Remote"}))
      I.Net = true;
    if (U.Canon == "ServiceRequest") {
      I.Net = true;
      I.ServiceRequest = true;
    }
    if (U.Canon == "ServiceResponse") {
      I.Net = true;
      I.ServiceResponse = true;
    }
    if (U.Canon == "BlueprintCallable")
      I.BlueprintCallable = true;
    if (U.Canon == "BlueprintImplementableEvent" ||
        U.Canon == "BlueprintNativeEvent")
      I.BlueprintEvent = true;
    if (U.Canon == "BlueprintPure") {
      if (isFalseValue(U))
        SawImpure = true;
      else
        SawPure = true;
    }
  }
  I.BlueprintPure = SawPure && !SawImpure;
  return I;
}

/// First FunctionDecl named Name whose begin offset lies in [B,E).
const FunctionDecl *findFunctionInRange(
    const std::vector<std::pair<uint32_t, const DeclaratorDecl *>> &Decls,
    size_t B, size_t E, llvm::StringRef Name) {
  auto It = std::lower_bound(Decls.begin(), Decls.end(), (uint32_t)B,
                             [](const auto &E2, uint32_t V) {
                               return E2.first < V;
                             });
  for (; It != Decls.end() && It->first < E; ++It) {
    if (const auto *FD = dyn_cast<FunctionDecl>(It->second))
      if (FD->getName() == Name)
        return FD;
  }
  return nullptr;
}

/// Any declarator named Name with begin offset in [B,E) — used to prove a
/// Within= name exists but isn't a class.
bool anyDeclNamedInRange(
    const std::vector<std::pair<uint32_t, const DeclaratorDecl *>> &Decls,
    size_t B, size_t E, llvm::StringRef Name) {
  auto It = std::lower_bound(Decls.begin(), Decls.end(), (uint32_t)B,
                             [](const auto &E2, uint32_t V) {
                               return E2.first < V;
                             });
  for (; It != Decls.end() && It->first < E; ++It)
    if (It->second->getName() == Name)
      return true;
  return false;
}

/// Is this property type an array (TArray or C array)?
bool isArrayPropType(QualType T) {
  const Type *TP = T.getCanonicalType().getTypePtrOrNull();
  if (!TP)
    return false;
  if (TP->isArrayType())
    return true;
  const auto *RD = TP->getAsCXXRecordDecl();
  const auto *CTSD = RD ? dyn_cast<ClassTemplateSpecializationDecl>(RD)
                        : nullptr;
  return CTSD && CTSD->getSpecializedTemplate()->getName() == "TArray";
}

/// UHT accessor checks compare the underlying *value* type: `T`, `const T`,
/// `T&`, `const T&` and `T&&` are all accepted where the property type is `T`
/// (e.g. OnRep_Health(const FGameplayAttributeData&) is valid UE).
bool sameValueType(QualType A, QualType B) {
  if (A.isNull() || B.isNull())
    return false;
  const Type *AT = A.getCanonicalType().getTypePtrOrNull();
  const Type *BT = B.getCanonicalType().getTypePtrOrNull();
  if (!AT || !BT)
    return false;
  QualType VA = AT->isReferenceType() ? AT->getPointeeType().getCanonicalType()
                                    : A.getCanonicalType();
  QualType VB = BT->isReferenceType() ? BT->getPointeeType().getCanonicalType()
                                    : B.getCanonicalType();
  return VA.getUnqualifiedType() == VB.getUnqualifiedType();
}

/// Non-const lvalue reference parameter (banned on replicated functions).
bool isNonConstRefParam(const ParmVarDecl *P) {
  const Type *TP = P->getType().getCanonicalType().getTypePtrOrNull();
  if (!TP || !TP->isLValueReferenceType())
    return false;
  return !TP->getPointeeType().isConstQualified();
}

/// Validate a BlueprintGetter/Setter or ReplicatedUsing reference on a
/// UPROPERTY. TargetFn is the FunctionDecl found in the class (may be
/// null); Info is its UHT flag set when it is a UFUNCTION.
void validateNamedFunctionRef(llvm::StringRef Contents,
                              llvm::StringRef FileName,
                              const SpecUse &Ref, llvm::StringRef RefKind,
                              QualType PropType, bool PropIsArray,
                              const FunctionDecl *TargetFn,
                              const UeFuncInfo *Info, bool TargetIsUfun,
                              llvm::StringRef PropTypeStr,
                              std::vector<Diag> &Out) {
  auto Err = [&](const llvm::Twine &Msg) {
    Out.push_back(makeSpecDiag(Contents, FileName, DiagnosticsEngine::Error,
                               Msg.str(), Ref.NameBegin, Ref.NameEnd));
  };
  if (!TargetFn) {
    // Not in this class — could be a parent class or another file; UHT
    // searches the hierarchy, so only diagnose when we can prove absence
    // is impossible to determine. Skip.
    return;
  }
  if (!TargetIsUfun) {
    // A same-named method exists but it isn't a UFUNCTION — UHT's function
    // lookup won't find it.
    if (RefKind == "repnotify")
      Err("Replication notification function '" + Ref.Value +
          "' not found");
    else
      Err("Blueprint Property " + RefKind + " function '" + Ref.Value +
          "' not found");
    return;
  }
  llvm::StringRef FN = TargetFn->getName();
  size_t NP = TargetFn->param_size();
  const ParmVarDecl *P0 =
      NP >= 1 ? TargetFn->getParamDecl(0) : nullptr;
  const ParmVarDecl *P1 =
      NP >= 2 ? TargetFn->getParamDecl(1) : nullptr;

  if (RefKind == "getter") {
    if (NP != 0)
      Err("Blueprint Property getter function '" + FN.str() +
          "' must not have parameters.");
    if (TargetFn->getReturnType()->isVoidType() ||
        !sameValueType(TargetFn->getReturnType(), PropType))
      Err("Blueprint Property getter function '" + FN.str() +
          "' must have return value of type '" + PropTypeStr + "'.");
    if (Info->BlueprintEvent)
      Err("Blueprint Property getter function '" + FN.str() +
          "' cannot be a blueprint event.");
    if (!Info->BlueprintPure)
      Err("Blueprint Property getter function '" + FN.str() +
          "' must be pure.");
  } else if (RefKind == "setter") {
    if (!TargetFn->getReturnType()->isVoidType())
      Err("Blueprint Property setter function '" + FN.str() +
          "' must not have a return value.");
    if (NP != 1 || !P0 || !sameValueType(P0->getType(), PropType))
      Err("Blueprint Property setter function '" + FN.str() +
          "' must have exactly one parameter of type '" + PropTypeStr + "'.");
    if (Info->BlueprintEvent)
      Err("Blueprint Property setter function '" + FN.str() +
          "' cannot be a blueprint event.");
    if (!Info->BlueprintCallable)
      Err("Blueprint Property setter function '" + FN.str() +
          "' must be a blueprint callable.");
    if (Info->BlueprintPure)
      Err("Blueprint Property setter function '" + FN.str() +
          "' must not be pure.");
  } else { // repnotify
    if (!TargetFn->getReturnType()->isVoidType())
      Err("Replication notification function '" + FN.str() +
          "' must not have a return value.");
    unsigned MaxP = PropIsArray ? 2 : 1;
    if (NP > MaxP)
      Err("Replication notification function '" + FN.str() +
          "' has too many parameters.");
    if (NP >= 1 && P0 && !sameValueType(P0->getType(), PropType))
      Err("Replication notification function '" + FN.str() +
          "' first (optional) parameter must be of type '" + PropTypeStr +
          "'.");
    // Second param must be const TArray<uint8>& — approximated as a const
    // reference; full check needs the element type.
    if (NP >= 2 && P1) {
      const Type *PT = P1->getType().getCanonicalType().getTypePtrOrNull();
      bool Ok = PT && PT->isLValueReferenceType() &&
                PT->getPointeeType().isConstQualified();
      if (!Ok)
        Err("Replication notification function '" + FN.str() +
            "' second (optional) parameter must be of type "
            "'const TArray<uint8>&'.");
    }
  }
}

/// Emit UHT-parity diagnostics for one macro invocation.
void validateMacroUse(llvm::StringRef Contents, llvm::StringRef FileName,
                      const MacroSpan &Span, llvm::StringRef Masked,
                      const std::vector<MacroSpan> &AllSpans,
                      const UeAstInfo *Ast, std::vector<Diag> &Out) {
  const auto *Decls = Ast ? Ast->Decls : nullptr;
  const auto *FuncMap = Ast ? Ast->FuncMap : nullptr;
  const auto *SM = Ast ? Ast->SM : nullptr;
  const std::vector<UhtSpec> &Table = specsForMacro(Span.Name);
  std::vector<SpecUse> Uses = parseSpecUses(Masked, Span, Table);

  // Enclosing UE type for member-level rules (struct restrictions,
  // interface rules, FieldNotify placement).
  UeEncKind Enc = UeEncKind::None;
  if (Span.Name == "UPROPERTY" || Span.Name == "UFUNCTION" ||
      Span.Name == "UDELEGATE")
    Enc = enclosingKind(AllSpans, Masked, Span.OpenParen);
  bool InStruct = Enc == UeEncKind::Struct;

  auto Err = [&](llvm::StringRef Msg, size_t B, size_t E) {
    Out.push_back(makeSpecDiag(Contents, FileName, DiagnosticsEngine::Error,
                               Msg, B, E));
  };
  auto Warn = [&](llvm::StringRef Msg, size_t B, size_t E) {
    Out.push_back(makeSpecDiag(Contents, FileName, DiagnosticsEngine::Warning,
                               Msg, B, E));
  };

  // 1) Per-specifier name + value-form validation (UhtSpecifierParser).
  for (const SpecUse &U : Uses) {
    if (U.Canon.empty()) {
      Err("Unknown specifier '" + U.Written.str() + "' found while parsing " +
              Span.Name.str() + "()",
          U.NameBegin, U.NameEnd);
      continue;
    }
    switch (U.Spec->Kind) {
    case UhtVal::None:
      if (U.HasEq)
        Err("The specifier '" + U.Written.str() +
                "' found a value when none was expected",
            U.NameBegin, U.NameEnd);
      break;
    case UhtVal::Str:
      if (!U.HasEq)
        Err("The specifier '" + U.Written.str() + "' expects a value",
            U.NameBegin, U.NameEnd);
      break;
    case UhtVal::SingleStr:
      if (!U.HasEq && !U.ValueIsList)
        Err("The specifier '" + U.Written.str() + "' expects a single value",
            U.NameBegin, U.NameEnd);
      else if (U.ValueIsList && U.ListItems != 1)
        Err("The specifier '" + U.Written.str() + "' expects a single value",
            U.NameBegin, U.NameEnd);
      break;
    case UhtVal::NonEmptyStrList:
      if ((!U.HasEq && !U.ValueIsList) ||
          (U.ValueIsList && U.ListItems == 0))
        Err("The specifier '" + U.Written.str() +
                "' expects at list one value",
            U.NameBegin, U.NameEnd);
      break;
    case UhtVal::KVList:
      if (!(U.HasEq && U.ValueIsList))
        Err("The specifier '" + U.Written.str() +
                "' expects a =(key=value,...) list",
            U.NameBegin, U.NameEnd);
      break;
    case UhtVal::OptStr:
    case UhtVal::StrList:
    case UhtVal::OptEqKVList:
      break;
    }
  }

  // 1b) meta=(...) keys that collide with specifier names — almost
  // always a misplaced specifier rather than intentional metadata.
  checkMetaKeys(Contents, FileName, Span, Masked, Table, Out);

  // 2) Cross-specifier rules, mirroring the UHT specifier bodies.
  if (Span.Name == "UPROPERTY") {
    // Edit/visibility group — only one allowed (SeenEditSpecifier).
    static const char *kEditVis[] = {
        "EditAnywhere",   "EditInstanceOnly", "EditDefaultsOnly",
        "VisibleAnywhere", "VisibleInstanceOnly", "VisibleDefaultsOnly",
    };
    bool SeenEdit = false;
    for (const SpecUse &U : Uses) {
      bool InGroup = false;
      for (const char *N : kEditVis)
        if (U.Canon == N)
          InGroup = true;
      if (!InGroup)
        continue;
      if (SeenEdit)
        Err("Found more than one edit/visibility specifier (" +
                U.Written.str() + "), only one is allowed",
            U.NameBegin, U.NameEnd);
      SeenEdit = true;
    }
    // BlueprintReadOnly vs BlueprintReadWrite/BlueprintSetter (ordered).
    bool SeenWrite = false, SeenReadOnly = false;
    for (const SpecUse &U : Uses) {
      if (U.Canon == "BlueprintReadWrite") {
        if (SeenReadOnly)
          Err("Cannot specify a property as being both BlueprintReadOnly "
              "and BlueprintReadWrite.",
              U.NameBegin, U.NameEnd);
        SeenWrite = true;
      } else if (U.Canon == "BlueprintReadOnly") {
        if (SeenWrite)
          Err("Cannot specify both BlueprintReadOnly and BlueprintReadWrite "
              "or BlueprintSetter.",
              U.NameBegin, U.NameEnd);
        SeenReadOnly = true;
      } else if (U.Canon == "BlueprintSetter") {
        if (SeenReadOnly)
          Err("Cannot specify a property as being both BlueprintReadOnly and "
              "having a BlueprintSetter.",
              U.NameBegin, U.NameEnd);
        SeenWrite = true;
      }
    }
    // Struct-member restrictions.
    if (InStruct) {
      for (const SpecUse &U : Uses)
        if (isAny(U, {"Replicated", "ReplicatedUsing"}))
          Err("Struct members cannot be replicated", U.NameBegin, U.NameEnd);
        else if (U.Canon == "BlueprintSetter")
          Err("Cannot specify BlueprintSetter for a struct member.",
              U.NameBegin, U.NameEnd);
        else if (U.Canon == "BlueprintGetter")
          Err("Cannot specify BlueprintGetter for a struct member.",
              U.NameBegin, U.NameEnd);
        else if (isAny(U, {"DuplicateTransient", "TextExportTransient",
                           "NonPIEDuplicateTransient"}))
          Err("'" + U.Written.str() +
                  "' specifier(s) are only allowed on class member variables",
              U.NameBegin, U.NameEnd);
    } else {
      for (const SpecUse &U : Uses)
        if (U.Canon == "NotReplicated")
          Err("Only Struct members can be marked NotReplicated",
              U.NameBegin, U.NameEnd);
    }
    // FieldNotify properties are only valid on UClass members.
    for (const SpecUse &U : Uses)
      if (U.Canon == "FieldNotify" && Enc != UeEncKind::Class)
        Err("FieldNotify property are only valid as UClass member variable.",
            U.NameBegin, U.NameEnd);
    // Category set but property not exposed to editor/Blueprints.
    {
      const SpecUse *Cat = nullptr;
      bool Exposed = false;
      for (const SpecUse &U : Uses) {
        if (U.Canon == "Category")
          Cat = &U;
        if (isAny(U, {"EditAnywhere", "EditInstanceOnly", "EditDefaultsOnly",
                      "VisibleAnywhere", "VisibleInstanceOnly",
                      "VisibleDefaultsOnly", "BlueprintReadWrite",
                      "BlueprintReadOnly", "BlueprintAssignable",
                      "BlueprintCallable"}))
          Exposed = true;
      }
      if (Cat && !Exposed)
        Warn("Property has a Category set but is not exposed to the editor or "
             "Blueprints with EditAnywhere, BlueprintReadWrite, "
             "VisibleAnywhere, BlueprintReadOnly, BlueprintAssignable, "
             "BlueprintCallable keywords.",
             Cat->NameBegin, Cat->NameEnd);
    }
    // Deprecated specifiers.
    for (const SpecUse &U : Uses) {
      if (U.Canon == "Localized")
        Err("The Localized specifier is deprecated", U.NameBegin, U.NameEnd);
      else if (U.Canon == "EditInline")
        Err("EditInline is deprecated. Remove it, or use Instanced instead.",
            U.NameBegin, U.NameEnd);
      else if (U.Canon == "RepRetry")
        Err("'RepRetry' is deprecated.", U.NameBegin, U.NameEnd);
      else if (U.Canon == "NonPIETransient")
        Warn("NonPIETransient is deprecated - NonPIEDuplicateTransient "
             "should be used instead",
             U.NameBegin, U.NameEnd);
    }
    // BlueprintCallable/Assignable/AuthorityOnly require a multicast
    // delegate property (UhtMulticastDelegateProperty is the only property
    // kind that sets those caps in UHT).
    if (Decls) {
      for (const SpecUse &U : Uses) {
        if (U.Canon != "BlueprintCallable" && U.Canon != "BlueprintAssignable" &&
            U.Canon != "BlueprintAuthorityOnly")
          continue;
        if (const DeclaratorDecl *DD = declAfterOffset(*Decls, Span.CloseParen))
          if (!isMulticastDelegateType(DD->getType()))
            Err("'" + U.Written.str() +
                    "' is only allowed on multicast delegate properties",
                U.NameBegin, U.NameEnd);
      }
    }
    // Instanced/config property-type caps (UhtPropertyCaps).
    if (Decls) {
      bool WantInstanced = hasSpec(Uses, "Instanced");
      bool WantConfig = hasSpec(Uses, "Config");
      if (WantInstanced || WantConfig) {
        if (const DeclaratorDecl *DD =
                declAfterOffset(*Decls, Span.CloseParen)) {
          switch (classifyPropValueType(DD->getType())) {
          case UePropKind::NotObject:
          case UePropKind::UClass:
          case UePropKind::SoftWeak:
            if (WantInstanced)
              for (const SpecUse &U : Uses)
                if (U.Canon == "Instanced")
                  Err("'Instanced' is only allowed on an object property, an "
                      "array of objects, a set of objects, or a map with an "
                      "object value type.",
                      U.NameBegin, U.NameEnd);
            break;
          case UePropKind::UObject:
          case UePropKind::Interface:
            if (WantConfig)
              for (const SpecUse &U : Uses)
                if (U.Canon == "Config")
                  Err("Not allowed to use 'config' with object variables",
                      U.NameBegin, U.NameEnd);
            break;
          case UePropKind::Unknown:
            break;
          }
        }
      }
    }
    // Named-function references: BlueprintGetter/Setter, ReplicatedUsing.
    if (Decls && FuncMap && Enc == UeEncKind::Class) {
      size_t EB = 0, EE = 0;
      enclosingKind(AllSpans, Masked, Span.OpenParen, &EB, &EE);
      const DeclaratorDecl *PD = declAfterOffset(*Decls, Span.CloseParen);
      if (PD && (EB || EE)) {
        QualType PropType = PD->getType();
        std::string PropTypeStr = PD->getType().getAsString();
        bool PropIsArray = isArrayPropType(PropType);
        for (const SpecUse &U : Uses) {
          llvm::StringRef V = U.Value;
          V = V.trim();
          if (V.empty() || V.contains(' '))
            continue;
          llvm::StringRef Kind;
          if (U.Canon == "BlueprintGetter")
            Kind = "getter";
          else if (U.Canon == "BlueprintSetter")
            Kind = "setter";
          else if (U.Canon == "ReplicatedUsing")
            Kind = "repnotify";
          else
            continue;
          const FunctionDecl *TF =
              findFunctionInRange(*Decls, EB, EE, V);
          const UeFuncInfo *Info = nullptr;
          bool IsUfun = false;
          if (TF) {
            auto It = FuncMap->find(TF);
            if (It != FuncMap->end()) {
              Info = &It->second;
              IsUfun = true;
            }
          }
          if (Info || TF)
            validateNamedFunctionRef(Contents, FileName, U, Kind, PropType,
                                     PropIsArray, TF, Info, IsUfun,
                                     PropTypeStr, Out);
        }
      }
    }
    // Engine modules require an explicit Category on exposed properties.
    if (Ast && Ast->EngineModule) {
      bool HasCat = hasSpec(Uses, "Category");
      bool Exposed = false;
      for (const SpecUse &U : Uses)
        if (isAny(U, {"EditAnywhere", "EditInstanceOnly", "EditDefaultsOnly",
                      "VisibleAnywhere", "VisibleInstanceOnly",
                      "VisibleDefaultsOnly", "BlueprintReadWrite",
                      "BlueprintReadOnly", "BlueprintAssignable",
                      "BlueprintCallable"}))
          Exposed = true;
      if (Exposed && !HasCat)
        Err("An explicit Category specifier is required for any property "
            "exposed to the editor or Blueprints in an Engine module.",
            Span.OpenParen + 1, Span.CloseParen);
    }
  } else if (Span.Name == "UFUNCTION" || Span.Name == "UDELEGATE") {
    bool Net = hasSpec(Uses, "Client") || hasSpec(Uses, "Server") ||
               hasSpec(Uses, "NetMulticast") || hasSpec(Uses, "Remote") ||
               hasSpec(Uses, "ServiceRequest") ||
               hasSpec(Uses, "ServiceResponse");
    bool Service = hasSpec(Uses, "ServiceRequest") ||
                   hasSpec(Uses, "ServiceResponse");
    bool Reliable = hasSpec(Uses, "Reliable");
    bool Unreliable = hasSpec(Uses, "Unreliable");
    bool BpEvent = hasSpec(Uses, "BlueprintImplementableEvent") ||
                   hasSpec(Uses, "BlueprintNativeEvent");
    bool Exec = hasSpec(Uses, "Exec");

    if (Net) {
      if (BpEvent || Exec)
        Err("Replicated functions can not be blueprint events or exec",
            Span.OpenParen + 1, Span.CloseParen);
      if (!Service && !Reliable && !Unreliable)
        Err("Replicated function: 'reliable' or 'unreliable' is required",
            Span.OpenParen + 1, Span.CloseParen);
      if (Reliable && Unreliable && !Service)
        Err("'reliable' and 'unreliable' are mutually exclusive",
            Span.OpenParen + 1, Span.CloseParen);
    } else {
      if (Reliable) {
        for (const SpecUse &U : Uses)
          if (U.Canon == "Reliable")
            Err("'reliable' specified without 'client' or 'server'",
                U.NameBegin, U.NameEnd);
      } else if (Unreliable) {
        for (const SpecUse &U : Uses)
          if (U.Canon == "Unreliable")
            Err("'unreliable' specified without 'client' or 'server'",
                U.NameBegin, U.NameEnd);
      }
    }
    if (BpEvent && (hasSpec(Uses, "BlueprintGetter") ||
                    hasSpec(Uses, "BlueprintSetter")))
      Err("Function cannot be a blueprint event and a blueprint getter or "
          "setter.",
          Span.OpenParen + 1, Span.CloseParen);
    if (hasSpec(Uses, "BlueprintImplementableEvent") &&
        hasSpec(Uses, "BlueprintNativeEvent"))
      Err("A function cannot be both BlueprintNativeEvent and "
          "BlueprintImplementableEvent!",
          Span.OpenParen + 1, Span.CloseParen);
    // BlueprintPure vs BlueprintPure=false (ForceBlueprintImpure).
    bool SawPure = false, SawImpure = false;
    const SpecUse *LastBp = nullptr;
    for (const SpecUse &U : Uses) {
      if (U.Canon != "BlueprintPure")
        continue;
      LastBp = &U;
      if (isFalseValue(U))
        SawImpure = true;
      else
        SawPure = true;
    }
    if (SawPure && SawImpure && LastBp)
      Err("BlueprintPure (or BlueprintPure=true) and BlueprintPure=false "
          "should not both appear on the same function, they are mutually "
          "exclusive",
          LastBp->NameBegin, LastBp->NameEnd);

    // Type-aware rules — only for UFUNCTION (UDELEGATE's "function" is a
    // delegate signature, not a FunctionDecl).
    if (Span.Name == "UFUNCTION" && Decls) {
      const DeclaratorDecl *DD = declAfterOffset(*Decls, Span.CloseParen);
      const auto *FD = DD ? dyn_cast<FunctionDecl>(DD) : nullptr;
      const auto *MD = FD ? dyn_cast<CXXMethodDecl>(FD) : nullptr;
      if (FD) {
        auto ArgsRange = std::pair<size_t, size_t>{Span.OpenParen + 1,
                                                   Span.CloseParen};
        // Static functions can't be replicated.
        if (Net && MD && MD->isStatic()) {
          for (const SpecUse &U : Uses)
            if (isAny(U, {"Client", "Server", "NetMulticast", "Remote",
                          "ServiceRequest", "ServiceResponse"})) {
              Err("Static functions can't be replicated", U.NameBegin,
                  U.NameEnd);
              break;
            }
        }
        // Replicated functions can't have return values.
        if (Net && !FD->getReturnType()->isVoidType())
          Err("Replicated functions can't have return values", ArgsRange.first,
              ArgsRange.second);
        // BlueprintPure requires some output (return or out param).
        if (SawPure && FD->getReturnType()->isVoidType()) {
          bool HasOut = false;
          for (const ParmVarDecl *P : FD->parameters()) {
            QualType PT = P->getType().getCanonicalType();
            const Type *TPT = PT.getTypePtrOrNull();
            if (!TPT ||
                !(TPT->isPointerType() || TPT->isReferenceType()))
              continue;
            QualType PE = TPT->getPointeeType();
            if (!PE.isConstQualified())
              HasOut = true;
          }
          if (!HasOut)
            Err("BlueprintPure specifier is not allowed for functions with no "
                "return value and no output parameters.",
                ArgsRange.first, ArgsRange.second);
        }
        // FieldNotify function rules.
        if (hasSpec(Uses, "FieldNotify")) {
          std::string FN = FD->getName().str();
          if (Enc != UeEncKind::Class)
            Err("FieldNotify function '" + FN +
                    "' are only valid as UClass member function.",
                ArgsRange.first, ArgsRange.second);
          if (FD->param_size() != 0)
            Err("FieldNotify function '" + FN + "' must not have parameters.",
                ArgsRange.first, ArgsRange.second);
          if (FD->getReturnType()->isVoidType())
            Err("FieldNotify function '" + FN + "' must return a value.",
                ArgsRange.first, ArgsRange.second);
          if (BpEvent)
            Err("FieldNotify function '" + FN +
                    "' cannot be a blueprint event.",
                ArgsRange.first, ArgsRange.second);
          if (!SawPure)
            Err("FieldNotify function '" + FN + "' must be pure.",
                ArgsRange.first, ArgsRange.second);
        }
        // Interface function rules.
        if (Enc == UeEncKind::Interface) {
          if (SawPure)
            Err("BlueprintPure specifier is not allowed for interface "
                "functions",
                ArgsRange.first, ArgsRange.second);
          if (BpEvent && MD && MD->isVirtual()) {
            if (hasSpec(Uses, "BlueprintNativeEvent"))
              Err("BlueprintNativeEvent functions must be non-virtual.",
                  ArgsRange.first, ArgsRange.second);
            else
              Err("BlueprintImplementableEvents in Interfaces must not be "
                  "declared 'virtual'",
                  ArgsRange.first, ArgsRange.second);
          } else if (!BpEvent && MD && !MD->isVirtual()) {
            Err("Interface functions that are not BlueprintImplementableEvents "
                "must be declared 'virtual'",
                ArgsRange.first, ArgsRange.second);
          }
        }
        // Replicated functions: no non-const reference parameters.
        if (Net) {
          for (const ParmVarDecl *P : FD->parameters())
            if (isNonConstRefParam(P)) {
              size_t PO = 0;
              if (SM && P->getLocation().isValid() &&
                  SM->isWrittenInMainFile(P->getLocation()))
                PO = SM->getFileOffset(P->getLocation());
              Err("Replicated parameters cannot be passed by non-const "
                  "reference",
                  PO ? PO : ArgsRange.first, PO ? PO + P->getName().size()
                                                : ArgsRange.second);
            }
        }
        // Engine modules require Category on blueprint-accessible functions.
        if (Ast && Ast->EngineModule) {
          bool HasCat = hasSpec(Uses, "Category");
          bool BpAccess = hasSpec(Uses, "BlueprintCallable") || SawPure;
          bool Internal = hasSpec(Uses, "BlueprintInternalUseOnly") ||
                          hasSpec(Uses, "BlueprintInternalUseOnlyHierarchical");
          if (BpAccess && !HasCat && !Internal)
            Err("An explicit Category specifier is required for Blueprint "
                "accessible functions in an Engine module.",
                ArgsRange.first, ArgsRange.second);
        }
      }
    }
  } else if (Span.Name == "UPARAM") {
    // Parameter specifiers (PropertyArgument table) — semantic rules need
    // the owning function's replication flags.
    if (Decls && FuncMap) {
      const DeclaratorDecl *DD = declAfterOffset(*Decls, Span.CloseParen);
      const auto *PV = DD ? dyn_cast<ParmVarDecl>(DD) : nullptr;
      const FunctionDecl *FN = nullptr;
      if (PV && PV->getDeclContext()->isFunctionOrMethod())
        FN = FunctionDecl::castFromDeclContext(PV->getDeclContext());
      auto It = FN ? FuncMap->find(FN) : FuncMap->end();
      if (It != FuncMap->end()) {
        const UeFuncInfo &Info = It->second;
        bool NotRep = hasSpec(Uses, "NotReplicated");
        bool RefOut = hasSpec(Uses, "Ref");
        auto ArgsR = std::pair<size_t, size_t>{Span.OpenParen + 1,
                                               Span.CloseParen};
        if (NotRep) {
          if (!Info.Net)
            Err("Only parameters in service request functions can be marked "
                "NotReplicated",
                ArgsR.first, ArgsR.second);
          else if (!Info.ServiceRequest)
            Err("Only service request functions cannot contain NotReplicated "
                "parameters",
                ArgsR.first, ArgsR.second);
        }
        if (RefOut && Info.Net) {
          if (Info.ServiceRequest && !NotRep)
            Err("Service request functions cannot contain out parameters, "
                "unless marked NotReplicated",
                ArgsR.first, ArgsR.second);
          else if (!Info.ServiceRequest)
            Err("Replicated functions cannot contain out parameters",
                ArgsR.first, ArgsR.second);
        }
      } else if (FN && hasSpec(Uses, "NotReplicated")) {
        // NotReplicated on a param of a non-replicated function.
        Err("Only parameters in service request functions can be marked "
            "NotReplicated",
            Span.OpenParen + 1, Span.CloseParen);
      }
    }
  } else if (Span.Name == "UCLASS" || Span.Name == "UINTERFACE") {
    for (const SpecUse &U : Uses) {
      if (U.Canon == "DependsOn")
        Err("The dependsOn specifier is deprecated. Please use #include "
            "\"ClassHeaderFilename.h\" instead.",
            U.NameBegin, U.NameEnd);
      else if (Span.Name == "UCLASS" &&
               (U.Canon == "MatchedSerializers" || U.Canon == "Interface") &&
               !FileName.ends_with("NoExportTypes.h"))
        Err("The '" + U.Written.str() +
                "' class specifier is only valid in the NoExportTypes.h file",
            U.NameBegin, U.NameEnd);
      else if (U.Canon == "Within" && U.Value.size() && Decls &&
               Ast && Ast->RecordNames) {
        // Within= must name a UCLASS. We can only prove failure when the
        // name exists in this TU but isn't a record — otherwise it may
        // live in another file.
        llvm::StringRef V = U.Value;
        V = V.trim();
        if (!V.empty() && !V.contains(' ') &&
            !Ast->RecordNames->count(V.str()) &&
            anyDeclNamedInRange(*Decls, 0, std::numeric_limits<uint32_t>::max(),
                                V))
          Err("Within class '" + V.str() + "' not found", U.NameBegin,
              U.NameEnd);
      }
    }
  }
}

} // namespace

std::vector<Diag>
ueSpecifierDiagnostics(llvm::StringRef Contents, llvm::StringRef FileName,
                       const ASTContext *Ctx) {
  std::vector<Diag> Out;
  std::string Masked = maskNonCode(Contents);
  auto Spans = findSpecifierMacros(Masked);

  UeAstInfo Ast;
  std::vector<std::pair<uint32_t, const DeclaratorDecl *>> Decls;
  UeFuncMap FuncMap;
  std::set<std::string> RecordNames;
  if (Ctx) {
    const SourceManager &SM = Ctx->getSourceManager();
    collectMainFileDecls(Ctx->getTranslationUnitDecl(), SM, Decls);
    std::sort(Decls.begin(), Decls.end());
    collectRecordNames(Ctx->getTranslationUnitDecl(), RecordNames);
    // Pre-pass: specifier flags of every UFUNCTION, for UPARAM rules and
    // named-function reference checks.
    for (const MacroSpan &Span : Spans) {
      if (Span.Name != "UFUNCTION")
        continue;
      const DeclaratorDecl *DD = declAfterOffset(Decls, Span.CloseParen);
      const auto *FD = DD ? dyn_cast<FunctionDecl>(DD) : nullptr;
      if (!FD)
        continue;
      auto Uses = parseSpecUses(Masked, Span, specsForMacro("UFUNCTION"));
      FuncMap[FD] = funcInfoFromUses(Uses);
    }
    Ast.Decls = &Decls;
    Ast.FuncMap = &FuncMap;
    Ast.RecordNames = &RecordNames;
    Ast.SM = &SM;
    Ast.EngineModule = FileName.contains("/Engine/Source/");
  }
  for (const MacroSpan &Span : Spans)
    validateMacroUse(Contents, FileName, Span, Masked, Spans,
                     Ctx ? &Ast : nullptr, Out);
  return Out;
}

} // namespace clangd
} // namespace clang
