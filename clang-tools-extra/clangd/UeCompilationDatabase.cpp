//===--- UeCompilationDatabase.cpp -------------------------------*- C++-*-===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "UeCompilationDatabase.h"

#include "support/Logger.h"
#include "clang/Tooling/CompilationDatabase.h"
#include "llvm/ADT/StringExtras.h"
#include "llvm/ADT/StringMap.h"
#include "llvm/ADT/StringRef.h"
#include "llvm/ADT/StringSet.h"
#include "llvm/ADT/SmallString.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/Support/CommandLine.h"
#include "llvm/Support/MemoryBuffer.h"
#include "llvm/Support/Path.h"
#include "llvm/Support/Regex.h"
#include "llvm/Support/raw_ostream.h"
#include "llvm/Support/StringSaver.h"
#include "llvm/Support/FileSystem.h"
#include <cstring>
#include <mutex>
#include <optional>
#include <string>
#include <system_error>
#include <vector>

namespace clang {
namespace clangd {
namespace {

using llvm::StringRef;
using llvm::sys::path::is_absolute;
using llvm::sys::path::remove_dots;

// ---------------------------------------------------------------------------
// UE detection
// ---------------------------------------------------------------------------

static bool isSourceFileName(StringRef Name) {
  StringRef Ext = llvm::sys::path::extension(Name);
  return Ext == ".c" || Ext == ".cc" || Ext == ".cpp" || Ext == ".cxx" ||
         Ext == ".c++" || Ext == ".m" || Ext == ".mm" || Ext == ".s" ||
         Ext == ".S" || Ext == ".cu";
}

// ---------------------------------------------------------------------------
// Engine root detection
// ---------------------------------------------------------------------------

/// Extract "<...>/Engine" root from a path inside an UE engine tree.
/// Uses the LAST "/Engine/" (or "\\Engine\\") component. Empty on no match.
static std::string findEngineRoot(StringRef Path) {
  const char *Seps[] = {"/Engine/", "\\Engine\\"};
  for (const char *Sep : Seps) {
    size_t Last = StringRef::npos;
    for (size_t P = Path.find(Sep); P != StringRef::npos;
         P = Path.find(Sep, P + 1))
      Last = P;
    if (Last != StringRef::npos)
      return Path.substr(0, Last + 7).str(); // "/Engine" is 7 chars
  }
  return "";
}

/// UBT compiles every TU with working directory <Engine>/Source — all
/// relative paths inside .o.rsp files resolve against it.
static std::string engineSourceDir(StringRef EngineRoot) {
  return EngineRoot.empty() ? "" : (EngineRoot + "/Source").str();
}

/// True when the command is UE-derived but lacks the full-UBT toolchain.
/// UE compdb flavors seen in the wild:
///  - "-vscode" minimal: @rsp (-I only) + -include SharedPCH/Definitions
///  - managed hybrid:    @rsp + thousands of inline -D/-I, no -include
///  - full UBT (.o.rsp): -nostdinc++ + -isystem libc++ + --sysroot + -target
///    + -include-pch — the only flavor carrying -nostdinc++, so its absence
///    is the reliable "needs normalization" marker.
static bool needsUeNormalization(const std::vector<std::string> &Args,
                                 StringRef File) {
  bool HasUeMarker = false;
  bool HasFullToolchain = false;
  for (const std::string &A : Args) {
    if (A == "-nostdinc++")
      HasFullToolchain = true;
    if (!HasUeMarker &&
        (A.find("/Engine/") != StringRef::npos ||
         A.find("\\Engine\\") != StringRef::npos ||
         A.find("SharedPCH.") != StringRef::npos ||
         A.find("Definitions.") != StringRef::npos ||
         A.find("/Intermediate/") != StringRef::npos))
      HasUeMarker = true;
  }
  if (!HasUeMarker)
    HasUeMarker = !findEngineRoot(File).empty() ||
                  File.contains("/Intermediate/");
  return HasUeMarker && !HasFullToolchain;
}

static std::string detectEngineRoot(const std::vector<std::string> &Args,
                                    StringRef File) {
  for (const std::string &A : Args) {
    std::string Root = findEngineRoot(A);
    if (!Root.empty())
      return Root;
  }
  return findEngineRoot(File);
}

// ---------------------------------------------------------------------------
// .o.rsp index
// ---------------------------------------------------------------------------

/// stem (rsp filename minus ".o.rsp") -> absolute rsp paths
using RspStemMap = llvm::StringMap<llvm::SmallVector<std::string, 1>>;

struct RspIndex {
  RspStemMap Stems;
};

static bool endsWithORsp(StringRef Name) {
  return Name.ends_with(".o.rsp") || Name.ends_with(".obj.rsp");
}

static std::string rspStem(StringRef FileName) {
  StringRef Stem = FileName;
  if (Stem.ends_with(".o.rsp"))
    Stem = Stem.drop_back(6);
  else if (Stem.ends_with(".obj.rsp"))
    Stem = Stem.drop_back(8);
  return Stem.str();
}

static bool buildRspIndex(const std::string &Dir, RspIndex &Out) {
  std::error_code EC;
  llvm::sys::fs::recursive_directory_iterator It(Dir, EC), End;
  for (; !EC && It != End; It.increment(EC)) {
    if (It->type() != llvm::sys::fs::file_type::regular_file)
      continue;
    StringRef Name = llvm::sys::path::filename(It->path());
    if (endsWithORsp(Name))
      Out.Stems[rspStem(Name)].push_back(It->path());
  }
  if (EC) {
    log("UeCompilationDatabase: failed scanning {0}: {1}", Dir, EC.message());
    return false;
  }
  return true;
}

/// Walk ancestors of File; return the first dir containing
/// Intermediate/Build (preferred) or Intermediate. "" when none.
static std::string findIntermediateAncestor(StringRef File) {
  std::string Cur = File.str();
  for (int Depth = 0; Depth < 12; ++Depth) {
    std::string Parent = llvm::sys::path::parent_path(Cur).str();
    if (Parent.empty() || Parent == Cur)
      break;
    Cur = Parent;
    for (StringRef Sub : {"Intermediate/Build", "Intermediate"}) {
      if (llvm::sys::fs::is_directory(Cur + "/" + Sub.str()))
        return Cur;
    }
  }
  return "";
}

static int scoreRspCandidate(StringRef RspPath, StringRef ModuleName) {
  int Score = 0;
  auto Has = [&](StringRef Needle) { return RspPath.contains(Needle) ? 1 : 0; };
  Score += 1000 * Has("/UnrealEditor/");
  Score += 500 * Has("/Development/");
  Score += 200 * Has("/UnrealGame/");
  Score += 100 * Has("/Editor/");
  if (!ModuleName.empty())
    Score += 50 * Has("/" + ModuleName.str() + "/");
  return Score;
}

/// Best-effort module name: component after ".../Source/" for projects;
/// for engine trees skip the <Category> dir (Runtime/Developer/Editor).
static std::string guessModuleName(StringRef File) {
  llvm::SmallVector<StringRef, 32> Parts;
  for (auto It = llvm::sys::path::begin(File); It != llvm::sys::path::end(File);
       ++It)
    Parts.push_back(*It);
  for (size_t I = 0; I + 1 < Parts.size(); ++I) {
    if (Parts[I] != "Source")
      continue;
    bool IsEngine = false;
    for (size_t J = 0; J < I; ++J)
      if (Parts[J] == "Engine")
        IsEngine = true;
    if (!IsEngine)
      return Parts[I + 1].str();
    // Engine: .../Engine/Source/<Category>/<Module>/ — but plugin modules sit
    // directly under Source (Plugins/<P>/Source/<Module>).
    StringRef Next = Parts[I + 1];
    bool IsCategory = Next == "Runtime" || Next == "Developer" ||
                      Next == "Editor" || Next == "Programs";
    size_t ModIdx = IsCategory ? I + 2 : I + 1;
    return ModIdx < Parts.size() ? Parts[ModIdx].str() : "";
  }
  return "";
}

// ---------------------------------------------------------------------------
// .o.rsp token processing
// ---------------------------------------------------------------------------

/// Exact-token flags consuming the NEXT token as a path value.
static bool isSeparatePathFlag(StringRef Arg) {
  static const char * const Flags[] = {
      "-I", "-isystem", "-isystem-after", "-idirafter", "-iprefix",
      "-iwithprefix", "-iwithprefixbefore", "-isysroot", "-include",
      "-iframework", "-F", "-L", "-resource-dir", "--sysroot",
      "--gcc-toolchain", "-dependency-file",
  };
  for (const char *F : Flags)
    if (Arg == F)
      return true;
  return false;
}

/// Exact-token flags consuming the NEXT token as a non-path value.
/// True for `NAME_API=` / `NAME_NON_ATTRIBUTED_API=` define values with an
/// empty replacement — module export macros that UBT supplies via the
/// force-included SharedDefinitions headers, never on the command line.
static bool isRedundantApiDefine(StringRef Def) {
  size_t Eq = Def.find('=');
  if (Eq == StringRef::npos || Eq + 1 != Def.size())
    return false;
  StringRef Name = Def.take_front(Eq);
  return Name.size() > 4 && Name.ends_with("_API");
}

static bool isSeparateValueFlag(StringRef Arg) {
  static const char * const Flags[] = {
      "-target", "-x",   "-Xclang", "-Xassembler", "-Xlinker", "-u",
      "-l",      "-D",   "-U",      "-std",
  };
  for (const char *F : Flags)
    if (Arg == F)
      return true;
  return false;
}

/// Exact-token flags dropped together with their separate value
/// (build artifacts / outputs clangd must not see).
static bool isDropWithValueFlag(StringRef Arg) {
  return Arg == "-o" || Arg == "-MF" || Arg == "-MT" || Arg == "-MQ" ||
         Arg == "-include-pch" || Arg == "-dependency-file";
}

/// Flags dropped on their own. -Werror is a build-gate concern: UE headers
/// emit warnings that must not become editor errors.
static bool isDropFlag(StringRef Arg) {
  return Arg == "-c" || Arg == "-MD" || Arg == "-MMD" || Arg == "-save-temps" ||
         Arg == "-###" || Arg == "-v" || Arg == "-Werror";
}

/// Joined-form flags that must be dropped entirely ("-include-pch<gch>",
/// "-MF<dep>", ...). clangd builds its own preamble; a stale .gch would only
/// hurt.
static bool isJoinedDropFlag(StringRef Arg) {
  return (Arg.size() > 12 && Arg.substr(0, 12) == "-include-pch") ||
         (Arg.size() > 3 && (Arg.substr(0, 3) == "-MF" ||
                             Arg.substr(0, 3) == "-MT" ||
                             Arg.substr(0, 3) == "-MQ"));
}

/// Joined-form path flags ("-isystem<path>", "--sysroot=<path>").
/// Returns prefix length including '=' for eq-forms, else the flag length.
static unsigned joinedPathFlagPrefix(StringRef Arg) {
  static const char * const Prefixes[] = {
      "-iwithprefixbefore", "-iwithprefix", "-isystem-after", "-isystem",
      "-idirafter", "-iprefix", "-isysroot", "-iframework", "-include",
      "-I", "-F", "-L",
  };
  for (const char *P : Prefixes) {
    size_t Len = strlen(P);
    if (Arg.size() <= Len || Arg.substr(0, Len) != P)
      continue;
    StringRef Rest = Arg.substr(Len);
    // Reject flag-like continuations and '=' (eq-forms handled below).
    if (Rest.empty() || Rest.starts_with("-") || Rest.starts_with("="))
      continue;
    // "-include" must not swallow "-include-pch" — isJoinedDropFlag ran first.
    return Len;
  }
  static const char * const EqPrefixes[] = {
      "--sysroot=", "--gcc-toolchain=", "-resource-dir=",
      "-dependency-file=", "-isystem=", "-isystem-after=", "-iframework=",
  };
  for (const char *P : EqPrefixes) {
    size_t Len = strlen(P);
    if (Arg.size() > Len && Arg.substr(0, Len) == P)
      return Len; // prefix includes '='
  }
  return 0;
}

static std::string absolutize(StringRef Path, StringRef EngineSourceDir) {
  if (EngineSourceDir.empty() || is_absolute(Path))
    return Path.str();
  llvm::SmallString<256> Buf(EngineSourceDir);
  llvm::sys::path::append(Buf, Path);
  llvm::sys::path::remove_dots(Buf);
  return Buf.str().str();
}

/// Tokenize + expand nested @response files (UBT rsps reference
/// @Module.Shared.rsp). Returns owned strings.
static std::vector<std::string> loadRspArgs(const std::string &RspPath) {
  auto Buf = llvm::MemoryBuffer::getFile(RspPath);
  if (!Buf || (*Buf)->getBufferSize() == 0)
    return {};
  llvm::BumpPtrAllocator Alloc;
  llvm::StringSaver Saver(Alloc);
  llvm::SmallVector<const char *, 64> Argv;
  llvm::cl::TokenizeGNUCommandLine((*Buf)->getBuffer(), Saver, Argv);
  llvm::cl::ExpandResponseFiles(Saver, llvm::cl::TokenizeGNUCommandLine, Argv);
  std::vector<std::string> Out;
  Out.reserve(Argv.size());
  for (const char *A : Argv)
    if (A)
      Out.emplace_back(A);
  return Out;
}

/// Clean raw .o.rsp tokens into clangd-usable args: drop build artifacts,
/// drop source operands, absolutize engine-relative paths.
static std::vector<std::string>
cleanRspArgs(const std::vector<std::string> &Raw, StringRef EngineSourceDir) {
  std::vector<std::string> Out;
  Out.reserve(Raw.size());
  for (size_t I = 0; I < Raw.size(); ++I) {
    const std::string &A = Raw[I];
    if (isDropFlag(A) || isJoinedDropFlag(A))
      continue;
    // UBT compiles against a .gch PCH our clang cannot consume (different
    // clang commit). Two options:
    //  - UCLANGD_UE_PCH=1 + a sibling ".pch" generated by OUR clang driver
    //    from the same .gch.rsp — pass it via -include-pch so the AST phase
    //    loads it instead of re-parsing every engine header.
    //  - otherwise force-include the PCH's source header so the preamble
    //    sees an identical environment.
    if (A == "-include-pch") {
      ++I;
      if (I >= Raw.size())
        break;
      std::string Pch = absolutize(Raw[I], EngineSourceDir);
      bool IsGch = Pch.size() > 4 &&
                   Pch.compare(Pch.size() - 4, 4, ".gch") == 0;
      if (IsGch) {
        // Our generated PCH lives next to the .gch as "<name>.pch" and must
        // be at least as fresh (UBT rebuilds the .gch whenever inputs
        // change; a stale .pch would serve outdated declarations).
        std::string Ours = Pch.substr(0, Pch.size() - 4) + ".pch";
        llvm::sys::fs::file_status PchSt, GchSt;
        bool Fresh =
            !llvm::sys::fs::status(Ours, PchSt) &&
            !llvm::sys::fs::status(Pch, GchSt) &&
            PchSt.getLastModificationTime() >=
                GchSt.getLastModificationTime();
        if (Fresh) {
          Out.push_back("-include-pch");
          Out.push_back(Ours);
          continue;
        }
      } else if (!IsGch && llvm::sys::fs::exists(Pch) &&
                 llvm::sys::path::extension(Pch) == ".pch") {
        // Already a .pch path (e.g. from a rewritten managed rsp).
        Out.push_back("-include-pch");
        Out.push_back(Pch);
        continue;
      }
      if (IsGch) {
        std::string Src = Pch.substr(0, Pch.size() - 4);
        if (llvm::sys::fs::exists(Src)) {
          Out.push_back("-include");
          Out.push_back(Src);
        }
      }
      continue;
    }
    if (isDropWithValueFlag(A)) {
      ++I; // consume the value too
      continue;
    }
    if (isSeparatePathFlag(A)) {
      Out.push_back(A);
      if (I + 1 < Raw.size())
        Out.push_back(absolutize(Raw[++I], EngineSourceDir));
      continue;
    }
    if (isSeparateValueFlag(A)) {
      Out.push_back(A);
      if (I + 1 < Raw.size())
        Out.push_back(Raw[++I]);
      continue;
    }
    unsigned PrefixLen = joinedPathFlagPrefix(A);
    if (PrefixLen) {
      Out.push_back(
          (StringRef(A).substr(0, PrefixLen) +
           absolutize(StringRef(A).substr(PrefixLen), EngineSourceDir))
              .str());
      continue;
    }
    // Bare operand: drop source files, keep anything else.
    if (!A.empty() && A[0] != '-' && isSourceFileName(A))
      continue;
    Out.push_back(A);
  }
  return Out;
}

// ---------------------------------------------------------------------------
// .generated.h stub injection (E7)
// ---------------------------------------------------------------------------
//
// UE headers end with `#include "X.generated.h"` — UHT output that only
// exists after a build/UHT run. When it is missing the whole TU fails to
// parse. We detect missing generated includes, write minimal stub headers
// (line-exact GENERATED_BODY/UCLASS macro expansions scraped from the
// includer, plus a `typedef <Base> Super` so Super:: calls keep working),
// and expose them through a -vfsoverlay YAML appended to the command.

/// A generated-header include that resolved nowhere on the real FS.
struct GenStubNeed {
  std::string IncludeName;             // e.g. "Foo.generated.h" or "UHT/Foo.generated.h"
  bool Angled = false;                 // written as <...> — includer dir not probed
  std::string IncluderDir;             // dir of the header containing the include
  std::string IncluderPath;            // that header (base-class + line scrape)
  std::vector<std::string> ProbeDirs;  // resolution order used for existence checks
};

/// Per-project stub state: discovered needs + materialized overlay.
struct GenStubProject {
  std::string Root;
  std::string YamlPath;
  /// "<includerDir>\x1f<includeName>" -> need
  llvm::StringMap<GenStubNeed> Needs;
  /// needs whose stub file was already written
  llvm::StringSet<> Written;
  std::string YamlContents; // last written YAML ("" = none)
};

/// Read up to `Cap` bytes of a file; "" on failure.
static std::string readHead(const std::string &Path, size_t Cap = 512 * 1024) {
  auto Buf = llvm::MemoryBuffer::getFile(Path);
  if (!Buf)
    return "";
  StringRef Data = (*Buf)->getBuffer();
  if (Data.size() > Cap)
    Data = Data.take_front(Cap);
  return Data.str();
}

/// Map a GENERATED_*/UCLASS-style macro use to the FID suffix the real
/// .generated.h would define for that line.
static StringRef genBodySuffix(StringRef Macro) {
  if (Macro == "GENERATED_BODY" || Macro == "GENERATED_USTRUCT_BODY")
    return "_GENERATED_BODY";
  if (Macro == "GENERATED_BODY_LEGACY" || Macro == "GENERATED_UCLASS_BODY" ||
      Macro == "GENERATED_IINTERFACE_BODY" || Macro == "GENERATED_UINTERFACE_BODY")
    return "_GENERATED_BODY_LEGACY";
  if (Macro == "UCLASS" || Macro == "UINTERFACE")
    return "_PROLOG";
  if (Macro == "VINTERFACES")
    return "_VINTERFACES";
  return "";
}

/// First `class|struct X : public Base` base specifier in a header.
static std::string scrapeBaseClass(const std::string &HeaderSrc) {
  // [^;{]* keeps the match inside one declaration; 'public' may be preceded
  // by API macros between 'class' and the class name.
  static const llvm::Regex Re(
      "class[^;{}]*:[[:blank:]]*(public|protected|private)[[:blank:]]+"
      "(virtual[[:blank:]]+)?([A-Za-z_][A-Za-z0-9_]*)");
  llvm::SmallVector<llvm::StringRef, 6> M;
  if (Re.match(HeaderSrc, &M) && M.size() > 3)
    return M[3].str();
  return "";
}

/// Build stub content for one missing generated header. Line-exact: we only
/// define the FID_<line>_<suffix> macros the includer actually uses, so the
/// stub stays tiny and cannot collide with real generated headers (which
/// redefine CURRENT_FILE_ID per include anyway).
static std::string makeGenStub(const GenStubNeed &Need) {
  std::string Src = readHead(Need.IncluderPath);
  std::string Base = scrapeBaseClass(Src);

  // Collect (line, suffix) pairs for every generated-body macro use.
  llvm::StringMap<std::string> Lines; // "<line>\x1f<suffix>" -> ""
  llvm::StringSet<> Seen;
  size_t Pos = 0;
  unsigned Line = 1;
  static const llvm::Regex UseRe(
      "(^|[^A-Za-z0-9_])(GENERATED_BODY_LEGACY|GENERATED_UCLASS_BODY|"
      "GENERATED_IINTERFACE_BODY|GENERATED_UINTERFACE_BODY|"
      "GENERATED_USTRUCT_BODY|GENERATED_BODY|UINTERFACE|VINTERFACES|UCLASS)"
      "[[:blank:]]*\\(");
  while (Pos < Src.size()) {
    size_t Eol = Src.find('\n', Pos);
    if (Eol == std::string::npos)
      Eol = Src.size();
    StringRef Text(Src.data() + Pos, Eol - Pos);
    llvm::SmallVector<llvm::StringRef, 4> M;
    if (UseRe.match(Text, &M) && M.size() > 2) {
      StringRef Suffix = genBodySuffix(M[2]);
      if (!Suffix.empty()) {
        std::string Key = llvm::Twine(Line).str() + "\x1f" + Suffix.str();
        if (Seen.insert(Key).second)
          Lines[Key] = "";
      }
    }
    ++Line;
    Pos = Eol + 1;
  }

  std::string Out;
  Out += "// UClangd stub: " + Need.IncludeName +
         " missing (UHT output not generated?). Minimal stand-in so the TU\n";
  Out += "// still parses — run UHT/a build for full reflection fidelity.\n";
  Out += "#pragma once\n#define CURRENT_FILE_ID FID_UCSTUB\n";
  bool HasBody = false;
  for (const auto &KV : Lines) {
    StringRef Key = KV.first();
    size_t Sep = Key.find('\x1f');
    StringRef LineStr = Key.substr(0, Sep);
    StringRef Suffix = Key.substr(Sep + 1);
    bool IsBody = Suffix == "_GENERATED_BODY" || Suffix == "_GENERATED_BODY_LEGACY";
    Out += "#define FID_UCSTUB_" + LineStr.str() + Suffix.str();
    if (IsBody && !Base.empty()) {
      Out += " typedef " + Base + " Super;";
      HasBody = true;
    }
    Out += "\n";
  }
  if (!HasBody && !Base.empty()) {
    // No GENERATED_BODY use found (e.g. macro spelled differently) — still
    // give the class a Super typedef via the prolog slot of the first UCLASS.
    Out += "// (no generated-body macro use detected)\n";
  }
  return Out;
}

/// Write stub files for all unwritten needs; (re)write the overlay YAML when
/// the need set changed. Returns the YAML path, or "" when nothing is stubbed.
static std::string materializeGenStubs(GenStubProject &Proj) {
  if (Proj.Needs.empty()) {
    if (!Proj.YamlContents.empty()) {
      // All stubs resolved — neutralize the overlay.
      Proj.YamlContents = "";
      llvm::sys::fs::remove(Proj.YamlPath);
    }
    return "";
  }

  // Write stub files (content is deterministic per need).
  for (const auto &KV : Proj.Needs) {
    if (!Proj.Written.count(KV.first())) {
      const GenStubNeed &Need = KV.second;
      // Stub filename: hash of overlay key — flat, collision-free enough.
      std::string StubName =
          "stub-" + llvm::utohexstr(llvm::hash_value(KV.first())) + ".h";
      std::string StubPath = Proj.Root + "/.vscode/uclangd/gen-stubs/" + StubName;
      std::error_code EC =
          llvm::sys::fs::create_directories(llvm::sys::path::parent_path(StubPath));
      std::string Content = makeGenStub(Need);
      llvm::raw_fd_ostream OS(StubPath, EC);
      if (!EC)
        OS << Content;
      Proj.Written.insert(KV.first());
    }
  }

  // Build YAML grouping needs by includer dir; includes with a '/' in the
  // name become nested directory nodes inside that root.
  llvm::StringMap<llvm::SmallVector<const GenStubNeed *, 4>> ByDir;
  for (const auto &KV : Proj.Needs)
    ByDir[KV.second.IncluderDir].push_back(&KV.second);

  std::string Y = "{\n  'version': 0,\n  'case-sensitive': 'false',\n"
                  "  'roots': [\n";
  bool FirstRoot = true;
  for (const auto &DKV : ByDir) {
    if (!FirstRoot)
      Y += ",\n";
    FirstRoot = false;
    Y += "    { 'name': '" + DKV.first().str() + "', 'type': 'directory',\n"
         "      'contents': [\n";
    // Group files by their parent subdir inside the includer dir.
    llvm::StringMap<llvm::SmallVector<std::pair<std::string, std::string>, 4>> Sub;
    for (const GenStubNeed *N : DKV.second) {
      std::string StubName =
          "stub-" + llvm::utohexstr(llvm::hash_value(
               N->IncluderDir + "\x1f" + N->IncludeName)) + ".h";
      std::string StubPath = Proj.Root + "/.vscode/uclangd/gen-stubs/" + StubName;
      // IncludeName may contain '/' — split into dir part + basename.
      size_t Slash = N->IncludeName.find_last_of('/');
      std::string SubDir = Slash == std::string::npos ? "" : N->IncludeName.substr(0, Slash);
      std::string Base = Slash == std::string::npos ? N->IncludeName : N->IncludeName.substr(Slash + 1);
      Sub[SubDir].push_back({Base, StubPath});
    }
    bool FirstFile = true;
    for (const auto &SKV : Sub) {
      std::string SubDir = SKV.first().str();
      if (!SubDir.empty()) {
        if (!FirstFile)
          Y += ",\n";
        FirstFile = false;
        Y += "        { 'name': '" + SubDir + "', 'type': 'directory',\n"
             "          'contents': [\n";
        bool FirstSub = true;
        for (const auto &F : SKV.second) {
          if (!FirstSub)
            Y += ",\n";
          FirstSub = false;
          Y += "            { 'name': '" + F.first + "', 'type': 'file',\n"
               "              'external-contents': '" + F.second + "' }";
        }
        Y += "\n          ] }";
      } else {
        for (const auto &F : SKV.second) {
          if (!FirstFile)
            Y += ",\n";
          FirstFile = false;
          Y += "        { 'name': '" + F.first + "', 'type': 'file',\n"
               "          'external-contents': '" + F.second + "' }";
        }
      }
    }
    Y += "\n      ] }";
  }
  Y += "\n  ]\n}\n";

  // Atomic-ish write; skip when unchanged.
  if (Y != Proj.YamlContents) {
    std::error_code EC =
        llvm::sys::fs::create_directories(llvm::sys::path::parent_path(Proj.YamlPath));
    std::string Tmp = Proj.YamlPath + ".tmp";
    {
      llvm::raw_fd_ostream OS(Tmp, EC);
      if (EC)
        return "";
      OS << Y;
    }
    llvm::sys::fs::rename(Tmp, Proj.YamlPath);
    Proj.YamlContents = std::move(Y);
    log("UeCompilationDatabase: {0} generated-header stub(s) under {1}",
        Proj.Needs.size(), Proj.Root);
  }
  return Proj.YamlPath;
}

/// Scan a header for `#include "*.generated.h"` and record needs for those
/// that resolve nowhere. `ProbeDirs` = includer dir (unless angled) + the
/// command's -I/-isystem dirs, in search order.
static void scanGenIncludes(const std::string &HeaderPath,
                            llvm::StringMap<GenStubNeed> &Needs,
                            const std::vector<std::string> &ProbeDirs) {
  std::string Src = readHead(HeaderPath);
  if (Src.empty())
    return;
  static const llvm::Regex IncRe(
      "#[[:blank:]]*include[[:blank:]]*\"([^\"]*\\.generated\\.h)\""
      "|#[[:blank:]]*include[[:blank:]]*<([^>]*\\.generated\\.h)>");
  size_t Offset = 0;
  llvm::StringSet<> Local;
  while (Offset < Src.size()) {
    size_t BOL = Src.find('#', Offset);
    if (BOL == std::string::npos)
      break;
    size_t EOL = Src.find('\n', BOL);
    if (EOL == std::string::npos)
      EOL = Src.size();
    StringRef Line(Src.data() + BOL, EOL - BOL);
    Offset = EOL + 1;
    llvm::SmallVector<llvm::StringRef, 4> M;
    if (!IncRe.match(Line, &M) || M.size() < 3)
      continue;
    // Group 1 = quoted name, group 2 = angled name; exactly one is non-empty.
    bool Angled = M[1].empty();
    StringRef Name = Angled ? M[2] : M[1];
    if (Name.empty() || !Local.insert(Name).second)
      continue;
    // Resolve: quoted includes probe the includer's dir first, then -I dirs.
    std::vector<std::string> Probes;
    std::string IncluderDir = llvm::sys::path::parent_path(HeaderPath).str();
    if (!Angled)
      Probes.push_back(IncluderDir);
    for (const std::string &D : ProbeDirs)
      Probes.push_back(D);
    bool Found = false;
    for (const std::string &D : Probes) {
      if (llvm::sys::fs::exists(D + "/" + Name.str())) {
        Found = true;
        break;
      }
    }
    if (Found)
      continue;
    std::string Key = IncluderDir + "\x1f" + Name.str();
    if (Needs.count(Key))
      continue;
    GenStubNeed Need;
    Need.IncludeName = Name.str();
    Need.Angled = Angled;
    Need.IncluderDir = IncluderDir;
    Need.IncluderPath = HeaderPath;
    Need.ProbeDirs = std::move(Probes);
    Needs[Key] = std::move(Need);
  }
}

/// Collect header files worth scanning for a TU: the file itself (headers),
/// its same-stem sibling header (sources), and direct quoted .h includes of
/// those (one level — covers Foo.cpp -> Foo.h -> Foo.generated.h and
/// Foo.h -> Bar.h -> Bar.generated.h).
static std::vector<std::string>
collectGenScanCandidates(StringRef File, const std::vector<std::string> &IncDirs) {
  std::vector<std::string> Out;
  llvm::StringSet<> Seen;
  auto Add = [&](const std::string &P) {
    if (!P.empty() && Seen.insert(P).second &&
        llvm::sys::fs::exists(P) && Out.size() < 24)
      Out.push_back(P);
  };

  StringRef Ext = llvm::sys::path::extension(File);
  bool IsHeader = Ext == ".h" || Ext == ".hh" || Ext == ".hpp" || Ext == ".hxx" ||
                  Ext == ".inl";
  std::vector<std::string> Seeds;
  if (IsHeader)
    Seeds.push_back(File.str());
  // Same-stem sibling headers for source files (Foo.cpp -> Foo.h/.hpp).
  if (!IsHeader || Ext == ".h") {
    std::string Stem = llvm::sys::path::stem(File).str();
    std::string Dir = llvm::sys::path::parent_path(File).str();
    for (StringRef HExt : {".h", ".hpp", ".hh", ".hxx", ".inl"}) {
      std::string P = Dir + "/" + Stem + HExt.str();
      if (llvm::sys::fs::exists(P))
        Seeds.push_back(P);
    }
  }
  // Direct quoted .h includes inside seeds (depth 1).
  std::vector<std::string> Level2;
  for (const std::string &Seed : Seeds) {
    Add(Seed);
    std::string Src = readHead(Seed, 128 * 1024);
    static const llvm::Regex IncRe(
        "#[[:blank:]]*include[[:blank:]]*\"([^\"]+\\.(h|hpp|hh|hxx|inl))\"");
    size_t Offset = 0;
    int Found = 0;
    while (Offset < Src.size() && Found < 8) {
      size_t BOL = Src.find('#', Offset);
      if (BOL == std::string::npos)
        break;
      size_t EOL = Src.find('\n', BOL);
      if (EOL == std::string::npos)
        EOL = Src.size();
      StringRef Line(Src.data() + BOL, EOL - BOL);
      Offset = EOL + 1;
      llvm::SmallVector<llvm::StringRef, 3> M;
      if (!IncRe.match(Line, &M) || M.size() < 2)
        continue;
      StringRef Name = M[1];
      if (Name.contains(".generated.h"))
        continue;
      std::string Dir = llvm::sys::path::parent_path(Seed).str();
      std::vector<std::string> Probes{Dir};
      Probes.insert(Probes.end(), IncDirs.begin(), IncDirs.end());
      for (const std::string &D : Probes) {
        std::string P = D + "/" + Name.str();
        if (llvm::sys::fs::exists(P)) {
          Level2.push_back(P);
          ++Found;
          break;
        }
      }
    }
  }
  for (const std::string &P : Level2)
    Add(P);
  return Out;
}

/// Extract -I/-isystem dirs from a command line (pairs + joined forms).
static std::vector<std::string> extractIncludeDirs(
    const std::vector<std::string> &Args) {
  std::vector<std::string> Out;
  static const llvm::StringSet<> PairFlags = {
      "-I", "-isystem", "-isystem-after", "-idirafter", "-iquote",
  };
  for (size_t I = 1; I < Args.size(); ++I) {
    const std::string &A = Args[I];
    if (PairFlags.count(A) && I + 1 < Args.size()) {
      Out.push_back(Args[++I]);
      continue;
    }
    for (StringRef P : {"-isystem-after", "-isystem", "-idirafter", "-iquote", "-I"}) {
      // Joined form -I<dir> / -isystem<dir> (no '=' separator for these).
      if (A.size() > P.size() + 1 && A.substr(0, P.size()) == P &&
          A[P.size()] != '-') {
        Out.push_back(A.substr(P.size()));
        break;
      }
    }
  }
  return Out;
}

// ---------------------------------------------------------------------------
// Impl
// ---------------------------------------------------------------------------

} // namespace

struct UeCompilationDatabase::Impl {
  std::unique_ptr<tooling::CompilationDatabase> Base;

