#include "core/auto_updater.h"
#include "core/config.h"
#include "core/http_client.h"
#include "core/logger.h"
#include "auth/dpapi_vault.h"

#include <mbedtls/sha256.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <sstream>
#include <vector>

#ifdef _WIN32
#include <windows.h>
#else
#include <limits.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

#ifndef XCITED_APP_VERSION
#define XCITED_APP_VERSION "1.0.0"
#endif

#ifndef XCITED_GIT_SHA
#define XCITED_GIT_SHA "dev"
#endif

#ifndef XCITED_UPDATE_REPO
#define XCITED_UPDATE_REPO "skyking83/XcitedStream"
#endif

namespace xcited {

using json = nlohmann::json;

namespace {

std::string toLowerCopy(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return s;
}

std::string trimCopy(const std::string& s) {
    size_t start = 0;
    while (start < s.size() && std::isspace(static_cast<unsigned char>(s[start]))) ++start;
    size_t end = s.size();
    while (end > start && std::isspace(static_cast<unsigned char>(s[end - 1]))) --end;
    return s.substr(start, end - start);
}

std::string shortSha(const std::string& sha) {
    std::string clean = toLowerCopy(trimCopy(sha));
    if (clean.size() > 7) return clean.substr(0, 7);
    return clean;
}

std::string getCurrentExecutablePath() {
#ifdef _WIN32
    wchar_t buf[MAX_PATH]{};
    DWORD n = GetModuleFileNameW(nullptr, buf, MAX_PATH);
    if (n == 0 || n >= MAX_PATH) return {};
    int len = WideCharToMultiByte(CP_UTF8, 0, buf, static_cast<int>(n), nullptr, 0, nullptr, nullptr);
    std::string out(len, '\0');
    WideCharToMultiByte(CP_UTF8, 0, buf, static_cast<int>(n), out.data(), len, nullptr, nullptr);
    return out;
#else
    char buf[PATH_MAX]{};
    const ssize_t n = readlink("/proc/self/exe", buf, sizeof(buf) - 1);
    if (n <= 0 || n >= static_cast<ssize_t>(sizeof(buf) - 1)) return {};
    buf[n] = '\0';
    return std::string(buf);
#endif
}

std::string getTokenVaultPath() {
#ifdef _WIN32
    return ConfigManager::getAppDataDir() + "\\github.vault";
#else
    return ConfigManager::getAppDataDir() + "/github.vault";
#endif
}

std::string getLastAppliedMarkerPath() {
#ifdef _WIN32
    return ConfigManager::getAppDataDir() + "\\last_applied_update.json";
#else
    return ConfigManager::getAppDataDir() + "/last_applied_update.json";
#endif
}

int64_t unixNowSeconds() {
    return std::chrono::duration_cast<std::chrono::seconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
}

bool wasCommitRecentlyApplied(const std::string& commitSha) {
    const std::string target = shortSha(commitSha);
    if (target.empty()) return false;
    std::ifstream f(getLastAppliedMarkerPath());
    if (!f.is_open()) return false;
    try {
        json j;
        f >> j;
        const std::string applied = shortSha(j.value("commit", std::string()));
        const int64_t ts = j.value("appliedAt", int64_t(0));
        // Guard for 10 minutes so even a misconfigured build can never trigger a restart loop
        if (applied == target && (unixNowSeconds() - ts) < 600) {
            return true;
        }
    } catch (...) {
    }
    return false;
}

void recordAppliedCommit(const std::string& commitSha) {
    try {
        json j;
        j["commit"] = shortSha(commitSha);
        j["appliedAt"] = unixNowSeconds();
        std::ofstream f(getLastAppliedMarkerPath(), std::ios::out | std::ios::trunc);
        f << j.dump(2);
    } catch (...) {
    }
}

std::map<std::string, std::string> makeGitHubApiHeaders(const std::string& token, bool octetStream = false) {
    std::map<std::string, std::string> h;
    h["Accept"] = octetStream ? "application/octet-stream" : "application/vnd.github+json";
    h["X-GitHub-Api-Version"] = "2022-11-28";
    if (!token.empty()) {
        h["Authorization"] = "Bearer " + token;
    }
    return h;
}

#ifdef _WIN32
std::wstring utf8ToWideLocal(const std::string& s) {
    if (s.empty()) return {};
    int len = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    std::wstring out(len, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), out.data(), len);
    return out;
}
#endif

} // namespace

