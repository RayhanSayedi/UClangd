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
#include "support/Markup.h"
#include "llvm/ADT/StringExtras.h"
#include "llvm/Support/raw_ostream.h"
#include <cctype>

namespace clang {
namespace clangd {
namespace {

//===----------------------------------------------------------------------===//
// Specifier tables
//===----------------------------------------------------------------------===//

struct SpecEntry {
  const char *Name;
  const char *Doc;
  /// True when the specifier takes `=value` (otherwise it is a bare flag).
  bool HasValue = false;
};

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

using SpecTable = llvm::ArrayRef<SpecEntry>;

// Shared fragments — UE reuses the same property specifiers across macros.
static constexpr SpecEntry kEditFlags[] = {
    {"EditAnywhere",
     "Property is editable in the editor details panel for placed instances "
     "and archetypes.", false},
    {"EditDefaultsOnly",
     "Property is only editable on class defaults (CDO), not instances.",
     false},
    {"EditInstanceOnly",
     "Property is only editable on placed instances, not on the CDO.", false},
    {"EditFixedSize",
     "Array property elements cannot be added/removed in the editor.", false},
    {"VisibleAnywhere",
     "Property is visible (read-only) in the editor details panel.", false},
    {"VisibleDefaultsOnly",
     "Property is visible only on class defaults in the editor.", false},
    {"VisibleInstanceOnly",
     "Property is visible only on placed instances in the editor.", false},
    {"BlueprintReadOnly",
     "Blueprints can read but not write this property.", false},
    {"BlueprintReadWrite",
     "Blueprints can read and write this property.", false},
    {"SaveGame",
     "Property is serialized when saving game state.", false},
    {"Transient",
     "Property is not serialized with the object.", false},
    {"DuplicateTransient",
     "Property is not duplicated when an object is copied.", false},
    {"NonTransactional",
     "Property changes do not participate in undo/redo transactions.", false},
    {"EditorOnly",
     "Property is stripped from non-editor builds.", false},
    {"SimpleDisplay",
     "Property is shown without advanced-display collapsing.", false},
    {"AdvancedDisplay",
     "Property is hidden under the advanced-display section.", false},
    {"Protected",
     "Property has protected access for Blueprints.", false},
    {"Instanced",
     "Property holds a UObject instance created per-owner.", false},
    {"NoClear",
     "Editor does not offer a 'clear' (set to nullptr) operation.", false},
    {"ExposeOnSpawn",
     "Property value can be set when spawning an actor.", false},
    {"AssetRegistrySearchable",
     "Property value is indexed by the Asset Registry.", false},
    {"Serialize",
     "Property is always serialized even if marked transient.", false},
    {"SkipSerialization",
     "Property is never serialized.", false},
    {"TextExportTransient",
     "Property is excluded from text (copy/paste) export.", false},
    {"NonPIEDuplicateTransient",
     "Property is not duplicated in PIE sessions.", false},
};

static constexpr SpecEntry kUPropertyTail[] = {
    {"Replicated",
     "Property replicates to clients (requires GetLifetimeReplicatedProps).",
     false},
    {"Interp",
     "Property interpolates smoothly on simulated proxies.", false},
    {"ReplicatedUsing",
     "Replication uses a notification callback instead of raw value sync.",
     true},
    {"RepNotify",
     "Replication calls the OnRep_<Name> callback on clients.", false},
    {"Config",
     "Property value is stored in the class config hierarchy.", false},
    {"GlobalConfig",
     "Property value is stored in the global (engine) config.", false},
    {"BlueprintSetter",
     "Blueprint write access goes through the named setter function.", true},
    {"BlueprintGetter",
     "Blueprint read access goes through the named getter function.", true},
    {"Category",
     "Editor details-panel category (e.g. Category=\"Combat|Damage\").",
     true},
    {"DisplayName",
     "Human-readable display name shown in the editor.", true},
    {"meta",
     "Additional key=value metadata consumed by UHT and the editor.",
     true},
};

static constexpr SpecEntry kUClass[] = {
    {"Blueprintable",
     "Class can be subclassed in Blueprints.", false},
    {"NotBlueprintable",
     "Class cannot be subclassed in Blueprints (default).", false},
    {"BlueprintType",
     "Class can be used as a variable type in Blueprints.", false},
    {"NotBlueprintType",
     "Class cannot be used as a Blueprint variable type.", false},
    {"MinimalAPI",
     "Only exports symbols required by generated code (faster builds).",
     false},
    {"NotPlaceable",
     "Class cannot be placed in levels.", false},
    {"Abstract",
     "Class is abstract — cannot be instantiated directly.", false},
    {"const",
     "All class member functions are treated as const.", false},
    {"Deprecated",
     "Class is deprecated; usages produce warnings.", false},
    {"Description",
     "Tooltip description shown in the editor.", true},
    {"DisableEditOnInstance",
     "Disables editing of this class's properties on instances.", false},
    {"EditInlineNew",
     "Allows instances of this class to be edited inline (details panel).",
     false},
    {"CollapseCategories",
     "Property categories start collapsed in the editor.", false},
    {"DontCollapseCategories",
     "Property categories start expanded in the editor.", false},
    {"DisplayName",
     "Human-readable display name in the editor.", true},
    {"HideCategories",
     "Hides the named property categories in the editor.", true},
    {"HideDropDown",
     "Hides the class from certain editor drop-downs.", false},
    {"Hidden",
     "Class is hidden from the editor class picker.", false},
    {"PerObjectConfig",
     "Each object instance gets its own config section.", false},
    {"DefaultConfig",
     "Config is stored at class default level.", false},
    {"config",
     "Associates the class with a config file hierarchy.", true},
    {"Within",
     "Restricts valid outer objects for instances of this class.", true},
    {"meta",
     "Additional key=value metadata consumed by UHT.", true},
};

static constexpr SpecEntry kUStruct[] = {
    {"BlueprintType",
     "Struct can be used as a variable type in Blueprints.", false},
    {"NotBlueprintType",
     "Struct cannot be used as a Blueprint variable type.", false},
    {"Atomic",
     "Struct is serialized atomically (all-or-nothing).", false},
    {"AtomicInstanced",
     "Struct instances are serialized atomically per instance.", false},
    {"HasNativeBreak",
     "Struct has a native BreakStruct implementation.", false},
    {"HasNativeMake",
     "Struct has a native MakeStruct implementation.", false},
};

static constexpr SpecEntry kUEnum[] = {
    {"BlueprintType",
     "Enum can be used as a variable type in Blueprints.", false},
    {"DisplayName",
     "Human-readable display name in the editor.", true},
    {"Namespace",
     "Namespace used for generated enum wrapper types.", true},
    {"meta",
     "Additional key=value metadata consumed by UHT.", true},
};

static constexpr SpecEntry kUInterface[] = {
    {"Blueprintable",
     "Interface can be implemented in Blueprints.", false},
    {"NotBlueprintable",
     "Interface cannot be implemented in Blueprints.", false},
    {"MinimalAPI",
     "Only exports symbols required by generated code.", false},
    {"meta",
     "Additional key=value metadata consumed by UHT.", true},
};

static constexpr SpecEntry kUFunction[] = {
    {"BlueprintCallable",
     "Function can be called from Blueprints.", false},
    {"BlueprintAuthorityOnly",
     "Blueprint call only executes on the network authority.", false},
    {"BlueprintCosmetic",
     "Function runs only for cosmetic (non-gameplay) effects.", false},
    {"BlueprintEvent",
     "Function is exposed as a Blueprint-implementable event stub.", false},
    {"BlueprintImplementableEvent",
     "Function is implemented in Blueprints (native side is a stub).", false},
    {"BlueprintNativeEvent",
     "Function has both a native implementation and a Blueprint override.",
     false},
    {"BlueprintPure",
     "Blueprint-callable function has no side effects.", false},
    {"CallInEditor",
     "Function can be invoked from the editor (details panel button).",
     false},
    {"Client",
     "RPC executed on the owning client.", false},
    {"Server",
     "RPC executed on the server.", false},
    {"NetMulticast",
     "RPC executed on the server and all clients.", false},
    {"Reliable",
     "RPC is delivered reliably (ordered, acknowledged).", false},
    {"Unreliable",
     "RPC may be dropped under network pressure.", false},
    {"WithValidation",
     "Server RPC validates parameters via a *_Validate function.", false},
    {"Const",
     "Function does not modify the object.", false},
    {"Exec",
     "Function is executable from the in-game console.", false},
    {"SealedEvent",
     "Blueprint event cannot be overridden further down the hierarchy.",
     false},
    {"Category",
     "Blueprint palette category (e.g. Category=\"Combat\").", true},
    {"DisplayName",
     "Human-readable display name in Blueprints/editor.", true},
    {"meta",
     "Additional key=value metadata consumed by UHT.", true},
};

static constexpr SpecEntry kUDelegate[] = {
    {"BlueprintAuthorityOnly",
     "Delegate broadcast only executes on the network authority.", false},
    {"Category",
     "Blueprint palette category for the delegate.", true},
    {"DisplayName",
     "Human-readable display name.", true},
    {"meta",
     "Additional key=value metadata consumed by UHT.", true},
};

/// Meta (key=value inside `meta=(...)`) specifiers — shared across macros.
static constexpr SpecEntry kMeta[] = {
    {"AllowPrivateAccess",
     "Allows Blueprints to access private/protected members.", true},
    {"AllowAbstract",
     "Allows abstract classes/functions where normally forbidden.", true},
    {"AllowPreserveOrder",
     "Preserves member order in serialized data.", true},
    {"ArrayClamp",
     "Clamps array index in editor widgets.", true},
    {"ArraySize",
     "Fixes the array size in the editor.", true},
    {"AssetBundles",
     "Declares asset bundle rules for this property.", true},
    {"BlueprintGetter",
     "Getter used for this property in Blueprints.", true},
    {"BlueprintSetter",
     "Setter used for this property in Blueprints.", true},
    {"BlueprintSpawnableComponent",
     "Component can be added via the Blueprint component palette.", true},
    {"BlueprintType",
     "Overrides Blueprint type visibility for this member.", true},
    {"Categories",
     "Restricts valid category values (comma-separated).", true},
    {"ClampMin",
     "Minimum value for numeric editor widgets.", true},
    {"ClampMax",
     "Maximum value for numeric editor widgets.", true},
    {"CompactNodeTitle",
     "Uses a compact title for this node in Blueprints.", true},
    {"ContentDir",
     "Restricts the asset picker to a content directory.", true},
    {"DeprecatedFunction",
     "Marks the function deprecated with an optional message.", true},
    {"DeprecationMessage",
     "Message shown when using a deprecated member.", true},
    {"DisplayName",
     "Display name override for editor/Blueprint UI.", true},
    {"DisplayPriority",
     "Ordering priority in editor panels.", true},
    {"EditCondition",
     "Boolean expression gating editability of the property.", true},
    {"EditConditionHides",
     "Hides the property entirely when EditCondition is false.", true},
    {"ExpandEnumAsByteFlags",
     "Treats the enum as bit flags in the editor.", true},
    {"ExposeFunctionCategories",
     "Exposes function categories on the actor in Blueprints.", true},
    {"ExposeOnSpawn",
     "Exposes the property on actor spawn in Blueprints.", true},
    {"FilePathFilter",
     "File-extension filter for file picker widgets.", true},
    {"ForceAsFunction",
     "Forces the member to appear as a function node.", true},
    {"FullyExpand",
     "Struct property is fully expanded in the editor.", true},
    {"GetByRef",
     "Blueprint getter returns by reference.", true},
    {"HideInDetailPanel",
     "Hides the property from the details panel.", true},
    {"InlineEditConditionToggle",
     "Renders EditCondition as an inline toggle.", true},
    {"IsBlueprintBase",
     "Marks the class as a Blueprint base class.", true},
    {"KeyFriendlyName",
     "Display name for an input key in the editor.", true},
    {"Latent",
     "Function is a latent (latent-action) Blueprint node.", true},
    {"MakeEditWidget",
     "Renders the property with an inline edit widget.", true},
    {"MakeVisibleDefaults",
     "Shows defaults for this property inline.", true},
    {"MultiSelect",
     "Allows multi-selection for enum properties.", true},
    {"MustImplement",
     "Requires the outer class to implement the given interface.", true},
    {"NoResetToDefault",
     "Removes the reset-to-default context menu entry.", true},
    {"NotPlaceable",
     "Prevents placement in levels for this member.", true},
    {"PinHidden",
     "Hides this pin on Blueprint nodes.", true},
    {"PrioritizeCategories",
     "Orders category sections by the given priority.", true},
    {"RelativePath",
     "Makes file paths relative to the project content dir.", true},
    {"RestrictKeys",
     "Restricts which input keys trigger the function.", true},
    {"ScriptName",
     "Renames the member for the Python/script API.", true},
    {"ShowOnlyInnerProperties",
     "Shows only inner properties in the details panel.", true},
    {"ShortTooltip",
     "Short tooltip text for editor UI.", true},
    {"SortPriority",
     "Sorting priority within its category.", true},
    {"ToolTip",
     "Tooltip text for editor UI.", true},
    {"UIMax",
     "Maximum value for numeric spin boxes.", true},
    {"UIMin",
     "Minimum value for numeric spin boxes.", true},
    {"UnsafeDuringActorConstruction",
     "Marks the function unsafe to call during actor construction.", true},
    {"WorldContext",
     "Marks a parameter as the world-context object.", true},
};

SpecTable tableForMacro(llvm::StringRef Macro) {
  if (Macro == "UCLASS")
    return kUClass;
  if (Macro == "UENUM")
    return kUEnum;
  if (Macro == "UINTERFACE")
    return kUInterface;
  if (Macro == "UFUNCTION")
    return kUFunction;
  if (Macro == "UDELEGATE")
    return kUDelegate;
  return {};
}

/// UPROPERTY = shared edit flags + property tail. Built once.
const std::vector<SpecEntry> &uPropertyTable() {
  static const std::vector<SpecEntry> V = [] {
    std::vector<SpecEntry> Out;
    for (const SpecEntry &E : kEditFlags)
      Out.push_back(E);
    for (const SpecEntry &E : kUPropertyTail)
      Out.push_back(E);
    return Out;
  }();
  return V;
}

/// USTRUCT = shared edit flags + struct extras. Built once.
const std::vector<SpecEntry> &uStructTable() {
  static const std::vector<SpecEntry> V = [] {
    std::vector<SpecEntry> Out;
    for (const SpecEntry &E : kEditFlags)
      Out.push_back(E);
    for (const SpecEntry &E : kUStruct)
      Out.push_back(E);
    Out.push_back({"NotBlueprintType",
                   "Struct cannot be used as a Blueprint variable type.",
                   false});
    Out.push_back({"Category", "Editor details-panel category.", true});
    Out.push_back({"DisplayName", "Human-readable display name.", true});
    Out.push_back(
        {"meta", "Additional key=value metadata consumed by UHT.", true});
    return Out;
  }();
  return V;
}

llvm::ArrayRef<SpecEntry> specTableFor(llvm::StringRef Macro, bool InMeta) {
  if (InMeta)
    return kMeta;
  if (Macro == "UPROPERTY")
    return uPropertyTable();
  if (Macro == "USTRUCT")
    return uStructTable();
  return tableForMacro(Macro);
}

//===----------------------------------------------------------------------===//
// Source scanning
//===----------------------------------------------------------------------===//

/// UE specifier macros and the names we complete for.
bool isUeSpecifierMacro(llvm::StringRef Name) {
  return Name == "UCLASS" || Name == "USTRUCT" || Name == "UENUM" ||
         Name == "UINTERFACE" || Name == "UFUNCTION" || Name == "UPROPERTY" ||
         Name == "UDELEGATE";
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
    // Skip if preceded by identifier char, '.', '>' (->) or ':' (::*).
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
            IsMeta = Masked.substr(P, E - P) == "meta";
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
          if (IsMeta && Offset > I && Offset < K) {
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
      Offset < MetaClose) {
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
    if (*Offset > S.OpenParen && *Offset < S.CloseParen &&
        (!Best || (S.CloseParen - S.OpenParen) <
                       (Best->CloseParen - Best->OpenParen)))
      Best = &S;
  }
  if (!Best)
    return std::nullopt;
  return analyzeArgs(Masked, *Best, *Offset);
}

namespace {

CodeCompletion makeCompletion(llvm::StringRef Name, llvm::StringRef Doc,
                              CompletionItemKind Kind) {
  CodeCompletion Item;
  Item.Name = Name.str();
  Item.FilterText = Name.str();
  Item.Kind = Kind;
  if (!Doc.empty()) {
    markup::Document D;
    D.addParagraph().appendText(Doc);
    Item.Documentation = std::move(D);
  }
  return Item;
}

} // namespace

std::vector<CodeCompletion>
ueSpecifierCompletions(const UeSpecifierContext &Ctx) {
  std::vector<CodeCompletion> Out;
  auto Table = specTableFor(Ctx.Macro, Ctx.InMeta);

  if (!Ctx.ValueKey.empty()) {
    // Value position: offer known values for keys we understand.
    if (Ctx.ValueKey == "config") {
      for (const auto &[V, D] : configValues())
        Out.push_back(makeCompletion(V, D, CompletionItemKind::Value));
      return Out;
    }
    return {}; // unknown value domain → let caller fall back
  }

  for (const SpecEntry &E : Table) {
    // Return everything — tables are small and the client fuzzy-matches
    // against filterText, so pre-filtering here would break abbreviations.
    auto Item = makeCompletion(E.Name, E.Doc, CompletionItemKind::Property);
    // `Key=` specifiers get an `=` snippet suffix so completion lands the
    // cursor ready for the value.
    if (E.HasValue)
      Item.SnippetSuffix = "=${0}";
    Out.push_back(std::move(Item));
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

  auto Table = specTableFor(Ctx->Macro, Ctx->InMeta);
  for (const SpecEntry &S : Table)
    if (Tok == S.Name)
      return std::string(S.Doc);
  // config= values carry their own documentation.
  if (Ctx->ValueKey == "config")
    for (const auto &[V, D] : configValues())
      if (Tok == V)
        return std::string(D);
  return std::nullopt;
}

namespace {

/// A top-level specifier-name token inside a macro invocation.
struct SpecName {
  llvm::StringRef Name; // into the masked source
  size_t Begin = 0;     // byte offset in the (unmasked) contents
  size_t End = 0;
};

/// Leading identifier of each top-level comma-separated segment inside
/// Span's argument list. `meta=(...)` groups are single segments whose
/// name is `meta` (their inner keys are not validated — meta is
/// extensible and plugin-defined).
std::vector<SpecName> topLevelSpecNames(llvm::StringRef Masked,
                                        const MacroSpan &Span) {
  std::vector<SpecName> Out;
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
    Out.push_back({Masked.substr(I, J - I), I, J});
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

const SpecEntry *findSpecEntry(llvm::StringRef Macro, llvm::StringRef Name) {
  for (const SpecEntry &E : specTableFor(Macro, false))
    if (Name == E.Name)
      return &E;
  return nullptr;
}

} // namespace

std::vector<Diag>
ueSpecifierDiagnostics(llvm::StringRef Contents, llvm::StringRef FileName) {
  std::vector<Diag> Out;
  std::string Masked = maskNonCode(Contents);
  for (const MacroSpan &Span : findSpecifierMacros(Masked)) {
    for (const SpecName &SN : topLevelSpecNames(Masked, Span)) {
      if (findSpecEntry(Span.Name, SN.Name))
        continue;
      Diag D;
      D.Source = Diag::Clangd;
      D.Severity = DiagnosticsEngine::Warning;
      D.InsideMainFile = true;
      D.File = FileName.str();
      D.AbsFile = FileName.str();
      D.Message = std::string("unknown UE specifier '") + SN.Name.str() +
                  "' in " + Span.Name.str() + "()";
      D.Range = {offsetToPosition(Contents, SN.Begin),
                 offsetToPosition(Contents, SN.End)};
      // UE specifiers are case-sensitive; the most common typo is wrong
      // casing, so offer a fix-it when the name matches ignoring case.
      std::string Low = SN.Name.lower();
      for (const SpecEntry &Cand : specTableFor(Span.Name, false)) {
        if (llvm::StringRef(Cand.Name).lower() == Low &&
            SN.Name != Cand.Name) {
          Fix F;
          F.Message = std::string("replace with '") + Cand.Name + "'";
          F.Edits.push_back(TextEdit{D.Range, Cand.Name});
          D.Fixes.push_back(std::move(F));
          break;
        }
      }
      Out.push_back(std::move(D));
    }
  }
  return Out;
}

} // namespace clangd
} // namespace clang