  mutable std::mutex Mu;
  mutable llvm::StringMap<std::vector<tooling::CompileCommand>> Cache;
  /// ancestor dir -> lazily built .o.rsp index
  mutable llvm::StringMap<std::shared_ptr<RspIndex>> Indexes;
  /// Compiler argv[0] captured from the first real command seen.
  mutable std::string Argv0;

  /// .generated.h stub injection state, keyed by Intermediate ancestor.
  mutable std::mutex GenMu;
  mutable llvm::StringMap<std::shared_ptr<GenStubProject>> GenProjects;

  explicit Impl(std::unique_ptr<tooling::CompilationDatabase> B) : Base(std::move(B)) {}

  std::shared_ptr<RspIndex> indexForFile(StringRef File) const {
    std::string Ancestor = findIntermediateAncestor(File);
    if (Ancestor.empty())
      return nullptr;
    {
      std::lock_guard<std::mutex> Lock(Mu);
      auto It = Indexes.find(Ancestor);
      if (It != Indexes.end())
        return It->second;
    }
    auto Idx = std::make_shared<RspIndex>();
    std::string BuildDir = Ancestor + "/Intermediate/Build";
    if (!llvm::sys::fs::is_directory(BuildDir))
      BuildDir = Ancestor + "/Intermediate";
    buildRspIndex(BuildDir, *Idx);
    log("UeCompilationDatabase: indexed {0} .o.rsp stems under {1}",
        Idx->Stems.size(), BuildDir);
    std::lock_guard<std::mutex> Lock(Mu);
    return Indexes.try_emplace(Ancestor, std::move(Idx)).first->second;
  }

