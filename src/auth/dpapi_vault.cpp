#include "auth/dpapi_vault.h"
#include "core/logger.h"

#ifdef _WIN32
#include <windows.h>
#include <wincrypt.h>
#include <dpapi.h>
#else
#include <mbedtls/gcm.h>
#include <mbedtls/platform_util.h>
#include <mbedtls/sha256.h>
#include <sys/stat.h>
#ifdef __APPLE__
#include <unistd.h>
#elif defined(__ANDROID__)
#include "platform/android/android_bridge.h"
#endif
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <random>
#endif

#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

namespace xcited {
namespace {

constexpr char kVaultEntropy[] = "XcitedStream-Vault-v1";

std::filesystem::path pathFromUtf8(const std::string& utf8Path) {
    return std::filesystem::path(
        std::u8string(reinterpret_cast<const char8_t*>(utf8Path.data()), utf8Path.size()));
}

#ifndef _WIN32
constexpr uint8_t kVaultMagic[4] = {'X', 'C', 'V', '1'};
constexpr size_t kVaultIvSize = 12;
constexpr size_t kVaultTagSize = 16;
constexpr size_t kVaultHeaderSize = sizeof(kVaultMagic) + kVaultIvSize + kVaultTagSize;

#if !defined(_WIN32) && !defined(__APPLE__) && !defined(__ANDROID__)
std::string readTrimmedFirstLine(const char* path) {
    std::ifstream ifs(path);
    if (!ifs.is_open()) return {};
    std::string line;
    std::getline(ifs, line);
    while (!line.empty() &&
           (line.back() == '\n' || line.back() == '\r' || line.back() == ' ' || line.back() == '\t')) {
        line.pop_back();
    }
    return line;
}
#endif

bool deriveVaultKey(uint8_t outKey[32]) {
    std::string machineId;
#ifdef __APPLE__
    uuid_t hostUuid{};
    timespec ts{1, 0};
    if (::gethostuuid(hostUuid, &ts) == 0) {
        static constexpr char kHex[] = "0123456789abcdef";
        machineId.reserve(32);
        for (unsigned char b : hostUuid) {
            machineId.push_back(kHex[(b >> 4) & 0x0F]);
            machineId.push_back(kHex[b & 0x0F]);
        }
    }
#elif defined(__ANDROID__)
    machineId = androidGetDeviceSeed();
#else
    machineId = readTrimmedFirstLine("/etc/machine-id");
    if (machineId.empty()) {
        machineId = readTrimmedFirstLine("/var/lib/dbus/machine-id");
    }
#endif
    const char* userEnv = std::getenv("USER");
    std::string seed;
    seed.reserve(sizeof(kVaultEntropy) + machineId.size() + (userEnv ? std::strlen(userEnv) : 0));
    seed.append(kVaultEntropy, sizeof(kVaultEntropy) - 1);
    seed.append(machineId);
    if (userEnv && *userEnv) {
        seed.append(userEnv);
    }

    const int rc = mbedtls_sha256(
        reinterpret_cast<const unsigned char*>(seed.data()),
        seed.size(),
        outKey,
        0);
    if (!seed.empty()) {
        mbedtls_platform_zeroize(seed.data(), seed.size());
    }
    return rc == 0;
}

bool generateRandomBytes(uint8_t* outBuf, size_t len) {
    std::ifstream urandom("/dev/urandom", std::ios::binary);
    if (urandom.is_open()) {
        urandom.read(reinterpret_cast<char*>(outBuf), static_cast<std::streamsize>(len));
        if (urandom.gcount() == static_cast<std::streamsize>(len)) {
            return true;
        }
    }
    try {
        std::random_device rd;
        for (size_t i = 0; i < len; ++i) {
            outBuf[i] = static_cast<uint8_t>(rd() & 0xFFu);
        }
        return true;
    } catch (...) {
        return false;
    }
}
#endif

} // namespace

#ifdef _WIN32
bool DpapiVault::protect(const std::string& plaintext, std::vector<uint8_t>& outCiphertext) {
    outCiphertext.clear();

    DATA_BLOB inputBlob{};
    static char emptyByte = 0;
    if (plaintext.empty()) {
        inputBlob.cbData = 0;
        inputBlob.pbData = reinterpret_cast<BYTE*>(&emptyByte);
    } else {
        inputBlob.cbData = static_cast<DWORD>(plaintext.size());
        inputBlob.pbData = reinterpret_cast<BYTE*>(const_cast<char*>(plaintext.data()));
    }

    DATA_BLOB entropyBlob{};
    entropyBlob.cbData = static_cast<DWORD>(sizeof(kVaultEntropy) - 1);
    entropyBlob.pbData = reinterpret_cast<BYTE*>(const_cast<char*>(kVaultEntropy));

    DATA_BLOB outputBlob{};
    const BOOL ok = CryptProtectData(
        &inputBlob,
        L"XcitedStream",
        &entropyBlob,
        nullptr,
        nullptr,
        CRYPTPROTECT_UI_FORBIDDEN,
        &outputBlob);

    if (!ok) {
        const DWORD err = GetLastError();
        LOG_ERROR("DpapiVault", "CryptProtectData failed with error " + std::to_string(err));
        return false;
    }

    outCiphertext.assign(outputBlob.pbData, outputBlob.pbData + outputBlob.cbData);
    LocalFree(outputBlob.pbData);
    return true;
}

bool DpapiVault::unprotect(const std::vector<uint8_t>& ciphertext, std::string& outPlaintext) {
    outPlaintext.clear();
    if (ciphertext.empty()) {
        return false;
    }

    DATA_BLOB inputBlob{};
    inputBlob.cbData = static_cast<DWORD>(ciphertext.size());
    inputBlob.pbData = const_cast<BYTE*>(ciphertext.data());

    DATA_BLOB entropyBlob{};
    entropyBlob.cbData = static_cast<DWORD>(sizeof(kVaultEntropy) - 1);
    entropyBlob.pbData = reinterpret_cast<BYTE*>(const_cast<char*>(kVaultEntropy));

    DATA_BLOB outputBlob{};
    const BOOL ok = CryptUnprotectData(
        &inputBlob,
        nullptr,
        &entropyBlob,
        nullptr,
        nullptr,
        CRYPTPROTECT_UI_FORBIDDEN,
        &outputBlob);

    if (!ok) {
        const DWORD err = GetLastError();
        LOG_ERROR("DpapiVault", "CryptUnprotectData failed with error " + std::to_string(err));
        return false;
    }

    outPlaintext.assign(reinterpret_cast<const char*>(outputBlob.pbData), outputBlob.cbData);
    if (outputBlob.pbData && outputBlob.cbData > 0) {
        SecureZeroMemory(outputBlob.pbData, outputBlob.cbData);
    }
    LocalFree(outputBlob.pbData);
    return true;
}
#else
bool DpapiVault::protect(const std::string& plaintext, std::vector<uint8_t>& outCiphertext) {
    outCiphertext.clear();

    uint8_t key[32]{};
    if (!deriveVaultKey(key)) {
        LOG_ERROR("DpapiVault", "Failed to derive Linux vault key");
        return false;
    }

    uint8_t iv[kVaultIvSize]{};
    if (!generateRandomBytes(iv, sizeof(iv))) {
        mbedtls_platform_zeroize(key, sizeof(key));
        LOG_ERROR("DpapiVault", "Failed to generate random IV for vault");
        return false;
    }

    outCiphertext.resize(kVaultHeaderSize + plaintext.size());
    std::memcpy(outCiphertext.data(), kVaultMagic, sizeof(kVaultMagic));
    std::memcpy(outCiphertext.data() + sizeof(kVaultMagic), iv, kVaultIvSize);

    uint8_t* tagPtr = outCiphertext.data() + sizeof(kVaultMagic) + kVaultIvSize;
    uint8_t dummy = 0;
    const uint8_t* inPtr = plaintext.empty()
                               ? &dummy
                               : reinterpret_cast<const uint8_t*>(plaintext.data());
    uint8_t* outPtr = plaintext.empty()
                          ? &dummy
                          : (outCiphertext.data() + kVaultHeaderSize);

    mbedtls_gcm_context gcm;
    mbedtls_gcm_init(&gcm);
    int rc = mbedtls_gcm_setkey(&gcm, MBEDTLS_CIPHER_ID_AES, key, 256);
    if (rc == 0) {
        rc = mbedtls_gcm_crypt_and_tag(
            &gcm,
            MBEDTLS_GCM_ENCRYPT,
            plaintext.size(),
            iv,
            kVaultIvSize,
            kVaultMagic,
            sizeof(kVaultMagic),
            inPtr,
            outPtr,
            kVaultTagSize,
            tagPtr);
    }
    mbedtls_gcm_free(&gcm);
    mbedtls_platform_zeroize(key, sizeof(key));

    if (rc != 0) {
        outCiphertext.clear();
        LOG_ERROR("DpapiVault", "AES-256-GCM encryption failed (" + std::to_string(rc) + ")");
        return false;
    }
    return true;
}

bool DpapiVault::unprotect(const std::vector<uint8_t>& ciphertext, std::string& outPlaintext) {
    outPlaintext.clear();
    if (ciphertext.size() < kVaultHeaderSize) {
        return false;
    }
    if (std::memcmp(ciphertext.data(), kVaultMagic, sizeof(kVaultMagic)) != 0) {
        LOG_ERROR("DpapiVault", "Invalid vault ciphertext header");
        return false;
    }

    uint8_t key[32]{};
    if (!deriveVaultKey(key)) {
        LOG_ERROR("DpapiVault", "Failed to derive Linux vault key");
        return false;
    }

    const uint8_t* ivPtr = ciphertext.data() + sizeof(kVaultMagic);
    const uint8_t* tagPtr = ivPtr + kVaultIvSize;
    const size_t payloadSize = ciphertext.size() - kVaultHeaderSize;

    std::string plain(payloadSize, '\0');
    uint8_t dummy = 0;
    const uint8_t* inPtr = payloadSize == 0 ? &dummy : (ciphertext.data() + kVaultHeaderSize);
    uint8_t* outPtr = payloadSize == 0 ? &dummy : reinterpret_cast<uint8_t*>(plain.data());

    mbedtls_gcm_context gcm;
    mbedtls_gcm_init(&gcm);
    int rc = mbedtls_gcm_setkey(&gcm, MBEDTLS_CIPHER_ID_AES, key, 256);
    if (rc == 0) {
        rc = mbedtls_gcm_auth_decrypt(
            &gcm,
            payloadSize,
            ivPtr,
            kVaultIvSize,
            kVaultMagic,
            sizeof(kVaultMagic),
            tagPtr,
            kVaultTagSize,
            inPtr,
            outPtr);
    }
    mbedtls_gcm_free(&gcm);
    mbedtls_platform_zeroize(key, sizeof(key));

    if (rc != 0) {
        if (!plain.empty()) {
            mbedtls_platform_zeroize(plain.data(), plain.size());
        }
        LOG_ERROR("DpapiVault", "AES-256-GCM authentication/decryption failed (" + std::to_string(rc) + ")");
        return false;
    }

    outPlaintext = std::move(plain);
    return true;
}
#endif

bool DpapiVault::saveSecret(const std::string& filePath, const std::string& plaintext) {
    if (filePath.empty()) {
        LOG_ERROR("DpapiVault", "saveSecret called with empty filePath");
        return false;
    }

    std::vector<uint8_t> ciphertext;
    if (!protect(plaintext, ciphertext)) {
        return false;
    }

    const std::filesystem::path targetPath = pathFromUtf8(filePath);
    const std::filesystem::path parentDir = targetPath.parent_path();
    std::error_code ec;
    if (!parentDir.empty()) {
        std::filesystem::create_directories(parentDir, ec);
        if (ec) {
            LOG_ERROR("DpapiVault", "Failed to create directory: " + ec.message());
            return false;
        }
    }

    const std::filesystem::path tempPath = pathFromUtf8(filePath + ".tmp");
    {
        std::ofstream ofs(tempPath, std::ios::binary | std::ios::trunc);
        if (!ofs.is_open()) {
            LOG_ERROR("DpapiVault", "Failed to open temporary vault file for writing");
            return false;
        }
        if (!ciphertext.empty()) {
            ofs.write(reinterpret_cast<const char*>(ciphertext.data()),
                      static_cast<std::streamsize>(ciphertext.size()));
        }
        ofs.flush();
        if (!ofs.good()) {
            LOG_ERROR("DpapiVault", "Failed to write encrypted vault bytes");
            ofs.close();
            std::filesystem::remove(tempPath, ec);
            return false;
        }
    }

#ifdef _WIN32
    const bool renamed = (MoveFileExW(tempPath.c_str(), targetPath.c_str(),
                                      MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) != 0);
#else
    ::chmod(tempPath.c_str(), 0600);
    const bool renamed = (std::rename(tempPath.c_str(), targetPath.c_str()) == 0);
#endif

    if (!renamed) {
        // Fallback to direct write if atomic rename fails
        std::filesystem::remove(tempPath, ec);
        std::ofstream ofs(targetPath, std::ios::binary | std::ios::trunc);
        if (!ofs.is_open()) {
            LOG_ERROR("DpapiVault", "Failed to open vault file for writing");
            return false;
        }
        if (!ciphertext.empty()) {
            ofs.write(reinterpret_cast<const char*>(ciphertext.data()),
                      static_cast<std::streamsize>(ciphertext.size()));
        }
        ofs.flush();
        if (!ofs.good()) {
            LOG_ERROR("DpapiVault", "Failed to write vault file");
            return false;
        }
    }

#ifndef _WIN32
    ::chmod(targetPath.c_str(), 0600);
#endif

    return true;
}

bool DpapiVault::loadSecret(const std::string& filePath, std::string& outPlaintext) {
    outPlaintext.clear();
    if (filePath.empty()) {
        return false;
    }

    const std::filesystem::path targetPath = pathFromUtf8(filePath);
    std::error_code ec;
    if (!std::filesystem::is_regular_file(targetPath, ec) || ec) {
        return false;
    }

    std::ifstream ifs(targetPath, std::ios::binary | std::ios::ate);
    if (!ifs.is_open()) {
        LOG_ERROR("DpapiVault", "Failed to open vault file for reading");
        return false;
    }

    const std::streampos endPos = ifs.tellg();
    if (endPos <= 0) {
        return false;
    }

    std::vector<uint8_t> ciphertext(static_cast<size_t>(endPos));
    ifs.seekg(0, std::ios::beg);
    ifs.read(reinterpret_cast<char*>(ciphertext.data()), static_cast<std::streamsize>(ciphertext.size()));
    if (!ifs.good() && !ifs.eof()) {
        LOG_ERROR("DpapiVault", "Failed to read vault file");
        return false;
    }

    return unprotect(ciphertext, outPlaintext);
}

void DpapiVault::deleteSecret(const std::string& filePath) {
    if (filePath.empty()) {
        return;
    }
    std::error_code ec;
    std::filesystem::remove(pathFromUtf8(filePath), ec);
}

} // namespace xcited
