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
#include "llvm/ADT/StringMap.h"
#include "llvm/ADT/StringRef.h"
#include "llvm/ADT/SmallString.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/Support/CommandLine.h"
#include "llvm/Support/MemoryBuffer.h"
#include "llvm/Support/Path.h"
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
    // UBT compiles against a .gch PCH clangd cannot consume. The PCH's
    // source header holds the same declarations — force-include it as a
    // normal -include so the preamble sees an identical environment.
    if (A == "-include-pch") {
      ++I;
      if (I >= Raw.size())
        break;
      std::string Pch = absolutize(Raw[I], EngineSourceDir);
      if (Pch.size() > 4 && Pch.substr(Pch.size() - 4) == ".gch") {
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
            AddPair(A, Cmd.CommandLine[++I]);
            continue;
          }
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

  /// Synthesize a command for a TU absent from the CDB (engine sources)
  /// when a same-named .o.rsp exists under an engine Intermediate tree.
  std::optional<tooling::CompileCommand>
  synthesizeCommand(StringRef File) const {
    if (!isSourceFileName(llvm::sys::path::filename(File)))
      return std::nullopt;
    std::string EngineRoot = findEngineRoot(File);
    if (EngineRoot.empty())
      return std::nullopt;
    std::string RspPath = findRspForFile(File);
    if (RspPath.empty())
      return std::nullopt;
    std::string EngineSrc = engineSourceDir(EngineRoot);
    std::vector<std::string> Raw = loadRspArgs(RspPath);
    if (Raw.empty())
      return std::nullopt;
    std::vector<std::string> Clean = cleanRspArgs(Raw, EngineSrc);

    tooling::CompileCommand Cmd;
    Cmd.Directory = EngineSrc;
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
    for (auto &Cmd : Result)
      UeImpl->adjustCommand(Cmd, FilePath);
  } else if (auto Synth = UeImpl->synthesizeCommand(FilePath)) {
    Result.push_back(std::move(*Synth));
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