  /// Best .o.rsp path for a TU (basename match under its nearest
  /// */Intermediate/Build ancestor). "" when none. Headers fall back to
  /// same-basename source extensions — .o.rsp files are named after the
  /// .cpp/.cxx TU, never the .h.
  std::string findRspForFile(StringRef File) const {
    auto Idx = indexForFile(File);
    if (!Idx)
      return "";
    StringRef BaseName = llvm::sys::path::filename(File);
    llvm::SmallVector<std::string, 8> Candidates;
    Candidates.push_back(BaseName.str());
    StringRef Ext = llvm::sys::path::extension(BaseName);
    if (!Ext.empty()) {
      std::string Stem = BaseName.drop_back(Ext.size()).str();
      for (StringRef SrcExt : {".cpp", ".cxx", ".cc", ".c", ".mm", ".m"})
        Candidates.push_back(Stem + SrcExt.str());
    }
    std::string Module = guessModuleName(File);
    int BestScore = -1;
    const std::string *Best = nullptr;
    for (const std::string &Cand : Candidates) {
      auto It = Idx->Stems.find(Cand);
      if (It == Idx->Stems.end())
        continue;
      for (const std::string &P : It->second) {
        int S = scoreRspCandidate(P, Module);
        if (S > BestScore) {
          BestScore = S;
          Best = &P;
        }
      }
      if (Best)
        break; // first candidate with any match wins
    }
    if (Best)
      return *Best;
    // Headers without a same-stem TU (shared/umbrella headers) still need
    // the module's toolchain flags (-fno-rtti, -nostdinc++, ...) for PCH
    // validation — borrow the best-scoring .o.rsp in the index.
    StringRef Ext0 = llvm::sys::path::extension(BaseName);
    if (Ext0 == ".h" || Ext0 == ".hpp" || Ext0 == ".hh" || Ext0 == ".inl") {
      for (const auto &KV : Idx->Stems)
        for (const std::string &P : KV.second) {
          int S = scoreRspCandidate(P, Module);
          if (S > BestScore) {
            BestScore = S;
            Best = &P;
          }
        }
    }
    return Best ? *Best : "";
  }