std::string AutoUpdater::currentVersion() {
    return XCITED_APP_VERSION;
}

std::string AutoUpdater::currentCommit() {
    return shortSha(XCITED_GIT_SHA);
}

std::string AutoUpdater::defaultRepo() {
    return XCITED_UPDATE_REPO;
}

std::string AutoUpdater::platformAssetName() {
#ifdef _WIN32
    return "XcitedStream-windows-x64.exe";
#else
    return "XcitedStream-linux-x86_64.tar.gz";
#endif
}

void AutoUpdater::cleanupPreviousUpdate() {
    std::error_code ec;
    const std::string exePath = getCurrentExecutablePath();
#ifdef _WIN32
    if (!exePath.empty()) {
        std::filesystem::remove(std::filesystem::path(exePath + ".old"), ec);
        std::filesystem::remove(std::filesystem::path(exePath + ".new"), ec);
    }
#else
    const std::filesystem::path staging = std::filesystem::path(ConfigManager::getAppDataDir()) / "update_staging";
    std::filesystem::remove_all(staging, ec);
    if (!exePath.empty()) {
        const std::filesystem::path exeDir = std::filesystem::path(exePath).parent_path();
        std::filesystem::remove_all(exeDir / "lib.old", ec);
    }
#endif
}

std::string AutoUpdater::loadStoredToken() {
    std::string token;
    if (DpapiVault::loadSecret(getTokenVaultPath(), token)) {
        return trimCopy(token);
    }
    return {};
}

bool AutoUpdater::saveStoredToken(const std::string& token) {
    const std::string clean = trimCopy(token);
    if (clean.empty()) {
        DpapiVault::deleteSecret(getTokenVaultPath());
        return true;
    }
    return DpapiVault::saveSecret(getTokenVaultPath(), clean);
}

std::string AutoUpdater::resolveEffectiveToken() {
    const char* envGh = std::getenv("GITHUB_TOKEN");
    if (envGh && *envGh) return trimCopy(envGh);
    const char* envXc = std::getenv("XCITED_TOKEN");
    if (envXc && *envXc) return trimCopy(envXc);
    return loadStoredToken();
}

std::string AutoUpdater::computeFileSha256Hex(const std::string& filePath) {
    std::ifstream f(std::filesystem::path(filePath), std::ios::binary);
    if (!f.is_open()) return {};

    mbedtls_sha256_context ctx;
    mbedtls_sha256_init(&ctx);
    if (mbedtls_sha256_starts(&ctx, 0) != 0) {
        mbedtls_sha256_free(&ctx);
        return {};
    }

    std::array<unsigned char, 65536> buf{};
    while (f.good()) {
        f.read(reinterpret_cast<char*>(buf.data()), static_cast<std::streamsize>(buf.size()));
        const std::streamsize got = f.gcount();
        if (got > 0) {
            if (mbedtls_sha256_update(&ctx, buf.data(), static_cast<size_t>(got)) != 0) {
                mbedtls_sha256_free(&ctx);
                return {};
            }
        }
    }

    unsigned char digest[32]{};
    const int rc = mbedtls_sha256_finish(&ctx, digest);
    mbedtls_sha256_free(&ctx);
    if (rc != 0) return {};

    std::ostringstream oss;
    oss << std::hex << std::setfill('0');
    for (unsigned char b : digest) {
        oss << std::setw(2) << static_cast<unsigned int>(b);
    }
    return oss.str();
}

bool AutoUpdater::isDifferentCommit(const std::string& localCommit, const std::string& remoteCommit) {
    const std::string loc = shortSha(localCommit);
    const std::string rem = shortSha(remoteCommit);
    if (rem.empty()) return false;
    if (loc.empty() || loc == "dev" || loc == "local" || loc == "unknown") {
        // Local dev builds should not auto-overwrite unless explicitly triggered; still report available if remote is valid hex
        return true;
    }
    return loc != rem;
}

