//===----------------- ModulesBuilder.cpp ------------------------*- C++-*-===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "ModulesBuilder.h"
#include "Compiler.h"
#include "support/Logger.h"
#include "clang/Frontend/FrontendAction.h"
#include "clang/Frontend/FrontendActions.h"
#include "clang/Serialization/ASTReader.h"
#include "clang/Serialization/ModuleCache.h"
#include "llvm/ADT/ScopeExit.h"
#include "llvm/Support/Path.h"
#include <queue>

namespace clang {
namespace clangd {

namespace {

// Create a path to store module files. Generally it should be:
//
//   {TEMP_DIRS}/clangd/module_files/{hashed-file-name}-%%-%%-%%-%%-%%-%%/.
//
// {TEMP_DIRS} is the temporary directory for the system, e.g., "/var/tmp"
// or "C:/TEMP".
//
// '%%' means random value to make the generated path unique.
//
// \param MainFile is used to get the root of the project from global
// compilation database.
//
// TODO: Move these module fils out of the temporary directory if the module
// files are persistent.
llvm::SmallString<256> getUniqueModuleFilesPath(PathRef MainFile) {
  llvm::SmallString<128> HashedPrefix = llvm::sys::path::filename(MainFile);
  // There might be multiple files with the same name in a project. So appending
  // the hash value of the full path to make sure they won't conflict.
  HashedPrefix += std::to_string(llvm::hash_value(MainFile));

  llvm::SmallString<256> ResultPattern;

  llvm::sys::path::system_temp_directory(/*erasedOnReboot=*/true,
                                         ResultPattern);

  llvm::sys::path::append(ResultPattern, "clangd");
  llvm::sys::path::append(ResultPattern, "module_files");

  llvm::sys::path::append(ResultPattern, HashedPrefix);

  ResultPattern.append("-%%-%%-%%-%%-%%-%%");

  llvm::SmallString<256> Result;
  llvm::sys::fs::createUniquePath(ResultPattern, Result,
                                  /*MakeAbsolute=*/false);

  llvm::sys::fs::create_directories(Result);
  return Result;
}

// Get a unique module file path under \param ModuleFilesPrefix.
std::string getModuleFilePath(llvm::StringRef ModuleName,
                              PathRef ModuleFilesPrefix) {
  llvm::SmallString<256> ModuleFilePath(ModuleFilesPrefix);
  auto [PrimaryModuleName, PartitionName] = ModuleName.split(':');
  llvm::sys::path::append(ModuleFilePath, PrimaryModuleName);
  if (!PartitionName.empty()) {
    ModuleFilePath.append("-");
    ModuleFilePath.append(PartitionName);
  }

  ModuleFilePath.append(".pcm");
  return std::string(ModuleFilePath);
}

// FailedPrerequisiteModules - stands for the PrerequisiteModules which has
// errors happened during the building process.
class FailedPrerequisiteModules : public PrerequisiteModules {
public:
  ~FailedPrerequisiteModules() override = default;

  // We shouldn't adjust the compilation commands based on
  // FailedPrerequisiteModules.
  void adjustHeaderSearchOptions(HeaderSearchOptions &Options) const override {
  }

  // FailedPrerequisiteModules can never be reused.
  bool
  canReuse(const CompilerInvocation &CI,
           llvm::IntrusiveRefCntPtr<llvm::vfs::FileSystem>) const override {
    return false;
  }
};

struct ModuleFile {
  ModuleFile(StringRef ModuleName, PathRef ModuleFilePath,
             bool RemoveOnDestruction = true)
      : ModuleName(ModuleName.str()), ModuleFilePath(ModuleFilePath.str()),
        RemoveOnDestruction(RemoveOnDestruction) {}

  ModuleFile() = delete;

  ModuleFile(const ModuleFile &) = delete;
  ModuleFile operator=(const ModuleFile &) = delete;