  /// Merge .o.rsp flags into a UE-minimal command. Returns true when the
  /// command was modified.
  bool adjustCommand(tooling::CompileCommand &Cmd, StringRef File) const {
    if (!needsUeNormalization(Cmd.CommandLine, File))
      return false;

    std::string EngineRoot = detectEngineRoot(Cmd.CommandLine, File);
    std::string EngineSrc = engineSourceDir(EngineRoot);
    std::string RspPath = EngineSrc.empty() ? "" : findRspForFile(File);

    if (!RspPath.empty()) {
      std::vector<std::string> Raw = loadRspArgs(RspPath);
      if (!Raw.empty()) {
        std::vector<std::string> Clean = cleanRspArgs(Raw, EngineSrc);
        std::vector<std::string> Merged;
        Merged.push_back(Cmd.CommandLine.empty() ? "clang++"
                                                  : Cmd.CommandLine[0]);
        llvm::StringMap<bool> Seen;
        auto Add = [&](const std::string &A) {
          if (!Seen.count(A)) {
            Seen[A] = true;
            Merged.push_back(A);
          }
        };
        // Separate flag+value pairs must dedup as a UNIT: dropping a
        // repeated "-include"/"-I"/"-D" token while keeping its value
        // would orphan the value as a stray operand (clangd then discards
        // it as a non-primary input — silently losing e.g.
        // Definitions.<Project>.h and every UE_MODULE_NAME define).
        auto AddPair = [&](const std::string &Flag, const std::string &Val) {
          std::string Key = Flag + "\x1f" + Val;
          if (!Seen.count(Key)) {
            Seen[Key] = true;
            Merged.push_back(Flag);
            Merged.push_back(Val);
          }
        };
        for (size_t i = 0; i < Clean.size(); ++i) {
          const std::string &A = Clean[i];
          if ((isSeparatePathFlag(A) || isSeparateValueFlag(A)) &&
              i + 1 < Clean.size()) {
            AddPair(A, Clean[++i]);
            continue;
          }
          Add(A);
        }
        for (size_t I = 1; I < Cmd.CommandLine.size(); ++I) {
          if (Cmd.CommandLine[I] == Cmd.Filename)
            continue;
          const std::string &A = Cmd.CommandLine[I];
          if ((isSeparatePathFlag(A) || isSeparateValueFlag(A)) &&
              I + 1 < Cmd.CommandLine.size() &&
              Cmd.CommandLine[I + 1] != Cmd.Filename) {
            // Drop redundant `-D <NAME>_API=` pairs: UBT does not pass
            // module API macros on the compile line — the force-included
            // SharedDefinitions.*.h chain defines them properly. The
            // managed CDB carries ~4500 empty `XXX_API=` defines that only
            // collide with those headers (macro-redefined warnings).
            if (A == "-D" && isRedundantApiDefine(Cmd.CommandLine[I + 1])) {
              ++I;
              continue;
            }
            AddPair(A, Cmd.CommandLine[++I]);
            continue;
          }
          if (A.rfind("-D", 0) == 0 && A.size() > 3 &&
              isRedundantApiDefine(A.substr(2)))
            continue;
          Add(A);
        }
        Cmd.CommandLine = std::move(Merged);
        Cmd.Directory = EngineSrc;
        log("UeCompilationDatabase: merged {0} flags from {1} for {2}",
            Clean.size(), RspPath, File);
        return true;
      }
    }

    // No usable .o.rsp: pin the C++ standard UE5.x requires.
    bool HasStd = false;
    for (const std::string &A : Cmd.CommandLine)
      if (A.rfind("-std", 0) == 0)
        HasStd = true;
    if (!HasStd) {
      Cmd.CommandLine.push_back("-std=c++20");
      log("UeCompilationDatabase: injected -std=c++20 for {0} (no .o.rsp)",
          File);
      return true;
    }
    return false;
  }

