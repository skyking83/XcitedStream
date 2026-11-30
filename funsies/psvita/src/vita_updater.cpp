#include "vita_updater.h"
#include "vita_net_init.h"
#include "core/http_client.h"
#include "core/logger.h"

#include <psp2/appmgr.h>
#include <psp2/io/fcntl.h>
#include <psp2/io/stat.h>

#include <nlohmann/json.hpp>
#include <openssl/sha.h>
#include <zlib.h>

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <vector>

#ifndef XCITED_VITA_GIT_SHA
#define XCITED_VITA_GIT_SHA "dev"
#endif

namespace xcited::vita {

namespace {

constexpr const char* kReleaseApiUrl =
    "https://api.github.com/repos/skyking83/XcitedStream/releases/tags/vita-latest";
constexpr const char* kTempVpkPath = "ux0:data/XcitedStream/update.vpk";
constexpr const char* kAppInstallDir = "ux0:app/XCIT00001";

inline uint16_t readLE16(const uint8_t* p) {
    return static_cast<uint16_t>(p[0] | (static_cast<uint16_t>(p[1]) << 8));
}
inline uint32_t readLE32(const uint8_t* p) {
    return static_cast<uint32_t>(p[0]) |
           (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) |
           (static_cast<uint32_t>(p[3]) << 24);
}

std::string toLower(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return s;
}

std::string computeFileSha256(const char* path) {
    FILE* fp = std::fopen(path, "rb");
    if (!fp) return {};
    SHA256_CTX ctx;
    SHA256_Init(&ctx);
    uint8_t buf[16384];
    size_t n = 0;
    while ((n = std::fread(buf, 1, sizeof(buf), fp)) > 0) {
        SHA256_Update(&ctx, buf, n);
    }
    std::fclose(fp);
    uint8_t digest[SHA256_DIGEST_LENGTH];
    SHA256_Final(digest, &ctx);
    char hex[65];
    for (int i = 0; i < SHA256_DIGEST_LENGTH; ++i) {
        std::snprintf(hex + i * 2, 3, "%02x", digest[i]);
    }
    hex[64] = '\0';
    return std::string(hex);
}

bool writeFileAtomic(const std::string& destPath, const uint8_t* data, size_t size) {
    const std::string tmpPath = destPath + ".new";
    SceUID fd = sceIoOpen(tmpPath.c_str(), SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0777);
    if (fd < 0) {
        LOG_ERROR("VitaUpdate", "sceIoOpen failed for " + tmpPath + " (" + std::to_string(fd) + ")");
        return false;
    }
    size_t written = 0;
    while (written < size) {
        const size_t chunk = std::min<size_t>(size - written, 65536);
        const int w = sceIoWrite(fd, data + written, static_cast<SceSize>(chunk));
        if (w <= 0) {
            sceIoClose(fd);
            sceIoRemove(tmpPath.c_str());
            return false;
        }
        written += static_cast<size_t>(w);
    }
    sceIoClose(fd);

    sceIoRemove(destPath.c_str());
    const int rn = sceIoRename(tmpPath.c_str(), destPath.c_str());
    if (rn < 0) {
        LOG_ERROR("VitaUpdate", "sceIoRename failed for " + destPath + " (" + std::to_string(rn) + ")");
        return false;
    }
    return true;
}

// Minimal zero-dependency ZIP (VPK) extractor using zlib raw inflate (supports stored & deflate)
bool extractVpkToAppDir(const char* vpkPath, std::string& outErr) {
    FILE* fp = std::fopen(vpkPath, "rb");
    if (!fp) {
        outErr = "Failed to open downloaded VPK.";
        return false;
    }
    std::fseek(fp, 0, SEEK_END);
    const long fsize = std::ftell(fp);
    std::fseek(fp, 0, SEEK_SET);
    if (fsize <= 22 || fsize > 16 * 1024 * 1024) {
        std::fclose(fp);
        outErr = "Invalid VPK size.";
        return false;
    }

    std::vector<uint8_t> zip(static_cast<size_t>(fsize));
    if (std::fread(zip.data(), 1, zip.size(), fp) != zip.size()) {
        std::fclose(fp);
        outErr = "Failed reading VPK into memory.";
        return false;
    }
    std::fclose(fp);

    // Find End-of-Central-Directory (0x06054b50)
    size_t eocd = std::string::npos;
    const size_t minOff = (zip.size() > 65557) ? (zip.size() - 65557) : 0;
    for (size_t i = zip.size() - 22; i >= minOff; --i) {
        if (readLE32(zip.data() + i) == 0x06054B50u) {
            eocd = i;
            break;
        }
        if (i == 0) break;
    }
    if (eocd == std::string::npos) {
        outErr = "Corrupt VPK (missing ZIP EOCD).";
        return false;
    }

    const uint16_t numEntries = readLE16(zip.data() + eocd + 10);
    const uint32_t cdOffset = readLE32(zip.data() + eocd + 16);
    if (cdOffset >= zip.size()) {
        outErr = "Corrupt VPK central directory.";
        return false;
    }

    bool updatedEboot = false;
    size_t pos = cdOffset;
    for (uint16_t e = 0; e < numEntries && pos + 46 <= zip.size(); ++e) {
        if (readLE32(zip.data() + pos) != 0x02014B50u) break;
        const uint16_t method = readLE16(zip.data() + pos + 10);
        const uint32_t compSize = readLE32(zip.data() + pos + 20);
        const uint32_t uncompSize = readLE32(zip.data() + pos + 24);
        const uint16_t nameLen = readLE16(zip.data() + pos + 28);
        const uint16_t extraLen = readLE16(zip.data() + pos + 30);
        const uint16_t commLen = readLE16(zip.data() + pos + 32);
        const uint32_t localOff = readLE32(zip.data() + pos + 42);

        if (pos + 46 + nameLen > zip.size()) break;
        const std::string name(reinterpret_cast<const char*>(zip.data() + pos + 46), nameLen);
        pos += 46 + nameLen + extraLen + commLen;

        // Only update eboot.bin & cacert.pem inside ux0:app/XCIT00001/ (preserve param.sfo/LiveArea safely)
        if (name != "eboot.bin" && name != "cacert.pem") continue;

        if (localOff + 30 > zip.size() || readLE32(zip.data() + localOff) != 0x04034B50u) {
            outErr = "Bad local ZIP header for " + name;
            return false;
        }
        const uint16_t lNameLen = readLE16(zip.data() + localOff + 26);
        const uint16_t lExtraLen = readLE16(zip.data() + localOff + 28);
        const size_t dataOff = localOff + 30 + lNameLen + lExtraLen;
        if (dataOff + compSize > zip.size()) {
            outErr = "Truncated ZIP entry for " + name;
            return false;
        }

        std::vector<uint8_t> outBuf(uncompSize);
        if (method == 0) {
            if (compSize != uncompSize) {
                outErr = "Stored size mismatch for " + name;
                return false;
            }
            std::memcpy(outBuf.data(), zip.data() + dataOff, uncompSize);
        } else if (method == 8) {
            z_stream zs{};
            zs.next_in = const_cast<Bytef*>(zip.data() + dataOff);
            zs.avail_in = static_cast<uInt>(compSize);
            zs.next_out = outBuf.data();
            zs.avail_out = static_cast<uInt>(uncompSize);
            if (inflateInit2(&zs, -MAX_WBITS) != Z_OK) {
                outErr = "zlib inflateInit2 failed for " + name;
                return false;
            }
            const int rc = inflate(&zs, Z_FINISH);
            inflateEnd(&zs);
            if (rc != Z_STREAM_END || zs.total_out != uncompSize) {
                outErr = "zlib inflate failed for " + name;
                return false;
            }
        } else {
            outErr = "Unsupported ZIP compression method for " + name;
            return false;
        }

        const std::string destPath = std::string(kAppInstallDir) + "/" + name;
        if (!writeFileAtomic(destPath, outBuf.data(), outBuf.size())) {
            outErr = "Failed writing " + destPath;
            return false;
        }
        LOG_INFO("VitaUpdate", "Updated " + destPath + " (" + std::to_string(outBuf.size()) + " bytes)");
        if (name == "eboot.bin") updatedEboot = true;
    }

    if (!updatedEboot) {
        outErr = "VPK did not contain eboot.bin.";
        return false;
    }
    return true;
}

std::string extractShaFromBody(const std::string& body) {
    // Matches "commit `<40-hex>`" in funsies-vita.yml release body
    const std::string needle = "commit `";
    const size_t p = body.find(needle);
    if (p == std::string::npos) return {};
    const size_t start = p + needle.size();
    const size_t end = body.find('`', start);
    if (end == std::string::npos || end - start < 7) return {};
    return body.substr(start, 7);
}

} // namespace

VitaSelfUpdater::VitaSelfUpdater() {
    status_.localSha = XCITED_VITA_GIT_SHA;
    status_.message = "Build " + status_.localSha;
}

VitaSelfUpdater::~VitaSelfUpdater() {
    worker_.join();
}

VitaUpdateStatus VitaSelfUpdater::status() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return status_;
}