  // The move constructor is needed for llvm::SmallVector.
  ModuleFile(ModuleFile &&Other)
      : ModuleName(std::move(Other.ModuleName)),
        ModuleFilePath(std::move(Other.ModuleFilePath)),
        RemoveOnDestruction(Other.RemoveOnDestruction) {
    Other.ModuleName.clear();
    Other.ModuleFilePath.clear();
    Other.RemoveOnDestruction = false;
  }

  ModuleFile &operator=(ModuleFile &&Other) {
    if (this == &Other)
      return *this;

    this->~ModuleFile();
    new (this) ModuleFile(std::move(Other));
    return *this;
  }

  ~ModuleFile() {
    if (RemoveOnDestruction && !ModuleFilePath.empty())
      llvm::sys::fs::remove(ModuleFilePath);
  }

  StringRef getModuleName() const { return ModuleName; }

  StringRef getModuleFilePath() const { return ModuleFilePath; }

private:
  std::string ModuleName;
  std::string ModuleFilePath;
  // Prebuilt module files belong to the build system, not clangd.
  bool RemoveOnDestruction;
};

// ReusablePrerequisiteModules - stands for PrerequisiteModules for which all
// the required modules are available. Files built by clangd are owned by the
// builder; prebuilt files remain owned by the build system.
class ReusablePrerequisiteModules : public PrerequisiteModules {
public:
  ReusablePrerequisiteModules() = default;

  ReusablePrerequisiteModules(const ReusablePrerequisiteModules &Other) =
      default;
  ReusablePrerequisiteModules &
  operator=(const ReusablePrerequisiteModules &) = default;
  ReusablePrerequisiteModules(ReusablePrerequisiteModules &&) = delete;
  ReusablePrerequisiteModules
  operator=(ReusablePrerequisiteModules &&) = delete;

  ~ReusablePrerequisiteModules() override = default;

  void adjustHeaderSearchOptions(HeaderSearchOptions &Options) const override {
    // Appending all built module files.
    for (const auto &RequiredModule : RequiredModules)
      Options.PrebuiltModuleFiles.insert_or_assign(
          RequiredModule->getModuleName().str(),
          RequiredModule->getModuleFilePath().str());
  }

  bool canReuse(const CompilerInvocation &CI,
                llvm::IntrusiveRefCntPtr<llvm::vfs::FileSystem>) const override;

  bool isModuleUnitBuilt(llvm::StringRef ModuleName) const {
    return BuiltModuleNames.contains(ModuleName);
  }