  /// E7: detect `#include "*.generated.h"` that resolves nowhere, materialize
  /// stub headers, and append -vfsoverlay so clang's header search finds
  /// them. Runs for every command (not just normalized ones) — a full-UBT
  /// command can still hit a missing generated header.
  void injectGenStubs(tooling::CompileCommand &Cmd, StringRef File) const {
    std::string Ancestor = findIntermediateAncestor(File);
    if (Ancestor.empty())
      return;
    std::vector<std::string> IncDirs = extractIncludeDirs(Cmd.CommandLine);
    std::vector<std::string> Candidates =
        collectGenScanCandidates(File, IncDirs);
    if (Candidates.empty())
      return;

    std::lock_guard<std::mutex> Lock(GenMu);
    auto &Slot = GenProjects.try_emplace(
        Ancestor, std::make_shared<GenStubProject>()).first->second;
    GenStubProject &Proj = *Slot;
    if (Proj.Root.empty()) {
      Proj.Root = Ancestor;
      Proj.YamlPath = Ancestor + "/.vscode/uclangd/gen-stubs/overlay.yaml";
    }
    for (const std::string &H : Candidates)
      scanGenIncludes(H, Proj.Needs, IncDirs);
    // Revalidate: UHT may have produced the header since the last scan.
    for (auto It = Proj.Needs.begin(); It != Proj.Needs.end();) {
      const GenStubNeed &N = It->second;
      bool Found = false;
      for (const std::string &D : N.ProbeDirs)
        if (llvm::sys::fs::exists(D + "/" + N.IncludeName)) {
          Found = true;
          break;
        }
      if (Found) {
        Proj.Written.erase(It->getKey());
        auto Dead = It++;
        Proj.Needs.erase(Dead);
      } else {
        ++It;
      }
    }
    std::string Yaml = materializeGenStubs(Proj);
    if (Yaml.empty())
      return;
    // -vfsoverlay is JoinedOrSeparate in the driver but its joined form leaks
    // a literal '=' into the cc1 value — pass flag and path as two args.
    for (size_t I = 0; I < Cmd.CommandLine.size(); ++I)
      if (Cmd.CommandLine[I] == "-vfsoverlay" ||
          Cmd.CommandLine[I].rfind("-vfsoverlay=", 0) == 0 ||
          Cmd.CommandLine[I].rfind("--vfsoverlay", 0) == 0)
        return; // already injected (or user-provided)
    // The merged UE command may already end in a `--` separator; anything
    // appended after it is treated as an input and stripped by
    // CommandMangler. Insert the flag pair before the last `--` instead.
    auto Dash = std::find(Cmd.CommandLine.rbegin(), Cmd.CommandLine.rend(),
                          std::string("--"));
    auto Pos = Dash == Cmd.CommandLine.rend()
                   ? Cmd.CommandLine.end()
                   : Dash.base() - 1;
    Cmd.CommandLine.insert(Pos, {"-vfsoverlay", Yaml});
    log("UeCompilationDatabase: injected generated-header stubs for {0}",
        File);
  }

