#pragma once

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <fcntl.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

namespace kinet::core {

struct PackageSpec {
    bool isRemote = false;
    bool isUntrusted = false;
    std::string raw{};
    std::string packageName{};
    std::string gitUrl{};
    std::string ref{};
    std::string subpath{};
    std::string cacheKey{};
    std::filesystem::path resolvedLocal{};
};

inline std::string sanitizeCacheKey(std::string_view text) {
    std::string out;
    out.reserve(text.size());
    for (const char ch : text) {
        const bool ok = (ch >= 'a' && ch <= 'z') ||
                        (ch >= 'A' && ch <= 'Z') ||
                        (ch >= '0' && ch <= '9') ||
                        ch == '.' || ch == '_' || ch == '-';
        out.push_back(ok ? ch : '_');
    }
    while (!out.empty() && out.back() == '_') out.pop_back();
    if (out.empty()) out = "pkg";
    return out;
}

inline std::string toLowerAscii(std::string_view s) {
    std::string out(s);
    for (char& c : out) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return out;
}

inline bool isSafeRelativePath(std::string_view p) {
    if (p.empty() || p.front() == '/' || p.front() == '\\') return false;
    if (p.find('\0') != std::string_view::npos || p.find('\\') != std::string_view::npos) return false;
    if (p.size() >= 2 && std::isalpha(static_cast<unsigned char>(p[0])) && p[1] == ':') return false;
    size_t s = 0;
    while (s <= p.size()) {
        const size_t sl = p.find('/', s);
        const std::string_view seg = (sl == std::string_view::npos) ? p.substr(s) : p.substr(s, sl - s);
        if (seg == "..") return false;
        if (sl == std::string_view::npos) break;
        s = sl + 1;
    }
    return true;
}

inline bool isSafeGitRef(std::string_view ref) {
    if (ref.empty() || ref.front() == '-') return false;
    for (unsigned char c : ref) {
        if (c <= 0x20 || c == 0x7F || c == '\\') return false;
    }
    return ref.find("..") == std::string_view::npos;
}

inline bool isPathWithinBase(const std::filesystem::path& base, const std::filesystem::path& target) {
    std::error_code ec;
    const std::filesystem::path cBase = std::filesystem::weakly_canonical(base, ec);
    if (ec) return false;
    const std::filesystem::path cTarget = std::filesystem::weakly_canonical(target, ec);
    if (ec) return false;
    auto bIt = cBase.begin();
    auto tIt = cTarget.begin();
    for (; bIt != cBase.end(); ++bIt, ++tIt) {
        if (tIt == cTarget.end() || *tIt != *bIt) return false;
    }
    return true;
}

inline bool runProcessNoShell(const std::vector<std::string>& args) {
    if (args.empty()) return false;
#ifdef _WIN32
    auto quoteWinArg = [](std::string_view arg) -> std::string {
        std::string out = "\"";
        size_t bs = 0;
        for (char c : arg) {
            if (c == '\\') {
                ++bs;
            } else if (c == '"') {
                out.append(bs * 2 + 1, '\\');
                out.push_back('"');
                bs = 0;
            } else {
                out.append(bs, '\\');
                bs = 0;
                out.push_back(c);
            }
        }
        out.append(bs * 2, '\\');
        out.push_back('"');
        return out;
    };
    std::string cmdLine;
    for (size_t i = 0; i < args.size(); ++i) {
        if (i > 0) cmdLine.push_back(' ');
        cmdLine += quoteWinArg(args[i]);
    }
    STARTUPINFOA si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    if (!CreateProcessA(nullptr, cmdLine.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi)) {
        return false;
    }
    WaitForSingleObject(pi.hProcess, INFINITE);
    DWORD exitCode = 1;
    GetExitCodeProcess(pi.hProcess, &exitCode);
    CloseHandle(pi.hProcess);
    CloseHandle(pi.hThread);
    return exitCode == 0;
#else
    std::vector<char*> argv;
    argv.reserve(args.size() + 1);
    for (const auto& a : args) argv.push_back(const_cast<char*>(a.c_str()));
    argv.push_back(nullptr);

    const pid_t pid = fork();
    if (pid < 0) return false;
    if (pid == 0) {
        const int devNull = ::open("/dev/null", O_WRONLY | O_CLOEXEC);
        if (devNull >= 0) {
            dup2(devNull, STDOUT_FILENO);
            dup2(devNull, STDERR_FILENO);
            ::close(devNull);
        }
        execvp(argv[0], argv.data());
        _exit(127);
    }
    int status = 0;
    while (waitpid(pid, &status, 0) < 0) {
        if (errno != EINTR) return false;
    }
    return WIFEXITED(status) && WEXITSTATUS(status) == 0;
#endif
}

inline std::filesystem::path getKinetHomeDir() {
    if (const char* envHome = std::getenv("KINET_HOME"); envHome && *envHome) {
        return std::filesystem::path(envHome);
    }
    if (const char* home = std::getenv("HOME"); home && *home) {
        return std::filesystem::path(home) / ".kinet";
    }
    return std::filesystem::current_path() / ".kinet";
}

inline std::filesystem::path getLocalRepoDir() {
    if (const char* envRepo = std::getenv("KINET_REPO_DIR"); envRepo && *envRepo) {
        return std::filesystem::path(envRepo);
    }
    return getKinetHomeDir() / "repo";
}

inline std::vector<std::string> loadTrustedPrefixes(bool forceRefresh = false) {
    std::vector<std::string> prefixes{"ProGiple/"};
    const std::filesystem::path cacheFile = getKinetHomeDir() / "trusted_cache.txt";
    std::error_code ec;

    auto readCache = [&]() {
        std::ifstream in(cacheFile);
        if (!in.is_open()) return;
        std::string line;
        while (std::getline(in, line)) {
            while (!line.empty() && (line.back() == '\r' || line.back() == ' ' || line.back() == '\t')) line.pop_back();
            size_t start = 0;
            while (start < line.size() && (line[start] == ' ' || line[start] == '\t')) ++start;
            line = line.substr(start);
            if (line.empty() || line[0] == '#') continue;
            if (std::find(prefixes.begin(), prefixes.end(), line) == prefixes.end()) {
                prefixes.push_back(std::move(line));
            }
        }
    };

    const bool offline = (std::getenv("KINET_OFFLINE") != nullptr);
    const bool hasCache = std::filesystem::exists(cacheFile, ec);
    if (!offline && (forceRefresh || !hasCache)) {
        const char* urlEnv = std::getenv("KINET_TRUSTED_URL");
        const std::string url = (urlEnv && *urlEnv)
            ? std::string(urlEnv)
            : "https://raw.githubusercontent.com/ProGiple/kinet-registry/main/trusted.txt";
        if (toLowerAscii(url).starts_with("https://")) {
            std::filesystem::create_directories(cacheFile.parent_path(), ec);
#ifdef _WIN32
            const std::string tmpSuffix = ".tmp." + std::to_string(GetCurrentProcessId());
#else
            const std::string tmpSuffix = ".tmp." + std::to_string(::getpid());
#endif
            const std::filesystem::path tmpFile = cacheFile.string() + tmpSuffix;
            const std::vector<std::string> curlArgs = {
                "curl", "-fsSL", "--max-time", "3", "-o", tmpFile.string(), "--", url
            };
            if (runProcessNoShell(curlArgs) && std::filesystem::exists(tmpFile, ec)) {
                std::filesystem::rename(tmpFile, cacheFile, ec);
            } else {
                std::filesystem::remove(tmpFile, ec);
            }
        }
    }

    if (std::filesystem::exists(cacheFile, ec)) {
        readCache();
    }
    return prefixes;
}

inline bool isTrustedOwnerRepo(std::string_view ownerRepo,
                               const std::vector<std::string>& trustedPrefixes) {
    const std::string lowOwner = toLowerAscii(ownerRepo);
    for (const auto& pref : trustedPrefixes) {
        if (pref.empty()) continue;
        const std::string lowPref = toLowerAscii(pref);
        if (lowPref.back() == '/') {
            if (lowOwner.starts_with(lowPref)) return true;
        } else {
            if (lowOwner == lowPref || lowOwner.starts_with(lowPref + "/")) return true;
        }
    }
    return false;
}

inline void splitRefSuffix(std::string_view input, std::string& baseOut, std::string& refOut) {
    const size_t atPos = input.rfind('@');
    const size_t hashPos = input.rfind('#');
    const size_t colonPos = input.find(':');
    size_t splitPos = std::string_view::npos;

    // Avoid treating "git@github.com:..." as a ref suffix.
    if (atPos != std::string_view::npos && (colonPos == std::string_view::npos || atPos > colonPos)) {
        const size_t lastSlash = input.rfind('/');
        if (lastSlash == std::string_view::npos || atPos > lastSlash) {
            splitPos = atPos;
        }
    }
    if (hashPos != std::string_view::npos) {
        if (splitPos == std::string_view::npos || hashPos > splitPos) {
            splitPos = hashPos;
        }
    }

    if (splitPos != std::string_view::npos && splitPos + 1 < input.size()) {
        baseOut = std::string(input.substr(0, splitPos));
        refOut = std::string(input.substr(splitPos + 1));
    } else {
        baseOut = std::string(input);
        refOut.clear();
    }
}

inline std::string normalizeRepoBaseUrl(std::string_view repo) {
    while (!repo.empty() && repo.back() == '/') repo.remove_suffix(1);
    if (repo.starts_with("github:")) {
        return "https://github.com/" + std::string(repo.substr(7));
    }
    if (repo.starts_with("gh:")) {
        return "https://github.com/" + std::string(repo.substr(3));
    }
    if (repo == "github") {
        return "https://github.com";
    }
    return std::string(repo);
}

inline std::string ensureGitSuffix(std::string url) {
    while (!url.empty() && url.back() == '/') url.pop_back();
    if (!url.ends_with(".git")) url += ".git";
    return url;
}

inline bool isExplicitlyAllowedByRepos(std::string_view urlOrOwnerRepo,
                                       const std::vector<std::string>& repositories) {
    const std::string lowTarget = toLowerAscii(urlOrOwnerRepo);
    if (lowTarget.find("..") != std::string::npos || lowTarget.find('@') != std::string::npos) return false;
    auto matchesPrefix = [](std::string_view target, std::string_view prefix) -> bool {
        if (prefix.empty() || !target.starts_with(prefix)) return false;
        return target.size() == prefix.size() || target[prefix.size()] == '/' || prefix.back() == '/';
    };
    for (const auto& r : repositories) {
        const std::string norm = toLowerAscii(normalizeRepoBaseUrl(r));
        if (norm.empty()) continue;
        if (matchesPrefix(lowTarget, norm)) {
            return true;
        }
        // Host-level repository (e.g., "https://github.com" or "github") allows owner/repo specs on that host.
        if (norm == "https://github.com" || norm == "https://gitlab.com" || norm == "https://bitbucket.org") {
            if (lowTarget.starts_with(norm + "/") || lowTarget.find("://") == std::string::npos) {
                return true;
            }
        }
        if (norm.starts_with("https://github.com/")) {
            const std::string org = norm.substr(19);
            if (!org.empty() && (matchesPrefix(lowTarget, org) ||
                                 matchesPrefix(lowTarget, "https://github.com/" + org))) {
                return true;
            }
        }
    }
    return false;
}

inline std::optional<std::filesystem::path> findInLocalRepo(std::string_view base,
                                                            std::string_view ref,
                                                            std::string_view cacheKey) {
    std::error_code ec;
    const std::filesystem::path repoDir = getLocalRepoDir();
    if (!std::filesystem::exists(repoDir, ec)) return std::nullopt;

    std::string pkgName = std::string(base);
    if (const size_t sl = pkgName.rfind('/'); sl != std::string::npos) {
        pkgName = pkgName.substr(sl + 1);
    }

    // 1. Maven-style .m2 path: ~/.kinet/repo/<name>/<version>/<name>-<version>.kar (or dir)
    if (!ref.empty() && !pkgName.empty() && isSafeRelativePath(pkgName) && isSafeRelativePath(ref)) {
        const std::filesystem::path karFile = repoDir / pkgName / ref / (pkgName + "-" + std::string(ref) + ".kar");
        if (isPathWithinBase(repoDir, karFile) && std::filesystem::is_regular_file(karFile, ec)) return karFile;
        const std::filesystem::path verDir = repoDir / pkgName / ref;
        if (isPathWithinBase(repoDir, verDir) && std::filesystem::is_directory(verDir, ec)) return verDir;
    }

    // 2. CacheKey path: ~/.kinet/repo/<cacheKey>.kar or ~/.kinet/repo/<cacheKey>
    if (!cacheKey.empty() && isSafeRelativePath(cacheKey)) {
        const std::filesystem::path keyKar = repoDir / (std::string(cacheKey) + ".kar");
        if (isPathWithinBase(repoDir, keyKar) && std::filesystem::is_regular_file(keyKar, ec)) return keyKar;
        const std::filesystem::path keyDir = repoDir / cacheKey;
        if (isPathWithinBase(repoDir, keyDir) && std::filesystem::is_directory(keyDir, ec)) return keyDir;
    }
    return std::nullopt;
}

inline PackageSpec parsePackageSpec(std::string_view raw,
                                    const std::filesystem::path& propsDir,
                                    const std::vector<std::string>& repositories) {
    PackageSpec spec;
    spec.raw = std::string(raw);
    if (raw.empty()) return spec;

    // 1. Existing local path always takes precedence.
    {
        std::error_code ec;
        std::filesystem::path local(raw);
        if (local.is_relative() && !propsDir.empty()) local = propsDir / local;
        if (std::filesystem::exists(local, ec)) {
            spec.isRemote = false;
            spec.resolvedLocal = local;
            return spec;
        }
    }

    // Explicit local path prefixes/extensions stay local even if missing.
    if (raw.starts_with("./") || raw.starts_with("../") || raw.starts_with("/") ||
        raw.ends_with(".kn") || raw.ends_with(".kar")) {
        spec.isRemote = false;
        return spec;
    }

    std::string base;
    std::string ref;
    splitRefSuffix(raw, base, ref);
    spec.packageName = base;
    if (const size_t sl = spec.packageName.rfind('/'); sl != std::string::npos) {
        spec.packageName = spec.packageName.substr(sl + 1);
    }

    const std::vector<std::string> trusted = loadTrustedPrefixes(false);

    // 2. GitHub shorthand: github:owner/repo[/subpath][@ref] or gh:owner/repo[/subpath][@ref]
    if (base.starts_with("github:") || base.starts_with("gh:")) {
        const size_t prefixLen = base.starts_with("github:") ? 7 : 3;
        std::string rest = base.substr(prefixLen);
        while (!rest.empty() && rest.front() == '/') rest.erase(rest.begin());
        const size_t s1 = rest.find('/');
        if (s1 != std::string::npos) {
            const size_t s2 = rest.find('/', s1 + 1);
            std::string ownerRepo = (s2 == std::string::npos) ? rest : rest.substr(0, s2);
            if (s2 != std::string::npos && s2 + 1 < rest.size()) {
                spec.subpath = rest.substr(s2 + 1);
            }
            spec.ref = ref;
            spec.cacheKey = sanitizeCacheKey("github_" + ownerRepo + (ref.empty() ? "" : "_" + ref));
            if (auto cached = findInLocalRepo(ownerRepo, ref, spec.cacheKey)) {
                spec.isRemote = false;
                spec.resolvedLocal = *cached;
                return spec;
            }
            spec.isRemote = true;
            spec.gitUrl = ensureGitSuffix("https://github.com/" + ownerRepo);
            spec.isUntrusted = !isTrustedOwnerRepo(ownerRepo, trusted) &&
                               !isExplicitlyAllowedByRepos(ownerRepo, repositories);
            return spec;
        }
    }

    // 3. Direct Git/HTTPS/SSH URL: https://..., ssh://..., git@...
    if (base.starts_with("https://") || base.starts_with("ssh://") || base.starts_with("git@")) {
        spec.ref = ref;
        spec.cacheKey = sanitizeCacheKey(base + (ref.empty() ? "" : "_" + ref));
        if (auto cached = findInLocalRepo(base, ref, spec.cacheKey)) {
            spec.isRemote = false;
            spec.resolvedLocal = *cached;
            return spec;
        }
        spec.isRemote = true;
        spec.gitUrl = base.starts_with("git@") ? base : ensureGitSuffix(base);
        bool trustedUrl = false;
        if (base.starts_with("https://github.com/")) {
            trustedUrl = isTrustedOwnerRepo(base.substr(19), trusted);
        }
        spec.isUntrusted = !trustedUrl && !isExplicitlyAllowedByRepos(base, repositories);
        return spec;
    }

    // 4. "owner/repo[@ref]" (not existing locally) -> check .m2 cache, trusted prefixes, or repositories.
    const size_t slashPos = base.find('/');
    if (slashPos != std::string::npos && slashPos > 0 && slashPos + 1 < base.size()) {
        const size_t secondSlash = base.find('/', slashPos + 1);
        const std::string ownerRepo = (secondSlash == std::string::npos) ? base : base.substr(0, secondSlash);
        if (secondSlash != std::string::npos && secondSlash + 1 < base.size()) {
            spec.subpath = base.substr(secondSlash + 1);
        }
        spec.ref = ref;
        spec.cacheKey = sanitizeCacheKey("github_" + ownerRepo + (ref.empty() ? "" : "_" + ref));

        if (auto cached = findInLocalRepo(ownerRepo, ref, spec.cacheKey)) {
            spec.isRemote = false;
            spec.resolvedLocal = *cached;
            return spec;
        }

        const bool isTrusted = isTrustedOwnerRepo(ownerRepo, trusted);
        if (isTrusted || !repositories.empty()) {
            std::string hostBase = "https://github.com";
            for (const auto& repo : repositories) {
                std::string norm = normalizeRepoBaseUrl(repo);
                if (norm.starts_with("https://") || norm.starts_with("http://")) {
                    const size_t schemeEnd = norm.find("://");
                    const size_t pathSlash = norm.find('/', schemeEnd + 3);
                    if (pathSlash == std::string::npos) {
                        hostBase = norm;
                        break;
                    }
                }
            }
            spec.isRemote = true;
            spec.gitUrl = ensureGitSuffix(hostBase + "/" + ownerRepo);
            spec.isUntrusted = !isTrusted && !isExplicitlyAllowedByRepos(ownerRepo, repositories);
            return spec;
        }

        // Plain "a/b" with empty repositories and non-trusted owner is treated as a local relative path (like "plugins/my_framework")
        spec.isRemote = false;
        return spec;
    }

    // 5. Bare package name "pkg[@ref]": check .m2 repo first, then org-level repositories.
    if (auto cached = findInLocalRepo(base, ref, sanitizeCacheKey(base + (ref.empty() ? "" : "_" + ref)))) {
        spec.isRemote = false;
        spec.resolvedLocal = *cached;
        return spec;
    }
    if (!repositories.empty() && isSafeRelativePath(base)) {
        for (const auto& repo : repositories) {
            const std::string norm = normalizeRepoBaseUrl(repo);
            if (norm.empty()) continue;
            const std::string lowNorm = toLowerAscii(norm);
            if (!lowNorm.starts_with("https://") && !lowNorm.starts_with("ssh://") && !lowNorm.starts_with("git@")) {
                continue;
            }
            spec.isRemote = true;
            spec.gitUrl = ensureGitSuffix(norm + "/" + base);
            spec.ref = ref;
            spec.cacheKey = sanitizeCacheKey(norm + "_" + base + (ref.empty() ? "" : "_" + ref));
            return spec;
        }
    }

    spec.isRemote = false;
    return spec;
}

inline bool fetchRemotePackage(const PackageSpec& spec,
                               const std::filesystem::path& /*propsDir*/,
                               bool forceUpdate,
                               bool quiet,
                               std::filesystem::path& resolvedPathOut,
                               std::string& errorOut) {
    if (!spec.isRemote) {
        if (!spec.resolvedLocal.empty()) {
            resolvedPathOut = spec.resolvedLocal;
            return true;
        }
        return false;
    }

    if (spec.isUntrusted) {
        errorOut = "Untrusted remote dependency '" + spec.raw +
                   "'; add its Git repository to 'prop repositories' in props.kn";
        return false;
    }

    const std::filesystem::path depsRoot = getLocalRepoDir();
    const std::filesystem::path pkgDir = depsRoot / spec.cacheKey;

    std::error_code ec;
    const bool alreadyExists = std::filesystem::exists(pkgDir, ec) &&
                               std::filesystem::is_directory(pkgDir, ec);

    auto finishPath = [&]() -> bool {
        if (!spec.subpath.empty() && !isSafeRelativePath(spec.subpath)) {
            errorOut = "Unsafe package subpath: " + spec.subpath;
            return false;
        }
        resolvedPathOut = spec.subpath.empty() ? pkgDir : (pkgDir / spec.subpath);
        if (!isPathWithinBase(pkgDir, resolvedPathOut)) {
            errorOut = "Package subpath escapes package directory: " + spec.subpath;
            return false;
        }
        if (!std::filesystem::exists(resolvedPathOut, ec)) {
            errorOut = "Package path not found after fetch: " + resolvedPathOut.string();
            return false;
        }
        return true;
    };

    if (!spec.ref.empty() && !isSafeGitRef(spec.ref)) {
        errorOut = "Invalid git ref in package spec: " + spec.ref;
        return false;
    }

    if (alreadyExists && !forceUpdate) {
        return finishPath();
    }

    if (alreadyExists && forceUpdate) {
        if (!quiet) {
            std::cout << "[kinet] updating " << spec.gitUrl
                      << (spec.ref.empty() ? "" : " (" + spec.ref + ")")
                      << " -> " << pkgDir.string() << "\n";
        }
        if (spec.ref.empty() && std::filesystem::exists(pkgDir / ".git", ec)) {
            if (runProcessNoShell({"git", "-C", pkgDir.string(), "pull", "--ff-only"})) {
                return finishPath();
            }
        }
        std::filesystem::remove_all(pkgDir, ec);
    }

    std::filesystem::create_directories(depsRoot, ec);
    if (ec) {
        errorOut = "Failed to create local repository directory: " + depsRoot.string() + " (" + ec.message() + ")";
        return false;
    }

    if (!quiet) {
        std::cout << "[kinet] fetching " << spec.gitUrl
                  << (spec.ref.empty() ? "" : " (" + spec.ref + ")")
                  << " -> " << pkgDir.string() << "\n";
    }

    bool cloned = false;
    if (spec.ref.empty()) {
        cloned = runProcessNoShell({"git", "-c", "protocol.file.allow=never", "clone", "--depth", "1", "--", spec.gitUrl, pkgDir.string()});
    } else {
        cloned = runProcessNoShell({"git", "-c", "protocol.file.allow=never", "clone", "--depth", "1", "--branch", spec.ref, "--", spec.gitUrl, pkgDir.string()});
        if (!cloned) {
            std::filesystem::remove_all(pkgDir, ec);
            if (runProcessNoShell({"git", "-c", "protocol.file.allow=never", "clone", "--", spec.gitUrl, pkgDir.string()})) {
                cloned = runProcessNoShell({"git", "-C", pkgDir.string(), "checkout", "--", spec.ref});
            }
        }
    }

    if (!cloned) {
        std::filesystem::remove_all(pkgDir, ec);
        errorOut = "Failed to fetch package '" + spec.raw + "' from " + spec.gitUrl +
                   (spec.ref.empty() ? "" : " (ref: " + spec.ref + ")");
        return false;
    }

    return finishPath();
}

} // namespace kinet::core