  void addModuleFile(std::shared_ptr<const ModuleFile> ModuleFile) {
    BuiltModuleNames.insert(ModuleFile->getModuleName());
    RequiredModules.emplace_back(std::move(ModuleFile));
  }

private:
  llvm::SmallVector<std::shared_ptr<const ModuleFile>, 8> RequiredModules;
  // A helper class to speedup the query if a module is built.
  llvm::StringSet<> BuiltModuleNames;
};

bool IsModuleFileUpToDate(PathRef ModuleFilePath,
                          const PrerequisiteModules &RequisiteModules,
                          llvm::IntrusiveRefCntPtr<llvm::vfs::FileSystem> VFS) {
  HeaderSearchOptions HSOpts;
  RequisiteModules.adjustHeaderSearchOptions(HSOpts);
  HSOpts.ForceCheckCXX20ModulesInputFiles = true;
  HSOpts.ValidateASTInputFilesContent = true;

  clang::clangd::IgnoreDiagnostics IgnoreDiags;
  DiagnosticOptions DiagOpts;
  IntrusiveRefCntPtr<DiagnosticsEngine> Diags =
      CompilerInstance::createDiagnostics(*VFS, DiagOpts, &IgnoreDiags,
                                          /*ShouldOwnClient=*/false);

  LangOptions LangOpts;
  LangOpts.SkipODRCheckInGMF = true;

  FileManager FileMgr(FileSystemOptions(), VFS);

  SourceManager SourceMgr(*Diags, FileMgr);

  HeaderSearch HeaderInfo(HSOpts, SourceMgr, *Diags, LangOpts,
                          /*Target=*/nullptr);

  PreprocessorOptions PPOpts;
  TrivialModuleLoader ModuleLoader;
  Preprocessor PP(PPOpts, *Diags, LangOpts, SourceMgr, HeaderInfo,
                  ModuleLoader);

  IntrusiveRefCntPtr<ModuleCache> ModCache = createCrossProcessModuleCache();
  PCHContainerOperations PCHOperations;
  CodeGenOptions CodeGenOpts;
  ASTReader Reader(
      PP, *ModCache, /*ASTContext=*/nullptr, PCHOperations.getRawReader(),
      CodeGenOpts, {},
      /*isysroot=*/"",
      /*DisableValidationKind=*/DisableValidationForModuleKind::None,
      /*AllowASTWithCompilerErrors=*/false,
      /*AllowConfigurationMismatch=*/false,
      /*ValidateSystemInputs=*/false,
      /*ForceValidateUserInputs=*/true,
      /*ValidateASTInputFilesContent=*/true);

  // We don't need any listener here. By default it will use a validator
  // listener.
  Reader.setListener(nullptr);

  // Treat stale input files as an expected validation result. This lets the
  // caller reject the BMI without conflating staleness with a malformed file.
  auto ReadResult =
      Reader.ReadAST(ModuleFileName::makeExplicit(ModuleFilePath),
                     serialization::MK_MainFile, SourceLocation(),
                     ASTReader::ARR_OutOfDate);
  if (ReadResult != ASTReader::Success) {
    if (ReadResult == ASTReader::OutOfDate)
      log("Prebuilt BMI validation found stale input files for {0}",
          ModuleFilePath);
    else
      log("Prebuilt BMI validation failed for {0}: ASTReader::ReadAST returned "
          "status {1}",
          ModuleFilePath, static_cast<unsigned>(ReadResult));
    return false;
  }

  bool UpToDate = true;
  Reader.getModuleManager().visit([&](serialization::ModuleFile &MF) -> bool {
    Reader.visitInputFiles(
        MF, /*IncludeSystem=*/false, /*Complain=*/false,
        [&](const serialization::InputFile &IF, bool isSystem) {
          if (!IF.getFile()) {
            log("Prebuilt BMI {0} references an input file that cannot be "
                "resolved by clangd's VFS",
                ModuleFilePath);
            UpToDate = false;
          } else if (IF.isOutOfDate()) {
            log("Prebuilt BMI {0} is stale because input file {1} changed",
                ModuleFilePath, IF.getFile()->getName());
            UpToDate = false;
          }
        });
    return !UpToDate;
  });
  if (UpToDate)
    log("Prebuilt BMI validation succeeded for {0}", ModuleFilePath);
  return UpToDate;
}

bool IsModuleFilesUpToDate(
    llvm::SmallVector<PathRef> ModuleFilePaths,
    const PrerequisiteModules &RequisiteModules,
    llvm::IntrusiveRefCntPtr<llvm::vfs::FileSystem> VFS) {
  return llvm::all_of(
      ModuleFilePaths, [&RequisiteModules, VFS](auto ModuleFilePath) {
        return IsModuleFileUpToDate(ModuleFilePath, RequisiteModules, VFS);
      });
}

/// Build a module file for module with `ModuleName`. The information of built
/// module file are stored in \param BuiltModuleFiles.
llvm::Expected<ModuleFile>
buildModuleFile(llvm::StringRef ModuleName, PathRef ModuleUnitFileName,
                tooling::CompileCommand Cmd, const ThreadsafeFS &TFS,
                const ReusablePrerequisiteModules &BuiltModuleFiles) {

  llvm::SmallString<256> ModuleFilesPrefix =
      getUniqueModuleFilesPath(ModuleUnitFileName);

  Cmd.Output = getModuleFilePath(ModuleName, ModuleFilesPrefix);

  ParseInputs Inputs;
  Inputs.TFS = &TFS;
  Inputs.CompileCommand = std::move(Cmd);

  IgnoreDiagnostics IgnoreDiags;
  auto CI = buildCompilerInvocation(Inputs, IgnoreDiags);
  if (!CI)
    return llvm::createStringError("Failed to build compiler invocation");

  auto FS = Inputs.TFS->view(Inputs.CompileCommand.Directory);
  auto Buf = FS->getBufferForFile(Inputs.CompileCommand.Filename);
  if (!Buf)
    return llvm::createStringError("Failed to create buffer");

  // In clang's driver, we will suppress the check for ODR violation in GMF.
  // See the implementation of RenderModulesOptions in Clang.cpp.
  CI->getLangOpts().SkipODRCheckInGMF = true;

  // Hash the contents of input files and store the hash value to the BMI files.
  // So that we can check if the files are still valid when we want to reuse the
  // BMI files.
  CI->getHeaderSearchOpts().ValidateASTInputFilesContent = true;

  BuiltModuleFiles.adjustHeaderSearchOptions(CI->getHeaderSearchOpts());

  CI->getFrontendOpts().OutputFile = Inputs.CompileCommand.Output;
  auto Clang =
      prepareCompilerInstance(std::move(CI), /*Preamble=*/nullptr,
                              std::move(*Buf), std::move(FS), IgnoreDiags);
  if (!Clang)
    return llvm::createStringError("Failed to prepare compiler instance");

  GenerateReducedModuleInterfaceAction Action;
  Clang->ExecuteAction(Action);

  if (Clang->getDiagnostics().hasErrorOccurred())
    return llvm::createStringError("Compilation failed");

  return ModuleFile{ModuleName, Inputs.CompileCommand.Output};
}

bool ReusablePrerequisiteModules::canReuse(
    const CompilerInvocation &CI,
    llvm::IntrusiveRefCntPtr<llvm::vfs::FileSystem> VFS) const {
  if (RequiredModules.empty())
    return true;

  llvm::SmallVector<llvm::StringRef> BMIPaths;
  for (auto &MF : RequiredModules)
    BMIPaths.push_back(MF->getModuleFilePath());
  return IsModuleFilesUpToDate(BMIPaths, *this, VFS);
}

class ModuleFileCache {
public:
  ModuleFileCache(const GlobalCompilationDatabase &CDB) : CDB(CDB) {}
  const GlobalCompilationDatabase &getCDB() const { return CDB; }

