//===--- IndexerMain.cpp -----------------------------------------*- C++-*-===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// clangd-indexer is a tool to gather index data (symbols, xrefs) from source.
//
//===----------------------------------------------------------------------===//

#include "CompileCommands.h"
#include "Compiler.h"
#include "index/IndexAction.h"
#include "index/Merge.h"
#include "index/Ref.h"
#include "index/Serialization.h"
#include "index/Symbol.h"
#include "index/SymbolCollector.h"
#include "support/Logger.h"
#include "clang/Tooling/ArgumentsAdjusters.h"
#include "clang/Tooling/Execution.h"
#include "clang/Tooling/Tooling.h"
#include "llvm/Support/CommandLine.h"
#include "llvm/Support/MemoryBuffer.h"
#include "llvm/Support/Path.h"
#include "llvm/Support/Signals.h"
#include "llvm/Support/raw_ostream.h"
#include <algorithm>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

namespace clang {
namespace clangd {
namespace {

static llvm::cl::opt<IndexFileFormat>
    Format("format", llvm::cl::desc("Format of the index to be written"),
           llvm::cl::values(clEnumValN(IndexFileFormat::YAML, "yaml",
                                       "human-readable YAML format"),
                            clEnumValN(IndexFileFormat::RIFF, "binary",
                                       "binary RIFF format")),
           llvm::cl::init(IndexFileFormat::RIFF));

static llvm::cl::list<std::string> QueryDriverGlobs{
    "query-driver",
    llvm::cl::desc(
        "Comma separated list of globs for white-listing gcc-compatible "
        "drivers that are safe to execute. Drivers matching any of these globs "
        "will be used to extract system includes. e.g. "
        "/usr/bin/**/clang-*,/path/to/repo/**/g++-*"),
    llvm::cl::CommaSeparated,
};

// Merge mode: instead of indexing TUs, read every chunk-*.idx file in a
// directory, merge their slabs, and write a single index file. Used by
// checkpointed/chunked builds (e.g. UConnect's resumable engine index).
// NOTE: parsed from raw argv in main() — cl::opt values are not populated
// until the executor parses the command line, which merge mode skips.
/// Merge all chunk-*.idx files under Dir into one index written to OutPath
/// (or stdout when empty). Returns process exit code.
static int mergeChunks(llvm::StringRef Dir, llvm::StringRef OutPath) {
  std::vector<std::string> Files;
  std::error_code EC;
  for (llvm::sys::fs::directory_iterator It(Dir, EC), End;
       !EC && It != End; It.increment(EC)) {
    if (llvm::StringRef(It->path()).ends_with(".idx"))
      Files.push_back(It->path());
  }
  if (EC) {
    llvm::errs() << "merge-chunks: cannot read " << Dir << ": "
                 << EC.message() << "\n";
    return 1;
  }
  if (Files.empty()) {
    llvm::errs() << "merge-chunks: no chunk-*.idx files in " << Dir << "\n";
    return 1;
  }
  std::sort(Files.begin(), Files.end());
  llvm::errs() << "merge-chunks: merging " << Files.size() << " chunk files\n";

  SymbolSlab::Builder Symbols;
  RefSlab::Builder Refs;
  RelationSlab::Builder Relations;

  for (size_t I = 0; I < Files.size(); ++I) {
    auto Buf = llvm::MemoryBuffer::getFile(Files[I]);
    if (!Buf) {
      llvm::errs() << "merge-chunks: cannot read " << Files[I] << ": "
                   << Buf.getError().message() << "\n";
      return 1;
    }
    auto Chunk = readIndexFile(Buf.get()->getBuffer(), SymbolOrigin::Merge);
    if (!Chunk) {
      llvm::errs() << "merge-chunks: bad index " << Files[I] << ": "
                   << llvm::toString(Chunk.takeError()) << "\n";
      return 1;
    }
    if (Chunk->Symbols) {
      for (const auto &Sym : *Chunk->Symbols) {
        if (const auto *Existing = Symbols.find(Sym.ID))
          Symbols.insert(mergeSymbol(*Existing, Sym));
        else
          Symbols.insert(Sym);
      }
    }
    if (Chunk->Refs) {
      for (const auto &Sym : *Chunk->Refs) {
        for (const auto &Ref : Sym.second)
          Refs.insert(Sym.first, Ref);
      }
    }
    if (Chunk->Relations) {
      for (const auto &R : *Chunk->Relations)
        Relations.insert(R);
    }
    if ((I + 1) % 25 == 0 || I + 1 == Files.size())
      llvm::errs() << "merge-chunks: " << (I + 1) << "/" << Files.size()
                   << " chunks\n";
  }

  IndexFileIn Data;
  Data.Symbols = std::move(Symbols).build();
  Data.Refs = std::move(Refs).build();
  Data.Relations = std::move(Relations).build();
  IndexFileOut Out(Data);
  Out.Format = Format;

  if (OutPath.empty()) {
    llvm::outs() << Out;
    return 0;
  }
  std::error_code OutEC;
  llvm::raw_fd_ostream OS(OutPath, OutEC);
  if (OutEC) {
    llvm::errs() << "merge-chunks: cannot write " << OutPath << ": "
                 << OutEC.message() << "\n";
    return 1;
  }
  OS << Out;
  OS.flush();
  if (OS.has_error()) {
    llvm::errs() << "merge-chunks: write failed for " << OutPath << "\n";
    return 1;
  }
  llvm::errs() << "merge-chunks: wrote " << OutPath << "\n";
  return 0;
}

class IndexActionFactory : public tooling::FrontendActionFactory {
public:
  IndexActionFactory(IndexFileIn &Result) : Result(Result) {}

