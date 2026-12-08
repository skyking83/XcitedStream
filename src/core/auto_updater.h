#pragma once

#include <cstdint>
#include <functional>
#include <string>

namespace xcited {

enum class UpdateTarget {
    WindowsX64,
    LinuxTarGz,
    LinuxAppImage,
    LinuxArm64TarGz,
    LinuxArm64AppImage,
    MacOsArm64,
    MacOsX64,
    AndroidArm64Apk,
};

enum class UpdatePhase {
    Idle,
    Checking,
    UpToDate,
    Available,
    Downloading,
    Verifying,
    Applying,
    ReadyToRestart,
    Error,
};

struct UpdateInfo {
    std::string version;          // e.g. "1.0.0"
    std::string tag;              // e.g. "latest" or "v1.0.0"
    std::string commit;           // Full or short commit SHA
    std::string shortCommit;      // 7-char short SHA
    std::string publishedAt;      // ISO8601 UTC string
    std::string assetName;        // Platform asset filename
    std::string downloadUrl;      // Public browser_download_url or private API asset url
    bool useApiOctetStream = false;
    uint64_t assetSizeBytes = 0;
    std::string expectedSha256;   // Optional lowercase hex SHA-256 from update-manifest.json
};

struct UpdateStatus {
    UpdatePhase phase = UpdatePhase::Idle;
    UpdateInfo available;
    uint64_t downloadedBytes = 0;
    uint64_t totalBytes = 0;
    std::string statusText;
    std::string errorText;
    bool dismissed = false;
};

struct UpdateCheckResult {
    bool ok = false;
    bool updateAvailable = false;
    UpdateInfo info;
    std::string error;
};

class AutoUpdater {
public:
    static std::string currentVersion();
    static std::string currentCommit();
    static std::string defaultRepo();
    static UpdateTarget currentTarget();
    static std::string assetNameForTarget(UpdateTarget target);
    static std::string platformAssetName();

    // Deletes leftover .old executable/app bundle or temporary update_staging directory
    static void cleanupPreviousUpdate();

    // Encrypted GitHub PAT storage (uses DpapiVault -> github.vault; also honors GITHUB_TOKEN / XCITED_TOKEN env)
    static std::string loadStoredToken();
    static bool saveStoredToken(const std::string& token);
    static std::string resolveEffectiveToken();

    // Computes lowercase hex SHA-256 digest of a file using MbedTLS
    static std::string computeFileSha256Hex(const std::string& filePath);

    // Pure comparison helper (exposed for unit tests)
    static bool isDifferentCommit(const std::string& localCommit, const std::string& remoteCommit);

    // Pure manifest parser helper (exposed for unit tests)
    static bool parseManifestJson(const std::string& jsonBody, UpdateTarget target, UpdateInfo& outInfo);

    // Queries GitHub Releases API (supports both public and private repos with Bearer token)
    static UpdateCheckResult checkForUpdates(const std::string& repo, const std::string& token = "");

    // Downloads & SHA-256 verifies the release asset to staging path.
    // Returns true on success and sets outStagedPath. Returning false from progressCb cancels.
    static bool downloadAndStage(
        const UpdateInfo& info,
        const std::string& token,
        std::string& outStagedPath,
        std::string& outError,
        bool& outCancelled,
        std::function<bool(uint64_t downloaded, uint64_t total)> progressCb = nullptr);

    // Atomically replaces the current executable / bundle / AppImage / .app on disk while preserving user data.
    // After returning true, the caller should shut down media/window cleanly and call relaunch().
    static bool applyStagedUpdate(
        const std::string& stagedPath,
        const UpdateInfo& info,
        std::string& outError);

    // Relaunches the updated application cleanly (Windows: CreateProcessW; Linux/SteamOS: execv; macOS: open -n / execv)
#ifdef _WIN32
    static bool relaunchWindows();
#else
    static bool relaunchLinux(int argc, char** argv);
#endif
};

} // namespace xcited