  std::shared_ptr<const ModuleFile> getModule(StringRef ModuleName);

  void add(StringRef ModuleName, std::shared_ptr<const ModuleFile> ModuleFile) {
    std::lock_guard<std::mutex> Lock(ModuleFilesMutex);

    ModuleFiles[ModuleName] = ModuleFile;
  }

  void remove(StringRef ModuleName);

private:
  const GlobalCompilationDatabase &CDB;

  llvm::StringMap<std::weak_ptr<const ModuleFile>> ModuleFiles;
  // Mutex to guard accesses to ModuleFiles.
  std::mutex ModuleFilesMutex;
};

std::shared_ptr<const ModuleFile>
ModuleFileCache::getModule(StringRef ModuleName) {
  std::lock_guard<std::mutex> Lock(ModuleFilesMutex);

  auto Iter = ModuleFiles.find(ModuleName);
  if (Iter == ModuleFiles.end())
    return nullptr;

  if (auto Res = Iter->second.lock())
    return Res;

  ModuleFiles.erase(Iter);
  return nullptr;
}

void ModuleFileCache::remove(StringRef ModuleName) {
  std::lock_guard<std::mutex> Lock(ModuleFilesMutex);

  ModuleFiles.erase(ModuleName);
}

class ModuleNameToSourceCache {
public:
  std::string getSourceForModuleName(llvm::StringRef ModuleName) {
    std::lock_guard<std::mutex> Lock(CacheMutex);
    auto Iter = ModuleNameToSourceCache.find(ModuleName);
    if (Iter != ModuleNameToSourceCache.end())
      return Iter->second;
    return "";
  }

