/*
** Copyright 2012-2022 Joris Dauphin
*/
/*
**  This file is part of CCCCC.
**
**  CCCCC is free software: you can redistribute it and/or modify
**  it under the terms of the GNU General Public License as published by
**  the Free Software Foundation, either version 3 of the License, or
**  (at your option) any later version.
**
**  CCCCC is distributed in the hope that it will be useful,
**  but WITHOUT ANY WARRANTY; without even the implied warranty of
**  MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
**  GNU General Public License for more details.
**
**  You should have received a copy of the GNU General Public License
**  along with CCCCC. If not, see <http://www.gnu.org/licenses/>.
*/

#include "allstat.h"

#include "filestat.h"
#include "globaldata.h"
#include "parameters.h"
#include "use_clang/filestattool.h"
#include "use_clang/utils.h"

#include <clang-c/CXCompilationDatabase.h>
#include <clang-c/Index.h>

#include <algorithm>
#include <cassert>
#include <atomic>
#include <cstring>
#include <iostream>
#include <mutex>
#include <thread>
#include <tuple>
#include <vector>

namespace ccccc
{

namespace
{

template <class Fn>
void ParallelFor(std::size_t count, Fn&& fn)
{
	if (count == 0) {
		return;
	}

	const unsigned int hardwareConcurrency = std::thread::hardware_concurrency();
	const std::size_t workerThreadCount =
		std::min<std::size_t>(count, hardwareConcurrency ? hardwareConcurrency : 1);

	std::atomic_size_t next{0};
	std::vector<std::thread> pool;
	pool.reserve(workerThreadCount);

	for (std::size_t threadIndex = 0; threadIndex < workerThreadCount; ++threadIndex) {
		pool.emplace_back([&]() {
			for (;;) {
				const std::size_t itemIndex = next.fetch_add(1, std::memory_order_relaxed);
				if (itemIndex >= count) {
					break;
				}
				fn(itemIndex);
			}
		});
	}

	for (auto& th : pool) {
		th.join();
	}
}

bool IsDependencyOrOutputArg(const std::string& arg)
{
	// These flags are irrelevant for parsing and often reference output paths.
	return arg == "-o" || arg == "-c" || arg == "-MF" || arg == "-MT" || arg == "-MQ";
}

bool TakesNextPathValue(const std::string& arg)
{
	return arg == "-I" || arg == "-isystem" || arg == "-iquote" || arg == "-F" || arg == "-iframework"
	    || arg == "-include" || arg == "-imacros" || arg == "-include-pch" || arg == "-isysroot";
}

std::string AbsolutizeIfRelative(const std::filesystem::path& baseDir, const std::string& pathLike)
{
	if (pathLike.empty()) {
		return pathLike;
	}
	std::filesystem::path pathCandidate(pathLike);
	if (pathCandidate.is_absolute()) {
		return pathCandidate.lexically_normal().string();
	}
	return std::filesystem::absolute(baseDir / pathCandidate).lexically_normal().string();
}

bool IsSamePath(const std::filesystem::path& a, const std::filesystem::path& b)
{
	// Use lexically_normal to avoid throwing from canonicalization; input file exists but
	// compilation database might mention a non-existing path (generated sources etc.).
	return a.lexically_normal() == b.lexically_normal();
}

std::vector<std::string> NormalizeClangArgsFromDatabase(const std::filesystem::path& workingDirectory,
	                                                   const std::filesystem::path& absFilename,
	                                                   const std::vector<std::string>& argsFromDatabase)
{
	std::vector<std::string> normalizedArguments;
	if (argsFromDatabase.empty()) {
		return normalizedArguments;
	}

	const std::filesystem::path workingDirectoryAbsolute =
		std::filesystem::absolute(workingDirectory).lexically_normal();
	const std::filesystem::path absoluteFilenameNormalized = absFilename.lexically_normal();

	// libclang returns a full argv-style command line including the compiler as argv[0].
	// For clang_parseTranslationUnit we pass the input file explicitly, so we filter out:
	//  - compiler executable
	//  - the input source file argument (relative or absolute)
	//  - output/dependency generation flags
	for (std::size_t i = 0; i < argsFromDatabase.size(); ++i) {
		const std::string& argument = argsFromDatabase[i];

		if (i == 0) {
			// compiler executable
			continue;
		}

		// Skip explicit input file arguments (relative to working directory is common).
		{
				std::filesystem::path argumentPath(argument);
				std::filesystem::path candidateAbsolutePath =
					argumentPath.is_absolute() ? argumentPath : (workingDirectoryAbsolute / argumentPath);
				candidateAbsolutePath =
					std::filesystem::absolute(candidateAbsolutePath).lexically_normal();
				if (IsSamePath(candidateAbsolutePath, absoluteFilenameNormalized)) {
				continue;
			}
		}

			if (IsDependencyOrOutputArg(argument)) {
			// flags that take a value next
				if (argument == "-o" || argument == "-MF" || argument == "-MT" || argument == "-MQ") {
				if (i + 1 < argsFromDatabase.size()) {
					++i;
				}
			}
			continue;
		}

		// Handle @response-file (make it absolute to avoid needing chdir).
		if (!argument.empty() && argument[0] == '@' && argument.size() > 1) {
			const std::string responseFile =
				AbsolutizeIfRelative(workingDirectoryAbsolute, argument.substr(1));
			normalizedArguments.push_back("@" + responseFile);
			continue;
		}

		// Handle options that take a path in the next argv.
		if (TakesNextPathValue(argument)) {
			normalizedArguments.push_back(argument);
			if (i + 1 < argsFromDatabase.size()) {
				normalizedArguments.push_back(
					AbsolutizeIfRelative(workingDirectoryAbsolute, argsFromDatabase[i + 1]));
				++i;
			}
			continue;
		}

		// Handle common "joined" forms: -Ifoo, -isystemfoo, -iquotefoo, -Ffoo, -includefoo, -imacrosfoo
		auto absolutizeJoined = [&](const char* prefix) -> bool {
			const std::string prefixString(prefix);
			if (argument.rfind(prefixString, 0) == 0 && argument.size() > prefixString.size()) {
				const std::string value = argument.substr(prefixString.size());
				normalizedArguments.push_back(
					prefixString + AbsolutizeIfRelative(workingDirectoryAbsolute, value));
				return true;
			}
			return false;
		};
		if (absolutizeJoined("-I") || absolutizeJoined("-isystem") || absolutizeJoined("-iquote")
		    || absolutizeJoined("-F") || absolutizeJoined("-iframework") || absolutizeJoined("-include")
		    || absolutizeJoined("-imacros") || absolutizeJoined("-include-pch") || absolutizeJoined("-isysroot")) {
			continue;
		}

		// Handle --sysroot=PATH
		static constexpr const char* sysrootPrefix = "--sysroot=";
		if (argument.rfind(sysrootPrefix, 0) == 0
		    && argument.size() > std::strlen(sysrootPrefix)) {
			const std::string value = argument.substr(std::strlen(sysrootPrefix));
			normalizedArguments.push_back(
				std::string(sysrootPrefix)
				+ AbsolutizeIfRelative(workingDirectoryAbsolute, value));
			continue;
		}

		normalizedArguments.push_back(argument);
	}

	return normalizedArguments;
}

} // namespace

static std::vector<const char*> GetClangParamFromParam(const Parameters& param)
{
	std::vector<const char*> res;

	for (const auto& includePath : param.IncludePaths()) {
		res.push_back("-I");
		res.push_back(includePath.c_str());
	}

	for (const auto& define : param.Defines()) {
		res.push_back("-D");
		res.push_back(define.c_str());
	}

	for (const auto& extra : param.Extras()) {
		res.push_back(extra.c_str());
	}
	return res;
}

static std::vector<const char*> CStringView(const std::vector<std::string>& v)
{
	std::vector<const char*> res;
	res.reserve(v.size());
	for (const auto& s : v) {
		res.emplace_back(s.c_str());
	}
	return res;
}

AllStat::~AllStat() = default;

std::pair<std::filesystem::path, std::vector<std::string>>
GetCompileArgumentsFromDatabase(CXCompilationDatabase compilationDatabase,
                                const std::filesystem::path& filename)
{
	if (compilationDatabase == nullptr) {
		return {};
	}
	// Try direct lookup first.
	auto lookup =
		[&](const std::string& filenameKey)
		-> std::pair<std::filesystem::path, std::vector<std::string>> {
		CXCompileCommands compileCommands =
			clang_CompilationDatabase_getCompileCommands(compilationDatabase, filenameKey.c_str());
		const std::size_t compileCommandCount = clang_CompileCommands_getSize(compileCommands);
		if (compileCommandCount == 0) {
			clang_CompileCommands_dispose(compileCommands);
			return {};
		}
		CXCompileCommand compileCommand = clang_CompileCommands_getCommand(compileCommands, 0);
		std::filesystem::path workingDirectory =
			use_clang::getStringAndDispose(clang_CompileCommand_getDirectory(compileCommand));
		const unsigned int argumentCount = clang_CompileCommand_getNumArgs(compileCommand);
		std::vector<std::string> arguments;
		arguments.reserve(argumentCount);
		for (unsigned int argumentIndex = 0; argumentIndex != argumentCount; ++argumentIndex) {
			arguments.push_back(
				use_clang::getStringAndDispose(
					clang_CompileCommand_getArg(compileCommand, argumentIndex)));
		}
		clang_CompileCommands_dispose(compileCommands);
		return {std::move(workingDirectory), std::move(arguments)};
	};

	if (auto directLookupResult = lookup(filename.string()); !directLookupResult.second.empty()) {
		return directLookupResult;
	}

	// Some compilation databases store file paths relative to "directory". Fall back to scanning all.
	CXCompileCommands allCompileCommands =
		clang_CompilationDatabase_getAllCompileCommands(compilationDatabase);
	const std::size_t allCompileCommandCount = clang_CompileCommands_getSize(allCompileCommands);
	const std::filesystem::path absoluteFilenameNormalized = filename.lexically_normal();
	for (std::size_t compileCommandIndex = 0; compileCommandIndex < allCompileCommandCount;
	     ++compileCommandIndex) {
		CXCompileCommand compileCommand = clang_CompileCommands_getCommand(
			allCompileCommands, static_cast<unsigned int>(compileCommandIndex));
		std::filesystem::path commandWorkingDirectory =
			use_clang::getStringAndDispose(clang_CompileCommand_getDirectory(compileCommand));
		const unsigned int commandArgumentCount =
			clang_CompileCommand_getNumArgs(compileCommand);
		// Heuristic: find an argv element that resolves to the file.
		for (unsigned int argumentIndex = 0; argumentIndex < commandArgumentCount; ++argumentIndex) {
			const std::string argumentValue = use_clang::getStringAndDispose(
				clang_CompileCommand_getArg(compileCommand, argumentIndex));
			std::filesystem::path argumentPath(argumentValue);
			std::filesystem::path candidateAbsolutePath =
				argumentPath.is_absolute() ? argumentPath : (commandWorkingDirectory / argumentPath);
			candidateAbsolutePath =
				std::filesystem::absolute(candidateAbsolutePath).lexically_normal();
			if (!IsSamePath(candidateAbsolutePath, absoluteFilenameNormalized)) {
				continue;
			}
			std::vector<std::string> arguments;
			arguments.reserve(commandArgumentCount);
			// We already consumed one arg above; re-fetch all args to preserve order.
			for (unsigned int fetchIndex = 0; fetchIndex < commandArgumentCount; ++fetchIndex) {
				arguments.push_back(
					use_clang::getStringAndDispose(
						clang_CompileCommand_getArg(compileCommand, fetchIndex)));
			}
			clang_CompileCommands_dispose(allCompileCommands);
			return {std::move(commandWorkingDirectory), std::move(arguments)};
		}
	}
	clang_CompileCommands_dispose(allCompileCommands);
	return {};
}

void AllStat::Compute(const Parameters& param)
{
	CXCompilationDatabase_Error compilationDatabaseError;
	auto databaseRoot = param.GetDatabaseRoot().empty() ? "." : param.GetDatabaseRoot();
	std::cerr << "Using database from " << databaseRoot << std::endl;
	CXCompilationDatabase compilationDatabase = clang_CompilationDatabase_fromDirectory(
		databaseRoot.string().c_str(), &compilationDatabaseError);
	const std::vector<const char*> argsFromCommandLine = GetClangParamFromParam(param);
	GlobalData globalData;

	struct Job
	{
		std::filesystem::path absFilename;
		std::filesystem::path workingDirectory;
		std::vector<std::string> dbArgs;
	};

	std::vector<Job> compilationJobs;
	compilationJobs.reserve(param.Filenames().size());
	for (const std::filesystem::path& filename : param.Filenames()) {
		Job compilationJob;
		compilationJob.absFilename = std::filesystem::absolute(filename);
		std::cerr << "processing: " << compilationJob.absFilename << std::endl;
		std::tie(compilationJob.workingDirectory, compilationJob.dbArgs) =
			GetCompileArgumentsFromDatabase(compilationDatabase, compilationJob.absFilename);
		compilationJobs.push_back(std::move(compilationJob));
	}

	// One output slot per job; written by exactly one worker thread.
	std::vector<std::unique_ptr<FileStat>> perFileStats(compilationJobs.size());
	std::vector<CallerCountData> perJobCallerCounts(compilationJobs.size());
	std::mutex errorOutputMutex;

	ParallelFor(compilationJobs.size(), [&](std::size_t jobIndex) {
		const int excludeDeclsFromPCH = 1;
		const int displayDiagnostics = 1;
		CXIndex clangIndex = clang_createIndex(excludeDeclsFromPCH, displayDiagnostics);

		const auto& compilationJob = compilationJobs[jobIndex];
		CXTranslationUnit translationUnit = nullptr;
		GlobalData localGlobalData;

		if (compilationJob.dbArgs.empty()) {
			translationUnit = clang_parseTranslationUnit(clangIndex,
			                                compilationJob.absFilename.string().c_str(),
			                                argsFromCommandLine.data(),
			                                static_cast<int>(argsFromCommandLine.size()),
			                                0,
			                                0,
			                                0);
		} else {
			const auto normalizedDatabaseArguments = NormalizeClangArgsFromDatabase(
				compilationJob.workingDirectory, compilationJob.absFilename, compilationJob.dbArgs);
			auto databaseArgumentPointers = CStringView(normalizedDatabaseArguments);
			translationUnit = clang_parseTranslationUnit(clangIndex,
			                                compilationJob.absFilename.string().c_str(),
			                                databaseArgumentPointers.data(),
			                                static_cast<int>(databaseArgumentPointers.size()),
			                                0,
			                                0,
			                                0);
		}

		if (translationUnit && use_clang::isValid(translationUnit)) {
			auto fileStat = std::make_unique<FileStat>(compilationJob.absFilename);
			use_clang::FileStatTool::Compute(translationUnit, localGlobalData, fileStat.get());
			perFileStats[jobIndex] = std::move(fileStat);
			perJobCallerCounts[jobIndex] = std::move(localGlobalData.m_callerCountData);
		} else {
			std::lock_guard<std::mutex> lock(errorOutputMutex);
			std::cerr << "Failed to parse " << compilationJob.absFilename << std::endl;
		}

		clang_disposeTranslationUnit(translationUnit);
		clang_disposeIndex(clangIndex);
	});

	// Merge caller counts (maps only); ignore per-TU visited/specialization sets.
	for (auto& callerCountData : perJobCallerCounts) {
		for (auto& usrCountEntry : callerCountData.m_usrCounts) {
			globalData.m_callerCountData.m_usrCounts[usrCountEntry.first] += usrCountEntry.second;
		}
		for (auto& cursorCountEntry : callerCountData.m_counts) {
			globalData.m_callerCountData.m_counts[cursorCountEntry.first] += cursorCountEntry.second;
		}
	}

	for (auto& fileStat : perFileStats) {
		if (fileStat) {
			m_filesStat.push_back(std::move(fileStat));
		}
	}
	clang_CompilationDatabase_dispose(compilationDatabase);

	ParallelFor(m_filesStat.size(), [&](std::size_t i) {
		use_clang::FileStatTool::PostFeed(globalData, m_filesStat[i].get());
	});
}

} // namespace ccccc
