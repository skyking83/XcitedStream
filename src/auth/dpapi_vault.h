#pragma once

#include <string>
#include <vector>
#include <cstdint>

namespace xcited {

class DpapiVault {
public:
    static bool protect(const std::string& plaintext, std::vector<uint8_t>& outCiphertext);
    static bool unprotect(const std::vector<uint8_t>& ciphertext, std::string& outPlaintext);

    static bool saveSecret(const std::string& filePath, const std::string& plaintext);
    static bool loadSecret(const std::string& filePath, std::string& outPlaintext);
    static void deleteSecret(const std::string& filePath);
};

} // namespace xcited