void VitaSelfUpdater::checkForUpdateAsync() {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (status_.checking || status_.installing) return;
        status_.checking = true;
        status_.message = "Checking GitHub vita-latest...";
    }
    worker_.start("XcitedUpdChk", [this]() { runCheck(); }, 512 * 1024);
}

void VitaSelfUpdater::installUpdateAsync() {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (status_.checking || status_.installing || status_.downloadUrl.empty()) return;
        status_.installing = true;
        status_.downloadPct = 0.0f;
        status_.message = "Downloading XcitedStream-vita.vpk...";
    }
    worker_.start("XcitedUpdInst", [this]() { runInstall(); }, 512 * 1024);
}

void VitaSelfUpdater::rebootIntoNewVersion() {
    LOG_INFO("VitaUpdate", "Hot-rebooting into updated app0:eboot.bin...");
    sceAppMgrLoadExec("app0:eboot.bin", nullptr, nullptr);
}

void VitaSelfUpdater::runCheck() {
    HttpClient http;
    const auto resp = http.get(kReleaseApiUrl, {{"Accept", "application/vnd.github+json"}}, 12000, true);
    if (!resp.ok()) {
        std::lock_guard<std::mutex> lock(mutex_);
        status_.checking = false;
        status_.message = "Update check failed (" + (resp.error.empty() ? std::to_string(resp.statusCode) : resp.error) + ")";
        return;
    }

    try {
        const auto j = nlohmann::json::parse(resp.body);
        const std::string body = j.value("body", "");
        const std::string remoteSha = extractShaFromBody(body);

        std::string vpkUrl;
        std::string shaUrl;
        if (j.contains("assets") && j["assets"].is_array()) {
            for (const auto& a : j["assets"]) {
                const std::string name = a.value("name", "");
                const std::string dl = a.value("browser_download_url", "");
                if (name == "XcitedStream-vita.vpk") vpkUrl = dl;
                else if (name == "SHA256SUMS.txt") shaUrl = dl;
            }
        }

        std::string expectedSha;
        if (!shaUrl.empty()) {
            const auto shaResp = http.get(shaUrl, {}, 10000, true);
            if (shaResp.ok()) {
                const size_t sp = shaResp.body.find(' ');
                if (sp != std::string::npos && sp == 64) {
                    expectedSha = toLower(shaResp.body.substr(0, 64));
                }
            }
        }

        std::lock_guard<std::mutex> lock(mutex_);
        status_.checking = false;
        status_.remoteSha = remoteSha;
        status_.downloadUrl = vpkUrl;
        status_.expectedSha256 = expectedSha;

        const bool newer = !remoteSha.empty() && !vpkUrl.empty() &&
                           toLower(remoteSha) != toLower(status_.localSha);
        status_.updateAvailable = newer;
        if (newer) {
            status_.message = "Update available (" + status_.localSha + " -> " + remoteSha + ")!";
            LOG_INFO("VitaUpdate", status_.message);
        } else {
            status_.message = "Up to date (" + status_.localSha + ")";
        }
    } catch (const std::exception& e) {
        std::lock_guard<std::mutex> lock(mutex_);
        status_.checking = false;
        status_.message = std::string("Update parse error: ") + e.what();
    }
}