  void addEntry(llvm::StringRef ModuleName, PathRef Source) {
    std::lock_guard<std::mutex> Lock(CacheMutex);
    ModuleNameToSourceCache[ModuleName] = Source.str();
  }

  void eraseEntry(llvm::StringRef ModuleName) {
    std::lock_guard<std::mutex> Lock(CacheMutex);
    ModuleNameToSourceCache.erase(ModuleName);
  }

private:
  std::mutex CacheMutex;
  llvm::StringMap<std::string> ModuleNameToSourceCache;
};

class CachingProjectModules : public ProjectModules {
public:
  CachingProjectModules(std::unique_ptr<ProjectModules> MDB,
                        ModuleNameToSourceCache &Cache)
      : MDB(std::move(MDB)), Cache(Cache) {
    assert(this->MDB && "CachingProjectModules should only be created with a "
                        "valid underlying ProjectModules");
  }

  std::vector<std::string> getRequiredModules(PathRef File) override {
    return MDB->getRequiredModules(File);
  }

  std::string getModuleNameForSource(PathRef File) override {
    return MDB->getModuleNameForSource(File);
  }

  std::string getSourceForModuleName(llvm::StringRef ModuleName,
                                     PathRef RequiredSrcFile) override {
    std::string CachedResult = Cache.getSourceForModuleName(ModuleName);

    // Verify Cached Result by seeing if the source declaring the same module
    // as we query.
    if (!CachedResult.empty()) {
      std::string ModuleNameOfCachedSource =
          MDB->getModuleNameForSource(CachedResult);
      if (ModuleNameOfCachedSource == ModuleName)
        return CachedResult;

      // Cached Result is invalid. Clear it.
      Cache.eraseEntry(ModuleName);
    }

    auto Result = MDB->getSourceForModuleName(ModuleName, RequiredSrcFile);
    Cache.addEntry(ModuleName, Result);

    return Result;
  }

  std::optional<tooling::CompileCommand>
  getCompileCommand(PathRef File) const override {
    return MDB->getCompileCommand(File);
  }

private:
  std::unique_ptr<ProjectModules> MDB;
  ModuleNameToSourceCache &Cache;
};

/// Collect the directly and indirectly required module names for \param
/// ModuleName in topological order. The \param ModuleName is guaranteed to
/// be the last element in \param ModuleNames.
llvm::SmallVector<std::string> getAllRequiredModules(PathRef RequiredSource,
                                                     CachingProjectModules &MDB,
                                                     StringRef ModuleName) {
  llvm::SmallVector<std::string> ModuleNames;
  llvm::StringSet<> ModuleNamesSet;

  auto VisitDeps = [&](StringRef ModuleName, auto Visitor) -> void {
    ModuleNamesSet.insert(ModuleName);

    std::string ModuleSource =
        MDB.getSourceForModuleName(ModuleName, RequiredSource);
    // Third-party modules may have no source file in the project. Their BMI
    // can still be supplied by the consuming compile command.
    if (!ModuleSource.empty())
      for (StringRef RequiredModuleName :
           MDB.getRequiredModules(ModuleSource))
        if (ModuleNamesSet.insert(RequiredModuleName).second)
          Visitor(RequiredModuleName, Visitor);

    ModuleNames.push_back(ModuleName.str());
  };
  VisitDeps(ModuleName, VisitDeps);

  return ModuleNames;
}

} // namespace

class ModulesBuilder::ModulesBuilderImpl {
public:
  ModulesBuilderImpl(const GlobalCompilationDatabase &CDB) : Cache(CDB) {}

