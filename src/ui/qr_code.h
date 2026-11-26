#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace xcited {

// Minimal pure-C++ ISO/IEC 18004 QR Code encoder (Byte mode, ECC Level L, Versions 1..6)
// Zero external dependencies — used on the Sign-In screen for 5-second phone scanning on Steam Deck!
struct QrMatrix {
    int size = 0;                 // Width == Height in modules (e.g. 21, 25, 29, 33, 37, 41)
    std::vector<uint8_t> modules; // 1 = dark module, 0 = light module (row-major)

    bool get(int x, int y) const {
        if (x < 0 || y < 0 || x >= size || y >= size) return false;
        return modules[static_cast<size_t>(y) * static_cast<size_t>(size) + static_cast<size_t>(x)] != 0;
    }
    bool valid() const { return size > 0 && modules.size() == static_cast<size_t>(size * size); }
};

class QrCode {
public:
    // Encodes an arbitrary UTF-8/ASCII string (up to ~134 bytes) into a scannable QR Code (ECC-L).
    static QrMatrix encode(const std::string& text);
};

} // namespace xcited
