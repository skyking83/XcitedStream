#include "auth/dpapi_vault.h"
#include "core/logger.h"
#include "vita_net_init.h"

#include <psp2/kernel/openpsid.h>
#include <psp2/kernel/rng.h>

#include <openssl/evp.h>
#include <openssl/sha.h>

#include <cstdio>
#include <cstring>
#include <vector>

namespace xcited {

namespace {

constexpr uint8_t kMagic[4] = {'X', 'V', 'T', '1'};
constexpr size_t kIvSize = 12;
constexpr size_t kTagSize = 16;

void deriveDeviceKey(uint8_t outKey[32]) {
    SceKernelOpenPsId psid{};
    std::memset(&psid, 0, sizeof(psid));
    sceKernelGetOpenPsId(&psid);

    static const char kSalt[] = "XcitedStream-PSVita-Vault-v1-Salt";
    uint8_t material[sizeof(psid.id) + sizeof(kSalt)];
    std::memcpy(material, psid.id, sizeof(psid.id));
    std::memcpy(material + sizeof(psid.id), kSalt, sizeof(kSalt));
    SHA256(material, sizeof(material), outKey);
}

} // namespace

bool DpapiVault::protect(const std::string& plaintext, std::vector<uint8_t>& outCiphertext) {
    uint8_t key[32]{};
    deriveDeviceKey(key);

    uint8_t iv[kIvSize]{};
    if (sceKernelGetRandomNumber(iv, kIvSize) < 0) {
        for (size_t i = 0; i < kIvSize; ++i) iv[i] = static_cast<uint8_t>(i * 37u + 19u);
    }

    EVP_CIPHER_CTX* ctx = EVP_CIPHER_CTX_new();
    if (!ctx) return false;

    std::vector<uint8_t> enc(plaintext.size());
    uint8_t tag[kTagSize]{};
    int outLen = 0;
    int finLen = 0;
    bool ok =
        EVP_EncryptInit_ex(ctx, EVP_aes_256_gcm(), nullptr, nullptr, nullptr) == 1 &&
        EVP_CIPHER_CTX_ctrl(ctx, EVP_CTRL_GCM_SET_IVLEN, static_cast<int>(kIvSize), nullptr) == 1 &&
        EVP_EncryptInit_ex(ctx, nullptr, nullptr, key, iv) == 1 &&
        EVP_EncryptUpdate(ctx, nullptr, &outLen, kMagic, static_cast<int>(sizeof(kMagic))) == 1 &&
        (plaintext.empty() ||
         EVP_EncryptUpdate(ctx, enc.data(), &outLen,
                           reinterpret_cast<const unsigned char*>(plaintext.data()),
                           static_cast<int>(plaintext.size())) == 1) &&
        EVP_EncryptFinal_ex(ctx, enc.data() + outLen, &finLen) == 1 &&
        EVP_CIPHER_CTX_ctrl(ctx, EVP_CTRL_GCM_GET_TAG, static_cast<int>(kTagSize), tag) == 1;

    EVP_CIPHER_CTX_free(ctx);
    if (!ok) return false;

    enc.resize(static_cast<size_t>(outLen + finLen));
    outCiphertext.clear();
    outCiphertext.reserve(sizeof(kMagic) + kIvSize + kTagSize + enc.size());
    outCiphertext.insert(outCiphertext.end(), kMagic, kMagic + sizeof(kMagic));
    outCiphertext.insert(outCiphertext.end(), iv, iv + kIvSize);
    outCiphertext.insert(outCiphertext.end(), tag, tag + kTagSize);
    outCiphertext.insert(outCiphertext.end(), enc.begin(), enc.end());
    return true;
}

bool DpapiVault::unprotect(const std::vector<uint8_t>& ciphertext, std::string& outPlaintext) {
    constexpr size_t kHeaderSize = sizeof(kMagic) + kIvSize + kTagSize;
    if (ciphertext.size() < kHeaderSize) return false;
    if (std::memcmp(ciphertext.data(), kMagic, sizeof(kMagic)) != 0) return false;

    const uint8_t* iv = ciphertext.data() + sizeof(kMagic);
    const uint8_t* tag = iv + kIvSize;
    const uint8_t* enc = tag + kTagSize;
    const size_t encLen = ciphertext.size() - kHeaderSize;

    uint8_t key[32]{};
    deriveDeviceKey(key);

    EVP_CIPHER_CTX* ctx = EVP_CIPHER_CTX_new();
    if (!ctx) return false;

    std::string plain(encLen, '\0');
    int outLen = 0;
    int finLen = 0;
    uint8_t tagCopy[kTagSize];
    std::memcpy(tagCopy, tag, kTagSize);

    bool ok =
        EVP_DecryptInit_ex(ctx, EVP_aes_256_gcm(), nullptr, nullptr, nullptr) == 1 &&
        EVP_CIPHER_CTX_ctrl(ctx, EVP_CTRL_GCM_SET_IVLEN, static_cast<int>(kIvSize), nullptr) == 1 &&
        EVP_DecryptInit_ex(ctx, nullptr, nullptr, key, iv) == 1 &&
        EVP_DecryptUpdate(ctx, nullptr, &outLen, kMagic, static_cast<int>(sizeof(kMagic))) == 1 &&
        (encLen == 0 ||
         EVP_DecryptUpdate(ctx, reinterpret_cast<unsigned char*>(plain.data()), &outLen,
                           enc, static_cast<int>(encLen)) == 1) &&
        EVP_CIPHER_CTX_ctrl(ctx, EVP_CTRL_GCM_SET_TAG, static_cast<int>(kTagSize), tagCopy) == 1 &&
        EVP_DecryptFinal_ex(ctx, reinterpret_cast<unsigned char*>(plain.data()) + outLen, &finLen) == 1;

    EVP_CIPHER_CTX_free(ctx);
    if (!ok) return false;

    plain.resize(static_cast<size_t>(outLen + finLen));
    outPlaintext = std::move(plain);
    return true;
}

bool DpapiVault::saveSecret(const std::string& filePath, const std::string& plaintext) {
    vita::ensureDataDir();
    std::vector<uint8_t> cipher;
    if (!protect(plaintext, cipher)) return false;

    FILE* fp = std::fopen(filePath.c_str(), "wb");
    if (!fp) return false;
    const size_t written = std::fwrite(cipher.data(), 1, cipher.size(), fp);
    std::fclose(fp);
    return written == cipher.size();
}

bool DpapiVault::loadSecret(const std::string& filePath, std::string& outPlaintext) {
    FILE* fp = std::fopen(filePath.c_str(), "rb");
    if (!fp) return false;
    std::fseek(fp, 0, SEEK_END);
    const long sz = std::ftell(fp);
    std::fseek(fp, 0, SEEK_SET);
    if (sz <= 0 || sz > 2 * 1024 * 1024) {
        std::fclose(fp);
        return false;
    }
    std::vector<uint8_t> cipher(static_cast<size_t>(sz));
    const size_t n = std::fread(cipher.data(), 1, cipher.size(), fp);
    std::fclose(fp);
    if (n != cipher.size()) return false;
    return unprotect(cipher, outPlaintext);
}

void DpapiVault::deleteSecret(const std::string& filePath) {
    std::remove(filePath.c_str());
}

} // namespace xcited