  ModuleNameToSourceCache &getProjectModulesCache() {
    return ProjectModulesCache;
  }
  const GlobalCompilationDatabase &getCDB() const { return Cache.getCDB(); }

  /// Prefer the consuming project's exact compile command for module units
  /// outside the directory covered by the global compilation database.
  std::optional<tooling::CompileCommand>
  getModuleUnitCompileCommand(PathRef File,
                              const CachingProjectModules &MDB) const {
    if (auto Cmd = MDB.getCompileCommand(File)) {
      log("ModulesBuilder obtained compile command for module unit {0} from "
          "ProjectModules: directory={1}, filename={2}",
          File, Cmd->Directory, Cmd->Filename);
      return Cmd;
    }
    auto Cmd = getCDB().getCompileCommand(File);
    if (Cmd)
      log("ModulesBuilder obtained compile command for module unit {0} from "
          "GlobalCompilationDatabase fallback: directory={1}, filename={2}",
          File, Cmd->Directory, Cmd->Filename);
    else
      log("ModulesBuilder could not obtain a compile command for module unit "
          "{0} from ProjectModules or GlobalCompilationDatabase",
          File);
    return Cmd;
  }

  /// Try to reuse the BMI for one module from a consumer or producer command.
  bool getPrebuiltModuleFile(StringRef ModuleName, PathRef CommandFile,
                             const ThreadsafeFS &TFS,
                             const CachingProjectModules &MDB,
                             ReusablePrerequisiteModules &BuiltModuleFiles);

