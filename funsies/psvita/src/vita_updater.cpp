#include "vita_updater.h"
#include "vita_net_init.h"
#include "core/http_client.h"
#include "core/logger.h"

#include <psp2/appmgr.h>
#include <psp2/io/dirent.h>
#include <psp2/io/fcntl.h>
#include <psp2/io/stat.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/threadmgr.h>
#include <psp2/promoterutil.h>
#include <psp2/sysmodule.h>

#include <nlohmann/json.hpp>
#include <openssl/sha.h>
#include <zlib.h>

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <functional>
#include <vector>

#ifndef XCITED_VITA_GIT_SHA
#define XCITED_VITA_GIT_SHA "dev"
#endif

namespace xcited::vita {

namespace {

constexpr const char* kReleaseApiUrl =
    "https://api.github.com/repos/skyking83/XcitedStream/releases/tags/vita-latest";
constexpr const char* kTempVpkPath      = "ux0:data/XcitedStream/update.vpk";
constexpr const char* kFallbackVpkPath  = "ux0:/XcitedStream-vita.vpk";
constexpr const char* kUpdatePkgDir     = "ux0:data/XcitedStream/update_pkg";
constexpr const char* kUpdaterPkgDir    = "ux0:data/XcitedStream/updater_pkg";
constexpr const char* kCleanupFlagPath  = "ux0:data/XcitedStream/cleanup_updater.flag";
constexpr const char* kUpdaterTitleId   = "XCITUPD01";

// Standard PS Vita homebrew fake-PKG head.bin template (1072 bytes, same format as VitaShell / VitaDB)
alignas(16) constexpr uint8_t kHeadBinTemplate[1072] = {
    0x7f, 0x50, 0x4b, 0x47, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x02, 0x80, 0x00, 0x00, 0x00, 0x0b,
    0x00, 0x00, 0x01, 0x90, 0x00, 0x00, 0x00, 0x03, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0x90, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x0a, 0x90, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x03, 0x10,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0xa6, 0x89, 0x94, 0x38, 0x19, 0xf2, 0xdd, 0x05, 0x87, 0x94, 0xb0, 0xb6, 0x7f, 0xc9, 0x30, 0x76,
    0xdc, 0x2f, 0x22, 0xf2, 0x25, 0x40, 0xc6, 0xdf, 0x94, 0xcb, 0xb7, 0x78, 0xf8, 0xa2, 0x54, 0x95,
    0x8c, 0xe6, 0xfd, 0x74, 0x81, 0x0c, 0xf7, 0x9d, 0x47, 0xb2, 0x86, 0x60, 0x3c, 0x2e, 0x00, 0xbb,
    0xa2, 0x07, 0x59, 0x51, 0xe7, 0x95, 0xa4, 0xed, 0x83, 0x50, 0x35, 0xbc, 0x65, 0x63, 0xfe, 0x70,
    0x8b, 0xab, 0x0c, 0x49, 0x73, 0x9d, 0xa3, 0xc9, 0x1f, 0x74, 0x48, 0x22, 0x70, 0x93, 0xfc, 0xe9,
    0x40, 0xca, 0x74, 0x97, 0xba, 0xf1, 0xde, 0x1c, 0xaa, 0x67, 0xb7, 0x41, 0x78, 0xd7, 0x15, 0x68,
    0x7f, 0x65, 0x78, 0x74, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x40, 0x00, 0x00, 0x01, 0x80,
    0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x04, 0x10, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x0d, 0xe0,
    0x00, 0x00, 0x00, 0x00, 0xc0, 0x00, 0x00, 0x02, 0x00, 0x00, 0x04, 0x20, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
    0x0a, 0xa2, 0xcb, 0x21, 0x8b, 0x37, 0x06, 0x2d, 0x3e, 0x05, 0xfa, 0x11, 0x72, 0x72, 0x88, 0x85,
    0xc9, 0x7b, 0x03, 0x99, 0xa0, 0x70, 0x9c, 0xf8, 0xcf, 0x9d, 0x41, 0x01, 0xd6, 0x17, 0x9f, 0xd3,
    0x57, 0x79, 0x67, 0xf9, 0xb6, 0xf8, 0x56, 0x3d, 0xca, 0xfc, 0xa1, 0x98, 0xe2, 0xc7, 0xcf, 0xd6,
    0x2e, 0x1b, 0xd6, 0x1b, 0xbe, 0x6f, 0xc1, 0x92, 0xbe, 0xe0, 0xb3, 0xc2, 0xe5, 0x65, 0x5a, 0x45,
    0xd9, 0x88, 0xb4, 0x97, 0x5e, 0x16, 0x31, 0x3d, 0xa2, 0x3e, 0x16, 0xae, 0xd4, 0xb7, 0xd5, 0x36,
    0xe3, 0xac, 0x80, 0x8f, 0x18, 0xfe, 0xad, 0x1a, 0x85, 0x20, 0xce, 0xee, 0xda, 0x5d, 0xb7, 0x95,
    0x46, 0x34, 0xcc, 0x49, 0x52, 0x09, 0xf6, 0xeb, 0xa5, 0x0a, 0xe5, 0x7c, 0xb5, 0x7f, 0xaf, 0x6f,
    0x4c, 0x06, 0x8c, 0xe4, 0xd8, 0x5a, 0x03, 0xaf, 0x92, 0x4e, 0x95, 0x5b, 0xbc, 0xe0, 0xc2, 0xac,
    0xff, 0x12, 0x95, 0x31, 0x92, 0xad, 0x06, 0xe8, 0x17, 0x2c, 0xb1, 0xdc, 0x36, 0xa4, 0xc3, 0x9b,
    0xe2, 0x3e, 0x2b, 0xec, 0x65, 0x53, 0xeb, 0x58, 0x84, 0x49, 0x09, 0x0b, 0xf4, 0xc6, 0xb4, 0x02,
    0x70, 0xf3, 0x64, 0x58, 0x75, 0x14, 0x00, 0xf8, 0x68, 0x88, 0x46, 0x7e, 0x5c, 0xbc, 0xbe, 0x8b,
    0x5f, 0xac, 0xe0, 0xe4, 0xa6, 0xf5, 0x77, 0xdd, 0xd9, 0xe5, 0xaf, 0x05, 0xf0, 0x5d, 0xae, 0x22,
    0x7f, 0xb4, 0xd1, 0x1c, 0x7f, 0xcc, 0x3e, 0x98, 0x55, 0xb9, 0x69, 0xd2, 0xd2, 0x10, 0x55, 0x45,
    0x4b, 0x3c, 0x95, 0x70, 0xb7, 0xc3, 0xdb, 0xfe, 0x23, 0xaf, 0xcd, 0x27, 0xa2, 0xd3, 0xac, 0x8c,
    0x11, 0x09, 0xbf, 0xf6, 0xb2, 0x01, 0x62, 0x09, 0xc1, 0xda, 0xfd, 0xa7, 0x47, 0xa9, 0x48, 0xf4,
    0x46, 0x26, 0x06, 0xf2, 0x76, 0x4d, 0xfe, 0x6f, 0x3f, 0x10, 0xb0, 0x1c, 0x1a, 0xde, 0x73, 0x8b,
    0x14, 0x73, 0x3c, 0x39, 0xb6, 0xc6, 0x1b, 0xa1, 0x65, 0x99, 0xb8, 0x33, 0xac, 0xb8, 0x16, 0xb4,
    0xe6, 0xa5, 0xec, 0x02, 0x0b, 0x5b, 0x70, 0x23, 0xeb, 0x24, 0x1a, 0xf7, 0x8c, 0xda, 0x55, 0x96,
    0xdd, 0x4b, 0x1c, 0x85, 0x83, 0x49, 0x01, 0xb2, 0x39, 0xbc, 0x31, 0x3b, 0xe8, 0xf1, 0x5a, 0x49,
    0xcc, 0xcf, 0x0f, 0x85, 0x5f, 0x54, 0x79, 0xe8, 0x31, 0x8d, 0x57, 0x1b, 0xb1, 0xc2, 0x93, 0x87,
    0xe2, 0xe6, 0x56, 0xcf, 0x92, 0x51, 0xfc, 0x49, 0x94, 0xcd, 0xb5, 0x04, 0x1b, 0x04, 0x47, 0xf7,
    0xb4, 0xd2, 0x67, 0x31, 0x54, 0xf0, 0xad, 0x3a, 0xd4, 0x25, 0x8c, 0xed, 0xe9, 0x9b, 0x12, 0xfc,
    0x47, 0x1c, 0xfc, 0x6e, 0x81, 0x29, 0x8b, 0x39, 0xab, 0xbb, 0xf0, 0x35, 0x00, 0x87, 0x88, 0x87,
    0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x04, 0x00, 0x00, 0x00, 0x02, 0x00, 0x00, 0x00, 0x02,
    0x00, 0x00, 0x00, 0x04, 0x00, 0x00, 0x00, 0x15, 0x00, 0x00, 0x00, 0x03, 0x00, 0x00, 0x00, 0x04,
    0x00, 0x00, 0x00, 0x0e, 0x00, 0x00, 0x00, 0x04, 0x00, 0x00, 0x00, 0x08, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x01, 0x90, 0x00, 0x00, 0x00, 0x00, 0x05, 0x00, 0x00, 0x00, 0x04, 0x19, 0x67, 0x01, 0x00,
    0x00, 0x00, 0x00, 0x08, 0x00, 0x00, 0x00, 0x08, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x09, 0x00, 0x00, 0x00, 0x08, 0x00, 0x00, 0x00, 0x00, 0x00, 0x24, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x0d, 0x00, 0x00, 0x00, 0x28, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0xb0,
    0x1a, 0x92, 0x07, 0x04, 0x61, 0x0c, 0x9d, 0x14, 0x55, 0x8e, 0x17, 0x74, 0xb6, 0x44, 0xd2, 0x5c,
    0x93, 0xf3, 0xc1, 0x58, 0x0f, 0x91, 0x22, 0x2f, 0xfd, 0xb4, 0x42, 0xaa, 0x64, 0xfc, 0x8a, 0xd0,
    0x00, 0x00, 0x00, 0x0f, 0x00, 0x00, 0x00, 0x48, 0x00, 0x00, 0x05, 0x90, 0x00, 0x00, 0x03, 0x20,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0x01, 0x01, 0x01,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0xbe, 0x9a, 0x07, 0x26, 0x1a, 0x91, 0xd6, 0x35, 0x93, 0xcd, 0x59, 0xf4, 0x13, 0x23, 0x34, 0x05,
    0x5b, 0xc4, 0xf5, 0xc3, 0x31, 0xf3, 0xf9, 0xf1, 0x7e, 0xdb, 0x7f, 0x53, 0x0f, 0x1a, 0x0a, 0x79,
    0x00, 0x00, 0x00, 0x10, 0x00, 0x00, 0x00, 0x38, 0x00, 0x00, 0x0a, 0x30, 0x00, 0x00, 0x00, 0x60,
    0xc2, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0xc3, 0x2a, 0xa0, 0xf7, 0x3a, 0x41, 0x84, 0x7c, 0xb8, 0x66, 0x43, 0x7b, 0xca, 0xcd, 0x68, 0x5e,
    0x44, 0xab, 0xd9, 0x85, 0xc9, 0x6b, 0xad, 0x33, 0xa9, 0xbc, 0x88, 0xc6, 0x75, 0xc5, 0x23, 0x9e,
    0x00, 0x00, 0x00, 0x11, 0x00, 0x00, 0x00, 0x28, 0x01, 0x72, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x7a, 0xfe, 0xf5, 0x79, 0x30, 0xaf, 0x76, 0xe0, 0x46, 0xfc, 0x75, 0xdf, 0x08, 0x4e, 0xb8, 0x45,
    0x3d, 0x4f, 0xcb, 0xf4, 0x3d, 0x9b, 0xfa, 0x5f, 0x61, 0x99, 0x6a, 0xde, 0x9c, 0x2e, 0x1a, 0x9c,
    0x19, 0x15, 0x10, 0x1d, 0x71, 0xe6, 0xc0, 0x5a, 0x84, 0x3d, 0x20, 0xe8, 0xae, 0x1e, 0x1c, 0x71,
    0x94, 0xee, 0xbc, 0x73, 0x4d, 0x2c, 0x46, 0xbf, 0x3c, 0xf3, 0x5b, 0x30, 0x3a, 0xc3, 0x18, 0x20,
    0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
    0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
};

struct SfoHeader {
    uint32_t magic;
    uint32_t version;
    uint32_t keyTableOffset;
    uint32_t dataTableOffset;
    uint32_t indexTableEntries;
};

struct SfoEntry {
    uint16_t keyOffset;
    uint16_t paramFmt;
    uint32_t paramLen;
    uint32_t paramMaxLen;
    uint32_t dataOffset;
};

inline uint16_t readLE16(const uint8_t* p) {
    return static_cast<uint16_t>(p[0] | (static_cast<uint16_t>(p[1]) << 8));
}
inline uint32_t readLE32(const uint8_t* p) {
    return static_cast<uint32_t>(p[0]) |
           (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) |
           (static_cast<uint32_t>(p[3]) << 24);
}
inline uint32_t readBE32(const uint8_t* p) {
    return (static_cast<uint32_t>(p[0]) << 24) |
           (static_cast<uint32_t>(p[1]) << 16) |
           (static_cast<uint32_t>(p[2]) << 8) |
           static_cast<uint32_t>(p[3]);
}

std::string toLower(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return s;
}

void ensureParentDirs(const std::string& filePath) {
    size_t pos = filePath.find(':');
    pos = (pos == std::string::npos) ? 0 : (pos + 1);
    while (pos < filePath.size()) {
        const size_t slash = filePath.find('/', pos);
        if (slash == std::string::npos) break;
        if (slash > 0) {
            sceIoMkdir(filePath.substr(0, slash).c_str(), 0777);
        }
        pos = slash + 1;
    }
}

void removeRecursive(const std::string& path) {
    SceUID dfd = sceIoDopen(path.c_str());
    if (dfd >= 0) {
        SceIoDirent ent{};
        while (sceIoDread(dfd, &ent) > 0) {
            if (std::strcmp(ent.d_name, ".") == 0 || std::strcmp(ent.d_name, "..") == 0) continue;
            const std::string child = path + "/" + ent.d_name;
            if (SCE_S_ISDIR(ent.d_stat.st_mode)) {
                removeRecursive(child);
            } else {
                sceIoRemove(child.c_str());
            }
        }
        sceIoDclose(dfd);
        sceIoRmdir(path.c_str());
    } else {
        sceIoRemove(path.c_str());
    }
}

bool writeAllFile(const std::string& destPath, const uint8_t* data, size_t size) {
    ensureParentDirs(destPath);
    SceUID fd = sceIoOpen(destPath.c_str(), SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0777);
    if (fd < 0) {
        LOG_ERROR("VitaUpdate", "sceIoOpen failed for " + destPath + " (" + std::to_string(fd) + ")");
        return false;
    }
    size_t written = 0;
    while (written < size) {
        const size_t chunk = std::min<size_t>(size - written, 65536);
        const int w = sceIoWrite(fd, data + written, static_cast<SceSize>(chunk));
        if (w <= 0) {
            sceIoClose(fd);
            sceIoRemove(destPath.c_str());
            return false;
        }
        written += static_cast<size_t>(w);
    }
    sceIoClose(fd);
    return true;
}

bool copyFile(const char* srcPath, const char* dstPath) {
    SceUID inFd = sceIoOpen(srcPath, SCE_O_RDONLY, 0);
    if (inFd < 0) return false;
    ensureParentDirs(dstPath);
    SceUID outFd = sceIoOpen(dstPath, SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0777);
    if (outFd < 0) {
        sceIoClose(inFd);
        return false;
    }
    std::vector<uint8_t> buf(65536);
    bool ok = true;
    int r = 0;
    while ((r = sceIoRead(inFd, buf.data(), static_cast<SceSize>(buf.size()))) > 0) {
        if (sceIoWrite(outFd, buf.data(), static_cast<SceSize>(r)) != r) {
            ok = false;
            break;
        }
    }
    if (r < 0) ok = false;
    sceIoClose(outFd);
    sceIoClose(inFd);
    if (!ok) sceIoRemove(dstPath);
    return ok;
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

void fpkgHmac(const uint8_t* data, size_t len, uint8_t hmac[16]) {
    uint8_t sha1[SHA_DIGEST_LENGTH];
    SHA1(data, len, sha1);

    uint8_t buf[64]{};
    std::memcpy(&buf[0], &sha1[4], 8);
    std::memcpy(&buf[8], &sha1[4], 8);
    std::memcpy(&buf[16], &sha1[12], 4);
    buf[20] = sha1[16];
    buf[21] = sha1[1];
    buf[22] = sha1[2];
    buf[23] = sha1[3];
    std::memcpy(&buf[24], &buf[16], 8);

    SHA1(buf, sizeof(buf), sha1);
    std::memcpy(hmac, sha1, 16);
}

bool makeHeadBin(const std::string& pkgDir) {
    const std::string headPath = pkgDir + "/sce_sys/package/head.bin";
    const std::string paramPath = pkgDir + "/sce_sys/param.sfo";

    SceIoStat st{};
    if (sceIoGetstat(headPath.c_str(), &st) >= 0) return true;

    FILE* f = std::fopen(paramPath.c_str(), "rb");
    if (!f) {
        LOG_ERROR("VitaUpdate", "makeHeadBin: missing " + paramPath);
        return false;
    }

    SfoHeader hdr{};
    if (std::fread(&hdr, sizeof(hdr), 1, f) != 1 || hdr.magic != 0x46535000u || hdr.indexTableEntries > 128) {
        std::fclose(f);
        LOG_ERROR("VitaUpdate", "makeHeadBin: invalid param.sfo header");
        return false;
    }

    char titleId[16]{};
    char contentId[48]{};
    for (uint32_t i = 0; i < hdr.indexTableEntries; ++i) {
        SfoEntry ent{};
        std::fseek(f, static_cast<long>(sizeof(SfoHeader) + i * sizeof(SfoEntry)), SEEK_SET);
        if (std::fread(&ent, sizeof(ent), 1, f) != 1) break;

        char key[64]{};
        std::fseek(f, static_cast<long>(hdr.keyTableOffset + ent.keyOffset), SEEK_SET);
        std::fread(key, 1, sizeof(key) - 1, f);

        if (std::strcmp(key, "TITLE_ID") == 0) {
            const size_t n = std::min<size_t>(ent.paramLen, sizeof(titleId) - 1);
            std::fseek(f, static_cast<long>(hdr.dataTableOffset + ent.dataOffset), SEEK_SET);
            std::fread(titleId, 1, n, f);
        } else if (std::strcmp(key, "CONTENT_ID") == 0) {
            const size_t n = std::min<size_t>(ent.paramLen, sizeof(contentId) - 1);
            std::fseek(f, static_cast<long>(hdr.dataTableOffset + ent.dataOffset), SEEK_SET);
            std::fread(contentId, 1, n, f);
        }
    }
    std::fclose(f);

    if (titleId[0] == '\0') {
        LOG_ERROR("VitaUpdate", "makeHeadBin: TITLE_ID missing in param.sfo");
        return false;
    }

    uint8_t headBin[sizeof(kHeadBinTemplate)];
    std::memcpy(headBin, kHeadBinTemplate, sizeof(headBin));

    char fullContentId[48]{};
    if (contentId[0] != '\0') {
        std::strncpy(fullContentId, contentId, sizeof(fullContentId) - 1);
    } else {
        std::snprintf(fullContentId, sizeof(fullContentId), "EP9000-%s_00-0000000000000000", titleId);
    }
    std::memcpy(&headBin[0x30], fullContentId, 48);

    uint8_t hmac[16]{};

    // 1. HMAC of pkg header
    const uint32_t hdrLen = readBE32(&headBin[0xD0]);
    fpkgHmac(&headBin[0], hdrLen, hmac);
    std::memcpy(&headBin[hdrLen], hmac, 16);

    // 2. HMAC of pkg info
    const uint32_t infoOff = readBE32(&headBin[0x08]);
    const uint32_t infoLen = readBE32(&headBin[0x10]);
    const uint32_t infoOut = readBE32(&headBin[0xD4]);
    fpkgHmac(&headBin[infoOff], infoLen - 64u, hmac);
    std::memcpy(&headBin[infoOut], hmac, 16);

    // 3. HMAC of everything
    const uint32_t totalLen = readBE32(&headBin[0xE8]);
    fpkgHmac(&headBin[0], totalLen, hmac);
    std::memcpy(&headBin[totalLen], hmac, 16);

    return writeAllFile(headPath, headBin, sizeof(headBin));
}

int runWithPromoterUtil(const std::function<int()>& fn) {
    static uint32_t scepafArgp[] = { 0x400000u, 0xEA60u, 0x40000u, 0u, 0u };
    int pafResult = -1;
    SceSysmoduleOpt loadOpt{};
    loadOpt.flags = 0;
    loadOpt.result = &pafResult;

    int rc = sceSysmoduleLoadModuleInternalWithArg(
        SCE_SYSMODULE_INTERNAL_PAF, sizeof(scepafArgp), scepafArgp, &loadOpt);
    if (rc < 0) return rc;

    rc = sceSysmoduleLoadModuleInternal(SCE_SYSMODULE_INTERNAL_PROMOTER_UTIL);
    if (rc < 0) {
        SceSysmoduleOpt unloadOpt{};
        sceSysmoduleUnloadModuleInternalWithArg(SCE_SYSMODULE_INTERNAL_PAF, 0, nullptr, &unloadOpt);
        return rc;
    }

    rc = scePromoterUtilityInit();
    if (rc >= 0) {
        rc = fn();
        scePromoterUtilityExit();
    }

    sceSysmoduleUnloadModuleInternal(SCE_SYSMODULE_INTERNAL_PROMOTER_UTIL);
    SceSysmoduleOpt unloadOpt{};
    sceSysmoduleUnloadModuleInternalWithArg(SCE_SYSMODULE_INTERNAL_PAF, 0, nullptr, &unloadOpt);
    return rc;
}

void cleanupTemporaryUpdaterBubbleIfNeeded() {
    SceIoStat st{};
    if (sceIoGetstat(kCleanupFlagPath, &st) < 0) return;

    // Clean temp staging dirs only — DO NOT call scePromoterUtilityDeletePkg() on startup,
    // because SceShell refreshes LiveArea on DeletePkg and minimizes XcitedStream back to the launcher!
    // Keeping the tiny 150 KB XCITUPD01 helper also makes future OTA updates 2x faster.
    sceIoRemove(kCleanupFlagPath);
    removeRecursive(kUpdaterPkgDir);
    removeRecursive(kUpdatePkgDir);
    LOG_INFO("VitaUpdate", "OTA update finalized cleanly (skipped LiveArea-bouncing DeletePkg)");
}

// Extracts an entire VPK (ZIP archive, stored or deflate) into destDir safely
bool extractFullVpkToDir(const char* vpkPath, const std::string& destDir, std::string& outErr) {
    FILE* fp = std::fopen(vpkPath, "rb");
    if (!fp) {
        outErr = "Failed to open downloaded VPK.";
        return false;
    }
    std::fseek(fp, 0, SEEK_END);
    const long fsize = std::ftell(fp);
    std::fseek(fp, 0, SEEK_SET);
    if (fsize <= 22 || fsize > 24 * 1024 * 1024) {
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

    removeRecursive(destDir);
    sceIoMkdir(destDir.c_str(), 0777);

    bool hasEboot = false;
    bool hasParamSfo = false;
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

        if (name.empty() || name[0] == '/' || name.find("..") != std::string::npos) continue;
        if (name.back() == '/') {
            const std::string dirPath = destDir + "/" + name.substr(0, name.size() - 1);
            ensureParentDirs(dirPath + "/x");
            continue;
        }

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
            if (uncompSize > 0) std::memcpy(outBuf.data(), zip.data() + dataOff, uncompSize);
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

        const std::string destPath = destDir + "/" + name;
        if (!writeAllFile(destPath, outBuf.data(), outBuf.size())) {
            outErr = "Failed writing " + destPath;
            return false;
        }
        if (name == "eboot.bin") hasEboot = true;
        if (name == "sce_sys/param.sfo") hasParamSfo = true;
    }

    if (!hasEboot || !hasParamSfo) {
        outErr = "VPK missing eboot.bin or sce_sys/param.sfo.";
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
    // Auto-delete temporary XCITUPD01 helper bubble left over from the previous OTA install
    cleanupTemporaryUpdaterBubbleIfNeeded();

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

        const std::string cacheBust = remoteSha.empty() ? "" : ("?cb=" + remoteSha);
        if (!vpkUrl.empty() && !cacheBust.empty()) vpkUrl += cacheBust;
        if (!shaUrl.empty() && !cacheBust.empty()) shaUrl += cacheBust;

        std::string expectedSha;
        if (!shaUrl.empty()) {
            const auto shaResp = http.get(shaUrl, {{"Cache-Control", "no-cache"}}, 10000, true);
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
        url, kTempVpkPath, {{"Cache-Control", "no-cache"}},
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
        status_.message = "Extracting package to ux0:data/XcitedStream/update_pkg...";
    }
    std::string extErr;
    if (!extractFullVpkToDir(kTempVpkPath, kUpdatePkgDir, extErr) || !makeHeadBin(kUpdatePkgDir)) {
        if (extErr.empty()) extErr = "Failed generating head.bin for update package.";
        std::lock_guard<std::mutex> lock(mutex_);
        status_.installing = false;
        status_.message = "Install failed: " + extErr;
        LOG_ERROR("VitaUpdate", status_.message);
        return;
    }

    // Stage the tiny VitaShell-style helper app (XCITUPD01) so ScePromoterUtil can close
    // XCIT00001 and atomically install the new VPK over ux0:app/XCIT00001 (bypassing read-only mount!).
    {
        std::lock_guard<std::mutex> lock(mutex_);
        status_.message = "Preparing Vita package installer (XCITUPD01)...";
    }
    // Check if XCITUPD01 helper is already installed so future OTA updates skip re-promoting it!
    int helperExists = 0;
    const int existRc = runWithPromoterUtil([&]() -> int {
        return scePromoterUtilityCheckExist(kUpdaterTitleId, &helperExists);
    });

    bool stagedHelper = (existRc == 0);
    int promoteRc = (existRc == 0) ? 0 : -1;
    if (existRc != 0) {
        removeRecursive(kUpdaterPkgDir);
        sceIoMkdir(kUpdaterPkgDir, 0777);

        stagedHelper =
            copyFile("app0:updater/eboot.bin", (std::string(kUpdaterPkgDir) + "/eboot.bin").c_str()) &&
            copyFile("app0:updater/param.sfo", (std::string(kUpdaterPkgDir) + "/sce_sys/param.sfo").c_str()) &&
            makeHeadBin(kUpdaterPkgDir);
        copyFile("app0:sce_sys/icon0.png", (std::string(kUpdaterPkgDir) + "/sce_sys/icon0.png").c_str());

        if (stagedHelper) {
            promoteRc = runWithPromoterUtil([]() -> int {
                return scePromoterUtilityPromotePkgWithRif(kUpdaterPkgDir, 1);
            });
        }
    } else {
        LOG_INFO("VitaUpdate", "XCITUPD01 helper already installed; skipping re-promote");
    }

    if (!stagedHelper || promoteRc < 0) {
        char logMsg[128];
        std::snprintf(logMsg, sizeof(logMsg),
                      "Promoter handoff failed (staged=%d, rc=0x%08X); saving VPK fallback to %s",
                      stagedHelper ? 1 : 0, static_cast<unsigned int>(promoteRc), kFallbackVpkPath);
        LOG_WARN("VitaUpdate", logMsg);

        const bool savedFallback = copyFile(kTempVpkPath, kFallbackVpkPath);
        sceIoRemove(kTempVpkPath);
        removeRecursive(kUpdatePkgDir);
        removeRecursive(kUpdaterPkgDir);

        std::lock_guard<std::mutex> lock(mutex_);
        status_.installing = false;
        status_.message = savedFallback
                              ? "Saved ux0:/XcitedStream-vita.vpk (install via VitaShell)"
                              : "Auto-install blocked; please install VPK via VitaShell.";
        return;
    }

    sceIoRemove(kTempVpkPath);
    removeRecursive(kUpdaterPkgDir);

    {
        std::lock_guard<std::mutex> lock(mutex_);
        status_.installing = false;
        status_.updateAvailable = false;
        status_.readyToReboot = true;
        status_.message = "Launching updater — XcitedStream will relaunch shortly!";
    }
    LOG_INFO("VitaUpdate", "Promoted XCITUPD01 helper; launching psgm:play?titleid=XCITUPD01...");
    sceKernelDelayThread(400 * 1000);
    char uri[] = "psgm:play?titleid=XCITUPD01";
    sceAppMgrLaunchAppByUri(0xFFFFF, uri);
    sceKernelExitProcess(0);
}

} // namespace xcited::vita