bool AutoUpdater::parseManifestJson(const std::string& jsonBody, bool isWindows, UpdateInfo& outInfo) {
    try {
        json j = json::parse(jsonBody);
        if (!j.is_object()) return false;
        outInfo.version = j.value("version", outInfo.version);
        outInfo.tag = j.value("tag", outInfo.tag);
        outInfo.commit = j.value("commit", outInfo.commit);
        outInfo.shortCommit = j.value("shortCommit", shortSha(outInfo.commit));
        if (outInfo.shortCommit.empty() && !outInfo.commit.empty()) {
            outInfo.shortCommit = shortSha(outInfo.commit);
        }
        outInfo.publishedAt = j.value("publishedAt", outInfo.publishedAt);
        if (isWindows) {
            const std::string a = j.value("windowsAsset", std::string());
            if (!a.empty()) outInfo.assetName = a;
            outInfo.expectedSha256 = toLowerCopy(j.value("windowsSha256", std::string()));
        } else {
            const std::string a = j.value("linuxAsset", std::string());
            if (!a.empty()) outInfo.assetName = a;
            outInfo.expectedSha256 = toLowerCopy(j.value("linuxSha256", std::string()));
        }
        return !outInfo.shortCommit.empty();
    } catch (...) {
        return false;
    }
}

UpdateCheckResult AutoUpdater::checkForUpdates(const std::string& repo, const std::string& token) {
    UpdateCheckResult result;
    const std::string targetRepo = repo.empty() ? defaultRepo() : repo;
    const std::string apiUrl = "https://api.github.com/repos/" + targetRepo + "/releases/latest";

    HttpClient http;
    const auto resp = http.get(apiUrl, makeGitHubApiHeaders(token, false), 15000, true);
    if (!resp.ok()) {
        if (resp.statusCode == 404) {
            result.error = token.empty()
                ? "Release not found (404). If the repo is private, add a GitHub token in Settings."
                : "No published GitHub release found yet (404).";
        } else if (resp.statusCode == 401 || resp.statusCode == 403) {
            result.error = "GitHub API auth/rate-limit error (HTTP " + std::to_string(resp.statusCode) + ").";
        } else {
            result.error = resp.error.empty()
                ? ("GitHub API returned HTTP " + std::to_string(resp.statusCode))
                : resp.error;
        }
        return result;
    }

    try {
        json rel = json::parse(resp.body);
        UpdateInfo info;
        info.tag = rel.value("tag_name", std::string());
        info.publishedAt = rel.value("published_at", std::string());
        info.version = currentVersion();
        info.assetName = platformAssetName();

        std::string manifestBrowserUrl;
        std::string manifestApiUrl;
        std::string assetBrowserUrl;
        std::string assetApiUrl;
        uint64_t assetSize = 0;

        if (rel.contains("assets") && rel["assets"].is_array()) {
            for (const auto& a : rel["assets"]) {
                if (!a.is_object()) continue;
                const std::string name = a.value("name", std::string());
                if (name == "update-manifest.json") {
                    manifestBrowserUrl = a.value("browser_download_url", std::string());
                    manifestApiUrl = a.value("url", std::string());
                } else if (name == info.assetName) {
                    assetBrowserUrl = a.value("browser_download_url", std::string());
                    assetApiUrl = a.value("url", std::string());
                    assetSize = a.value("size", uint64_t(0));
                }
            }
        }

        // Prefer update-manifest.json for exact commit SHA + SHA-256 checksums
        if (!manifestApiUrl.empty() || !manifestBrowserUrl.empty()) {
            const bool useApi = !token.empty() && !manifestApiUrl.empty();
            const std::string mUrl = useApi ? manifestApiUrl : manifestBrowserUrl;
            const auto mResp = http.get(mUrl, makeGitHubApiHeaders(token, useApi), 15000, true);
            if (mResp.ok()) {
#ifdef _WIN32
                parseManifestJson(mResp.body, true, info);
#else
                parseManifestJson(mResp.body, false, info);
#endif
            }
        }

        // Fallback if release doesn't include update-manifest.json yet (e.g. initial v1.0.0)
        if (info.shortCommit.empty()) {
            const std::string targetCommitish = rel.value("target_commitish", std::string());
            if (targetCommitish.size() >= 7 && targetCommitish != "main" && targetCommitish != "master") {
                info.commit = targetCommitish;
                info.shortCommit = shortSha(targetCommitish);
            } else if (!info.tag.empty()) {
                info.commit = info.tag;
                info.shortCommit = info.tag;
            }
        }

        if (assetBrowserUrl.empty() && assetApiUrl.empty()) {
            result.error = "Release '" + info.tag + "' is missing asset '" + info.assetName + "'.";
            return result;
        }

        if (!token.empty() && !assetApiUrl.empty()) {
            info.downloadUrl = assetApiUrl;
            info.useApiOctetStream = true;
        } else {
            info.downloadUrl = assetBrowserUrl;
            info.useApiOctetStream = false;
        }
        info.assetSizeBytes = assetSize;

        result.ok = true;
        result.info = info;

        // Determine whether this remote build is newer/different than our running binary
        const std::string localSha = currentCommit();
        if (info.shortCommit == info.tag && info.tag == ("v" + currentVersion())) {
            // Legacy tagged release without manifest matching our version
            result.updateAvailable = false;
        } else if (wasCommitRecentlyApplied(info.shortCommit)) {
            LOG_INFO("Updater", "Commit " + info.shortCommit + " was just applied; skipping re-apply.");
            result.updateAvailable = false;
        } else {
            result.updateAvailable = isDifferentCommit(localSha, info.shortCommit);
        }
        return result;
    } catch (const std::exception& ex) {
        result.error = std::string("Failed parsing GitHub release JSON: ") + ex.what();
        return result;
    }
}