void VitaSelfUpdater::runInstall() {
    ensureDataDir();
    std::string url;
    std::string expectedSha;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        url = status_.downloadUrl;
        expectedSha = status_.expectedSha256;
    }

    HttpClient http;
    const auto dl = http.downloadToFile(
        url, kTempVpkPath, {},
        [this](uint64_t got, uint64_t total) -> bool {
            std::lock_guard<std::mutex> lock(mutex_);
            if (total > 0) {
                status_.downloadPct = std::clamp(100.0f * static_cast<float>(got) / static_cast<float>(total), 0.0f, 100.0f);
                char msg[96];
                std::snprintf(msg, sizeof(msg), "Downloading update: %.0f%% (%.2f MB)",
                              status_.downloadPct, static_cast<double>(got) / (1024.0 * 1024.0));
                status_.message = msg;
            }
            return true;
        },
        120000);

    if (!dl.ok()) {
        std::lock_guard<std::mutex> lock(mutex_);
        status_.installing = false;
        status_.message = "Download failed: " + dl.error;
        LOG_ERROR("VitaUpdate", status_.message);
        return;
    }

    {
        std::lock_guard<std::mutex> lock(mutex_);
        status_.message = "Verifying SHA-256 checksum...";
    }
    const std::string actualSha = computeFileSha256(kTempVpkPath);
    if (!expectedSha.empty() && actualSha != expectedSha) {
        sceIoRemove(kTempVpkPath);
        std::lock_guard<std::mutex> lock(mutex_);
        status_.installing = false;
        status_.message = "SHA-256 mismatch! Update aborted.";
        LOG_ERROR("VitaUpdate", "SHA-256 mismatch: expected " + expectedSha + " got " + actualSha);
        return;
    }

    {
        std::lock_guard<std::mutex> lock(mutex_);
        status_.message = "Extracting new eboot.bin to ux0:app/XCIT00001/...";
    }
    std::string extErr;
    const bool ok = extractVpkToAppDir(kTempVpkPath, extErr);
    sceIoRemove(kTempVpkPath);

    if (!ok) {
        std::lock_guard<std::mutex> lock(mutex_);
        status_.installing = false;
        status_.message = "Install failed: " + extErr;
        LOG_ERROR("VitaUpdate", status_.message);
        return;
    }

    {
        std::lock_guard<std::mutex> lock(mutex_);
        status_.installing = false;
        status_.updateAvailable = false;
        status_.readyToReboot = true;
        status_.message = "Update installed! Relaunching...";
    }
    LOG_INFO("VitaUpdate", "Update applied successfully; relaunching...");
    sceKernelDelayThread(800 * 1000);
    rebootIntoNewVersion();
}

} // namespace xcited::vita