  /// Synthesize a command for a TU absent from the CDB (engine sources, or
  /// project files whose path changed since UBT last generated the DB) when
  /// a same-named .o.rsp exists under an Intermediate/Build tree. Project
  /// TUs match by file basename — UBT names .o.rsp after the TU, so a
  /// moved/renamed file still resolves to its module's flags.
  std::optional<tooling::CompileCommand>
  synthesizeCommand(StringRef File) const {
    if (!isSourceFileName(llvm::sys::path::filename(File)))
      return std::nullopt;
    std::string RspPath = findRspForFile(File);
    if (RspPath.empty())
      return std::nullopt;
    std::vector<std::string> Raw = loadRspArgs(RspPath);
    if (Raw.empty())
      return std::nullopt;
    // UBT compiles every TU (project and engine) with working directory
    // <Engine>/Source. Engine files carry /Engine/ in their path; for
    // project files detect the root from absolute paths inside the rsp.
    std::string EngineRoot = findEngineRoot(File);
    if (EngineRoot.empty())
      EngineRoot = detectEngineRoot(Raw, File);
    std::string EngineSrc = engineSourceDir(EngineRoot);
    std::vector<std::string> Clean = cleanRspArgs(Raw, EngineSrc);

    tooling::CompileCommand Cmd;
    Cmd.Directory = EngineSrc.empty()
                        ? llvm::sys::path::parent_path(RspPath).str()
                        : EngineSrc;
    Cmd.Filename = File.str();
    Cmd.CommandLine.push_back(Argv0.empty() ? "clang++" : Argv0);
    for (const std::string &A : Clean)
      Cmd.CommandLine.push_back(A);
    log("UeCompilationDatabase: synthesized command for {0} via {1}", File,
        RspPath);
    return Cmd;
  }
};

UeCompilationDatabase::UeCompilationDatabase(
    std::unique_ptr<tooling::CompilationDatabase> Base, llvm::StringRef CDBPath)
    : UeImpl(std::make_unique<Impl>(std::move(Base))) {
  (void)CDBPath; // reserved: project-root anchoring for future heuristics
}

UeCompilationDatabase::~UeCompilationDatabase() = default;

std::vector<tooling::CompileCommand>
UeCompilationDatabase::getCompileCommands(llvm::StringRef FilePath) const {
  {
    std::lock_guard<std::mutex> Lock(UeImpl->Mu);
    auto It = UeImpl->Cache.find(FilePath);
    if (It != UeImpl->Cache.end())
      return It->second;
  }

  std::vector<tooling::CompileCommand> Result;
  auto BaseCmds = UeImpl->Base->getCompileCommands(FilePath);
  if (!BaseCmds.empty()) {
    {
      std::lock_guard<std::mutex> Lock(UeImpl->Mu);
      if (UeImpl->Argv0.empty() && !BaseCmds[0].CommandLine.empty())
        UeImpl->Argv0 = BaseCmds[0].CommandLine[0];
    }
    Result = std::move(BaseCmds);
    for (auto &Cmd : Result) {
      UeImpl->adjustCommand(Cmd, FilePath);
      UeImpl->injectGenStubs(Cmd, FilePath);
    }
  } else if (auto Synth = UeImpl->synthesizeCommand(FilePath)) {
    auto Cmd = std::move(*Synth);
    UeImpl->injectGenStubs(Cmd, FilePath);
    Result.push_back(std::move(Cmd));
  }

  {
    std::lock_guard<std::mutex> Lock(UeImpl->Mu);
    UeImpl->Cache[FilePath] = Result;
  }
  return Result;
}

std::vector<tooling::CompileCommand>
UeCompilationDatabase::getAllCompileCommands() const {
  auto All = UeImpl->Base->getAllCompileCommands();
  for (auto &Cmd : All)
    UeImpl->adjustCommand(Cmd, Cmd.Filename);
  return All;
}

std::vector<std::string> UeCompilationDatabase::getAllFiles() const {
  return UeImpl->Base->getAllFiles();
}

} // namespace clangd
} // namespace clang