bool AutoUpdater::downloadAndStage(
    const UpdateInfo& info,
    const std::string& token,
    std::string& outStagedPath,
    std::string& outError,
    bool& outCancelled,
    std::function<bool(uint64_t downloaded, uint64_t total)> progressCb)
{
    outCancelled = false;
    outError.clear();
    outStagedPath.clear();

    const std::string exePath = getCurrentExecutablePath();
    if (exePath.empty()) {
        outError = "Could not determine running executable path.";
        return false;
    }

#ifdef _WIN32
    const std::string downloadTarget = exePath + ".new";
#else
    const std::filesystem::path stagingDir = std::filesystem::path(ConfigManager::getAppDataDir()) / "update_staging";
    std::error_code ec;
    std::filesystem::remove_all(stagingDir, ec);
    std::filesystem::create_directories(stagingDir, ec);
    const std::string downloadTarget = (stagingDir / info.assetName).string();
#endif

    HttpClient http;
    const auto headers = info.useApiOctetStream
                             ? makeGitHubApiHeaders(token, true)
                             : std::map<std::string, std::string>{};

    LOG_INFO("Updater", "Downloading " + info.assetName + " (" + info.shortCommit + ")...");
    const auto dl = http.downloadToFile(info.downloadUrl, downloadTarget, headers, std::move(progressCb), 180000);
    if (dl.cancelled) {
        outCancelled = true;
        outError = "Update download cancelled.";
        return false;
    }
    if (!dl.ok()) {
        outError = "Download failed: " + dl.error;
        return false;
    }

    if (dl.bytesWritten < 100 * 1024) {
        std::error_code remEc;
        std::filesystem::remove(downloadTarget, remEc);
        outError = "Downloaded file is unexpectedly small (" + std::to_string(dl.bytesWritten) + " bytes).";
        return false;
    }

    // Verify magic bytes (PE 'MZ' on Windows, gzip 0x1F 0x8B on Linux)
    {
        std::ifstream f(std::filesystem::path(downloadTarget), std::ios::binary);
        unsigned char magic[2]{};
        f.read(reinterpret_cast<char*>(magic), 2);
#ifdef _WIN32
        if (f.gcount() != 2 || magic[0] != 'M' || magic[1] != 'Z') {
            std::error_code remEc;
            std::filesystem::remove(downloadTarget, remEc);
            outError = "Downloaded Windows binary failed PE header check.";
            return false;
        }
#else
        if (f.gcount() != 2 || magic[0] != 0x1F || magic[1] != 0x8B) {
            std::error_code remEc;
            std::filesystem::remove(downloadTarget, remEc);
            outError = "Downloaded Linux tarball failed gzip header check.";
            return false;
        }
#endif
    }

    // Verify SHA-256 checksum if provided by update-manifest.json
    if (!info.expectedSha256.empty()) {
        const std::string actualSha = computeFileSha256Hex(downloadTarget);
        if (actualSha.empty() || actualSha != toLowerCopy(info.expectedSha256)) {
            std::error_code remEc;
            std::filesystem::remove(downloadTarget, remEc);
            outError = "SHA-256 verification failed (expected " + info.expectedSha256.substr(0, 12) +
                       "..., got " + (actualSha.empty() ? "error" : actualSha.substr(0, 12)) + "...).";
            return false;
        }
        LOG_INFO("Updater", "SHA-256 verified OK: " + actualSha.substr(0, 16) + "...");
    }

#ifndef _WIN32
    // Extract tarball into stagingDir/extracted and verify XcitedStream binary is inside
    const std::filesystem::path extractDir = stagingDir / "extracted";
    std::filesystem::create_directories(extractDir, ec);
    const std::string cmd = "tar -xzf '" + downloadTarget + "' -C '" + extractDir.string() + "'";
    const int rc = std::system(cmd.c_str());
    if (rc != 0) {
        std::filesystem::remove_all(stagingDir, ec);
        outError = "Failed to extract SteamOS update archive (tar exit " + std::to_string(rc) + ").";
        return false;
    }

    std::filesystem::path payloadRoot = extractDir;
    if (!std::filesystem::exists(payloadRoot / "XcitedStream")) {
        for (const auto& entry : std::filesystem::directory_iterator(extractDir, ec)) {
            if (entry.is_directory() && std::filesystem::exists(entry.path() / "XcitedStream")) {
                payloadRoot = entry.path();
                break;
            }
        }
    }
    if (!std::filesystem::exists(payloadRoot / "XcitedStream")) {
        std::filesystem::remove_all(stagingDir, ec);
        outError = "Extracted update archive is missing XcitedStream binary.";
        return false;
    }
    outStagedPath = payloadRoot.string();
#else
    outStagedPath = downloadTarget;
#endif

    return true;
}