  std::unique_ptr<FrontendAction> create() override {
    SymbolCollector::Options Opts;
    Opts.CountReferences = true;
    Opts.FileFilter = [&](const SourceManager &SM, FileID FID) {
      const auto F = SM.getFileEntryRefForID(FID);
      if (!F)
        return false; // Skip invalid files.
      auto AbsPath = getCanonicalPath(*F, SM.getFileManager());
      if (!AbsPath)
        return false; // Skip files without absolute path.
      std::lock_guard<std::mutex> Lock(FilesMu);
      return Files.insert(*AbsPath).second; // Skip already processed files.
    };
    return createStaticIndexingAction(
        Opts,
        [&](SymbolSlab S) {
          // Merge as we go.
          std::lock_guard<std::mutex> Lock(SymbolsMu);
          for (const auto &Sym : S) {
            if (const auto *Existing = Symbols.find(Sym.ID))
              Symbols.insert(mergeSymbol(*Existing, Sym));
            else
              Symbols.insert(Sym);
          }
        },
        [&](RefSlab S) {
          std::lock_guard<std::mutex> Lock(RefsMu);
          for (const auto &Sym : S) {
            // Deduplication happens during insertion.
            for (const auto &Ref : Sym.second)
              Refs.insert(Sym.first, Ref);
          }
        },
        [&](RelationSlab S) {
          std::lock_guard<std::mutex> Lock(RelsMu);
          for (const auto &R : S) {
            Relations.insert(R);
          }
        },
        /*IncludeGraphCallback=*/nullptr);
  }

  bool runInvocation(std::shared_ptr<CompilerInvocation> Invocation,
                     FileManager *Files,
                     std::shared_ptr<PCHContainerOperations> PCHContainerOps,
                     DiagnosticConsumer *DiagConsumer) override {
    disableUnsupportedOptions(*Invocation);
    return tooling::FrontendActionFactory::runInvocation(
        std::move(Invocation), Files, std::move(PCHContainerOps), DiagConsumer);
  }

  // Awkward: we write the result in the destructor, because the executor
  // takes ownership so it's the easiest way to get our data back out.
  ~IndexActionFactory() {
    Result.Symbols = std::move(Symbols).build();
    Result.Refs = std::move(Refs).build();
    Result.Relations = std::move(Relations).build();
  }

private:
  IndexFileIn &Result;
  std::mutex FilesMu;
  llvm::StringSet<> Files;
  std::mutex SymbolsMu;
  SymbolSlab::Builder Symbols;
  std::mutex RefsMu;
  RefSlab::Builder Refs;
  std::mutex RelsMu;
  RelationSlab::Builder Relations;
};

} // namespace
} // namespace clangd
} // namespace clang

int main(int argc, const char **argv) {
  llvm::sys::PrintStackTraceOnErrorSignal(argv[0]);

  const char *Overview = R"(
  Creates an index of symbol information etc in a whole project.

  Example usage for a project using CMake compile commands:

  $ clangd-indexer --executor=all-TUs compile_commands.json > clangd.dex

  Example usage for file sequence index without flags:

  $ clangd-indexer File1.cpp File2.cpp ... FileN.cpp > clangd.dex

  Note: only symbols from header files will be indexed.
  )";

  // Merge mode needs no executor — scan raw argv for --merge-chunks/--output.
  std::string MergeDir, MergeOut;
  for (int I = 1; I < argc; ++I) {
    llvm::StringRef A(argv[I]);
    auto TakeValue = [&](llvm::StringRef Name, std::string &Dest) {
      if (A == Name) {
        if (I + 1 < argc) Dest = argv[++I];
      } else if (A.starts_with(Name) && A[Name.size()] == '=') {
        Dest = A.drop_front(Name.size() + 1).str();
      }
    };
    TakeValue("--merge-chunks", MergeDir);
    TakeValue("--output", MergeOut);
  }
  if (!MergeDir.empty())
    return clang::clangd::mergeChunks(MergeDir, MergeOut);

  auto Executor = clang::tooling::createExecutorFromCommandLineArgs(
      argc, argv, llvm::cl::getGeneralCategory(), Overview);

  if (!Executor) {
    llvm::errs() << llvm::toString(Executor.takeError()) << "\n";
    return 1;
  }

  // Collect symbols found in each translation unit, merging as we go.
  clang::clangd::IndexFileIn Data;
  auto Mangler = std::make_shared<clang::clangd::CommandMangler>(
      clang::clangd::CommandMangler::detect());
  Mangler->SystemIncludeExtractor = clang::clangd::getSystemIncludeExtractor(
      static_cast<llvm::ArrayRef<std::string>>(
          clang::clangd::QueryDriverGlobs));
  auto Err = Executor->get()->execute(
      std::make_unique<clang::clangd::IndexActionFactory>(Data),
      clang::tooling::ArgumentsAdjuster(
          [Mangler = std::move(Mangler)](const std::vector<std::string> &Args,
                                         llvm::StringRef File) {
            clang::tooling::CompileCommand Cmd;
            Cmd.CommandLine = Args;
            Mangler->operator()(Cmd, File);
            return Cmd.CommandLine;
          }));
  if (Err) {
    clang::clangd::elog("{0}", std::move(Err));
  }

  // Emit collected data.
  clang::clangd::IndexFileOut Out(Data);
  Out.Format = clang::clangd::Format;
  llvm::outs() << Out;
  return 0;
}