  llvm::Error
  getOrBuildModuleFile(PathRef RequiredSource, StringRef ModuleName,
                       const ThreadsafeFS &TFS, CachingProjectModules &MDB,
                       ReusablePrerequisiteModules &BuiltModuleFiles);

private:
  ModuleFileCache Cache;
  ModuleNameToSourceCache ProjectModulesCache;
};

bool ModulesBuilder::ModulesBuilderImpl::getPrebuiltModuleFile(
    StringRef ModuleName, PathRef CommandFile, const ThreadsafeFS &TFS,
    const CachingProjectModules &MDB,
    ReusablePrerequisiteModules &BuiltModuleFiles) {
  log("Trying to locate prebuilt BMI for module {0} using compile command "
      "associated with {1}",
      ModuleName, CommandFile);
  auto Cmd = getModuleUnitCompileCommand(CommandFile, MDB);
  if (!Cmd) {
    log("Cannot recover prebuilt BMI mapping for module {0} from {1}: "
        "no compile command is available",
        ModuleName, CommandFile);
    return false;
  }

  ParseInputs Inputs;
  Inputs.TFS = &TFS;
  Inputs.CompileCommand = std::move(*Cmd);
  log("Prebuilt BMI lookup command for module {0}: directory={1}, "
      "filename={2}, output={3}",
      ModuleName, Inputs.CompileCommand.Directory,
      Inputs.CompileCommand.Filename, Inputs.CompileCommand.Output);
  unsigned ModuleArgCount = 0;
  for (size_t I = 0; I < Inputs.CompileCommand.CommandLine.size(); ++I) {
    llvm::StringRef Arg = Inputs.CompileCommand.CommandLine[I];
    if (Arg.starts_with("-fmodule-file") || Arg.starts_with("@")) {
      log("Prebuilt BMI lookup argv[{0}] for {1}: {2}", I, CommandFile, Arg);
      ++ModuleArgCount;
    }
  }
  if (!ModuleArgCount)
    log("Prebuilt BMI lookup command for {0} contains no -fmodule-file or "
        "response-file arguments after command mangling",
        CommandFile);

  IgnoreDiagnostics IgnoreDiags;
  auto CI = buildCompilerInvocation(Inputs, IgnoreDiags);
  if (!CI) {
    log("Cannot recover prebuilt BMI mapping for module {0} from {1}: "
        "the compile command could not be converted to a compiler invocation",
        ModuleName, CommandFile);
    return false;
  }

  const auto &PrebuiltModuleFiles =
      CI->getHeaderSearchOpts().PrebuiltModuleFiles;
  log("CompilerInvocation parsed {0} prebuilt BMI mapping(s) from command "
      "for {1}",
      PrebuiltModuleFiles.size(), CommandFile);
  for (const auto &[MappedModuleName, MappedModuleFile] : PrebuiltModuleFiles)
    log("Parsed prebuilt BMI mapping for {0}: {1}", MappedModuleName,
        MappedModuleFile);

  auto It = PrebuiltModuleFiles.find(ModuleName);
  if (It == PrebuiltModuleFiles.end()) {
    log("No exact -fmodule-file mapping for required module {0} in command "
        "for {1}; parsed mapping count is {2}",
        ModuleName, CommandFile, PrebuiltModuleFiles.size());
    return false;
  }

  // Relative -fmodule-file= paths are relative to the command's working
  // directory, not clangd's current working directory.
  llvm::SmallString<256> AbsoluteModuleFilePath;
  if (llvm::sys::path::is_relative(It->second)) {
    AbsoluteModuleFilePath = Inputs.CompileCommand.Directory;
    llvm::sys::path::append(AbsoluteModuleFilePath, It->second);
  } else {
    AbsoluteModuleFilePath = It->second;
  }

  // The caller visits modules in dependency order, so already accepted or
  // rebuilt prerequisites are available while validating this BMI.
  log("Resolved prebuilt BMI path for module {0}: {1}", ModuleName,
      AbsoluteModuleFilePath);
  if (!llvm::sys::fs::exists(AbsoluteModuleFilePath)) {
    log("Cannot reuse -fmodule-file mapping for module {0} from {1}: "
        "BMI does not exist at {2}",
        ModuleName, CommandFile, AbsoluteModuleFilePath);
    return false;
  }

  log("Checking whether prebuilt BMI for module {0} is up to date: {1}",
      ModuleName, AbsoluteModuleFilePath);
  if (!IsModuleFileUpToDate(AbsoluteModuleFilePath, BuiltModuleFiles,
                            TFS.view(std::nullopt))) {
    log("Cannot reuse -fmodule-file mapping for module {0} from {1}: "
        "BMI at {2} is unreadable, stale, or has unavailable prerequisites",
        ModuleName, CommandFile, AbsoluteModuleFilePath);
    return false;
  }

  log("Reusing prebuilt module file {0} of module {1} from command for {2}",
      AbsoluteModuleFilePath, ModuleName, CommandFile);
  BuiltModuleFiles.addModuleFile(std::make_shared<const ModuleFile>(
      ModuleName, AbsoluteModuleFilePath,
      /*RemoveOnDestruction=*/false));
  return true;
}

llvm::Error ModulesBuilder::ModulesBuilderImpl::getOrBuildModuleFile(
    PathRef RequiredSource, StringRef ModuleName, const ThreadsafeFS &TFS,
    CachingProjectModules &MDB, ReusablePrerequisiteModules &BuiltModuleFiles) {
  if (BuiltModuleFiles.isModuleUnitBuilt(ModuleName))
    return llvm::Error::success();

  // Get required modules in topological order. This also lets us validate
  // each prebuilt BMI after its prerequisites have been made available.
  auto ReqModuleNames = getAllRequiredModules(RequiredSource, MDB, ModuleName);
  for (llvm::StringRef ReqModuleName : ReqModuleNames) {
    if (BuiltModuleFiles.isModuleUnitBuilt(ReqModuleName))
      continue;

    if (auto Cached = Cache.getModule(ReqModuleName)) {
      if (IsModuleFileUpToDate(Cached->getModuleFilePath(), BuiltModuleFiles,
                               TFS.view(std::nullopt))) {
        log("Reusing module {0} from {1}", ReqModuleName,
            Cached->getModuleFilePath());
        BuiltModuleFiles.addModuleFile(std::move(Cached));
        continue;
      }
      Cache.remove(ReqModuleName);
    }

    std::string ReqFileName =
        MDB.getSourceForModuleName(ReqModuleName, RequiredSource);

    // The consuming command (e.g. CMake's .modmap response file) carries the
    // authoritative module-name -> BMI mappings for this translation unit.
    // Try it first, then the producer command for build systems that only put
    // dependency mappings on module-unit commands.
    if (getPrebuiltModuleFile(ReqModuleName, RequiredSource, TFS, MDB,
                              BuiltModuleFiles))
      continue;
    if (!ReqFileName.empty() &&
        getPrebuiltModuleFile(ReqModuleName, ReqFileName, TFS, MDB,
                              BuiltModuleFiles))
      continue;

    if (!ReqFileName.empty())
      log("No usable prebuilt BMI mapping found for module {0}; "
          "clangd will supplement it by building the module from {1}",
          ReqModuleName, ReqFileName);

    // A third-party module may have no source file visible to clangd. It is
    // still usable when the consuming compile command supplied a valid BMI.
    if (ReqFileName.empty())
      return llvm::createStringError(
          llvm::formatv("Don't get the module unit or a valid prebuilt BMI for "
                        "module {0}", ReqModuleName));

    auto Cmd = getModuleUnitCompileCommand(ReqFileName, MDB);
    if (!Cmd)
      return llvm::createStringError(
          llvm::formatv("No compile command for {0}", ReqFileName));
    llvm::Expected<ModuleFile> MF =
        buildModuleFile(ReqModuleName, ReqFileName, std::move(*Cmd), TFS,
                        BuiltModuleFiles);
    if (llvm::Error Err = MF.takeError())
      return Err;

    log("Built module {0} to {1}", ReqModuleName, MF->getModuleFilePath());
    auto BuiltModuleFile = std::make_shared<const ModuleFile>(std::move(*MF));
    Cache.add(ReqModuleName, BuiltModuleFile);
    BuiltModuleFiles.addModuleFile(std::move(BuiltModuleFile));
  }

  return llvm::Error::success();
}

std::unique_ptr<PrerequisiteModules>
ModulesBuilder::buildPrerequisiteModulesFor(PathRef File,
                                            const ThreadsafeFS &TFS) {
  std::unique_ptr<ProjectModules> MDB = Impl->getCDB().getProjectModules(File);
  if (!MDB) {
    elog("Failed to get Project Modules information for {0}", File);
    return std::make_unique<FailedPrerequisiteModules>();
  }
  CachingProjectModules CachedMDB(std::move(MDB),
                                  Impl->getProjectModulesCache());

  std::vector<std::string> RequiredModuleNames =
      CachedMDB.getRequiredModules(File);
  if (RequiredModuleNames.empty())
    return std::make_unique<ReusablePrerequisiteModules>();

  auto RequiredModules = std::make_unique<ReusablePrerequisiteModules>();
  for (llvm::StringRef RequiredModuleName : RequiredModuleNames) {
    // Return early if there is any error.
    if (llvm::Error Err = Impl->getOrBuildModuleFile(
            File, RequiredModuleName, TFS, CachedMDB, *RequiredModules.get())) {
      elog("Failed to build module {0}; due to {1}", RequiredModuleName,
           toString(std::move(Err)));
      return std::make_unique<FailedPrerequisiteModules>();
    }
  }

  return std::move(RequiredModules);
}

ModulesBuilder::ModulesBuilder(const GlobalCompilationDatabase &CDB) {
  Impl = std::make_unique<ModulesBuilderImpl>(CDB);
}

ModulesBuilder::~ModulesBuilder() {}

} // namespace clangd
} // namespace clang