bool AutoUpdater::applyStagedUpdate(
    const std::string& stagedPath,
    const UpdateInfo& info,
    std::string& outError)
{
    outError.clear();
    const std::string exePath = getCurrentExecutablePath();
    if (exePath.empty()) {
        outError = "Could not determine running executable path.";
        return false;
    }

#ifdef _WIN32
    const std::wstring wCur = utf8ToWideLocal(exePath);
    const std::wstring wOld = utf8ToWideLocal(exePath + ".old");
    const std::wstring wNew = utf8ToWideLocal(stagedPath);

    DeleteFileW(wOld.c_str());

    if (!MoveFileExW(wCur.c_str(), wOld.c_str(), MOVEFILE_REPLACE_EXISTING)) {
        outError = "Failed to move current executable out of the way (Win32 error " +
                   std::to_string(GetLastError()) + ").";
        return false;
    }

    if (!MoveFileExW(wNew.c_str(), wCur.c_str(), MOVEFILE_REPLACE_EXISTING)) {
        const DWORD err = GetLastError();
        // Roll back immediately so the app is never left missing
        MoveFileExW(wOld.c_str(), wCur.c_str(), MOVEFILE_REPLACE_EXISTING);
        outError = "Failed to install new executable (Win32 error " + std::to_string(err) + "). Rolled back.";
        return false;
    }

    recordAppliedCommit(info.shortCommit);
    LOG_INFO("Updater", "Windows binary atomically replaced with commit " + info.shortCommit + ".");
    return true;
#else
    std::error_code ec;
    const std::filesystem::path installDir = std::filesystem::path(exePath).parent_path();
    const std::filesystem::path payloadRoot(stagedPath);

    if (!std::filesystem::exists(payloadRoot / "XcitedStream")) {
        outError = "Staged Linux payload missing XcitedStream executable.";
        return false;
    }

    // Swap lib/ safely (keeping old libs alive in memory for current process until execv)
    if (std::filesystem::exists(payloadRoot / "lib")) {
        const std::filesystem::path oldLib = installDir / "lib.old";
        std::filesystem::remove_all(oldLib, ec);
        if (std::filesystem::exists(installDir / "lib")) {
            std::filesystem::rename(installDir / "lib", oldLib, ec);
        }
        std::filesystem::copy(payloadRoot / "lib", installDir / "lib",
                              std::filesystem::copy_options::recursive |
                              std::filesystem::copy_options::overwrite_existing, ec);
        if (ec) {
            // Roll back lib/
            std::filesystem::remove_all(installDir / "lib", ec);
            if (std::filesystem::exists(oldLib)) {
                std::filesystem::rename(oldLib, installDir / "lib", ec);
            }
            outError = "Failed updating runtime libraries: " + ec.message();
            return false;
        }
    }

    // Update resources/ and scripts/ (never touches data/ or captures/)
    for (const char* sub : {"resources", "scripts"}) {
        if (std::filesystem::exists(payloadRoot / sub)) {
            std::filesystem::copy(payloadRoot / sub, installDir / sub,
                                  std::filesystem::copy_options::recursive |
                                  std::filesystem::copy_options::overwrite_existing, ec);
        }
    }

    if (std::filesystem::exists(payloadRoot / "XcitedStream.sh")) {
        std::filesystem::copy_file(payloadRoot / "XcitedStream.sh", installDir / "XcitedStream.sh",
                                   std::filesystem::copy_options::overwrite_existing, ec);
        ::chmod((installDir / "XcitedStream.sh").c_str(), 0755);
    }
    if (std::filesystem::exists(installDir / "scripts" / "install-steamos.sh")) {
        ::chmod((installDir / "scripts" / "install-steamos.sh").c_str(), 0755);
    }
    if (std::filesystem::exists(installDir / "scripts" / "add_to_steam.py")) {
        ::chmod((installDir / "scripts" / "add_to_steam.py").c_str(), 0755);
    }

    // Atomically replace ELF binary (copy to temp sibling in same filesystem, then rename over XcitedStream)
    const std::filesystem::path tmpBin = installDir / ".XcitedStream.new";
    std::filesystem::copy_file(payloadRoot / "XcitedStream", tmpBin,
                               std::filesystem::copy_options::overwrite_existing, ec);
    if (ec) {
        outError = "Failed staging new XcitedStream binary: " + ec.message();
        return false;
    }
    ::chmod(tmpBin.c_str(), 0755);

    std::filesystem::rename(tmpBin, installDir / "XcitedStream", ec);
    if (ec) {
        std::filesystem::remove(tmpBin, ec);
        outError = "Failed replacing XcitedStream binary: " + ec.message();
        return false;
    }

    recordAppliedCommit(info.shortCommit);
    LOG_INFO("Updater", "SteamOS/Linux bundle atomically updated to commit " + info.shortCommit + ".");
    return true;
#endif
}

#ifdef _WIN32
bool AutoUpdater::relaunchWindows() {
    const std::string exePath = getCurrentExecutablePath();
    if (exePath.empty()) return false;
    const std::wstring wExe = utf8ToWideLocal(exePath);
    const std::wstring wWorkDir = utf8ToWideLocal(std::filesystem::path(exePath).parent_path().string());

    std::wstring cmdLine = L"\"" + wExe + L"\"";
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(wExe.c_str(), cmdLine.data(), nullptr, nullptr, FALSE,
                        CREATE_NEW_PROCESS_GROUP, nullptr, wWorkDir.c_str(), &si, &pi)) {
        LOG_ERROR("Updater", "CreateProcessW relaunch failed (" + std::to_string(GetLastError()) + ")");
        return false;
    }
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return true;
}
#else
bool AutoUpdater::relaunchLinux(int argc, char** argv) {
    const std::string exePath = getCurrentExecutablePath();
    if (exePath.empty()) return false;

    const std::filesystem::path installDir = std::filesystem::path(exePath).parent_path();
    const std::filesystem::path wrapperSh = installDir / "XcitedStream.sh";
    const std::string target = std::filesystem::exists(wrapperSh) ? wrapperSh.string() : exePath;

    std::vector<char*> newArgv;
    newArgv.push_back(const_cast<char*>(target.c_str()));
    for (int i = 1; i < argc; ++i) {
        if (argv && argv[i]) {
            newArgv.push_back(argv[i]);
        }
    }
    newArgv.push_back(nullptr);

    LOG_INFO("Updater", "Exec-relaunching updated client in-place: " + target);
    ::execv(target.c_str(), newArgv.data());
    // Only returns on error
    LOG_ERROR("Updater", "execv failed for " + target);
    return false;
}
#endif

} // namespace xcited
