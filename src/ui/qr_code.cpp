#include "ui/qr_code.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdlib>

namespace xcited {
namespace {

// ISO/IEC 18004 Version 1..6, Error Correction Level L parameters (single block for V1..V5, 2 blocks for V6)
struct QrVersionSpec {
    int version;
    int size;
    int totalCodewords;
    int ecCodewordsPerBlock;
    int numBlocks;
    int alignCenter; // 0 if no alignment pattern (version 1)
};

constexpr QrVersionSpec kSpecs[] = {
    { 1, 21,  26,  7, 1,  0 },
    { 2, 25,  44, 10, 1, 18 },
    { 3, 29,  70, 15, 1, 22 },
    { 4, 33, 100, 20, 1, 26 },
    { 5, 37, 134, 26, 1, 30 },
    { 6, 41, 172, 18, 2, 34 },
};

// GF(256) with primitive polynomial x^8 + x^4 + x^3 + x^2 + 1 (0x11D)
uint8_t gfMul(uint8_t a, uint8_t b) {
    uint8_t p = 0;
    for (int i = 0; i < 8; ++i) {
        if (b & 1u) p ^= a;
        const bool hi = (a & 0x80u) != 0;
        a = static_cast<uint8_t>(a << 1u);
        if (hi) a ^= 0x1Du;
        b >>= 1u;
    }
    return p;
}

std::vector<uint8_t> rsGeneratorPoly(int degree) {
    std::vector<uint8_t> g = { 1 };
    uint8_t root = 1;
    for (int i = 0; i < degree; ++i) {
        std::vector<uint8_t> next(g.size() + 1, 0);
        for (size_t j = 0; j < g.size(); ++j) {
            next[j] ^= g[j];
            next[j + 1] ^= gfMul(g[j], root);
        }
        g.swap(next);
        root = gfMul(root, 0x02u);
    }
    return g;
}

std::vector<uint8_t> rsComputeRemainder(const uint8_t* data, size_t dataLen, int ecLen) {
    const auto gen = rsGeneratorPoly(ecLen); // length ecLen + 1, gen[0] == 1
    std::vector<uint8_t> rem(static_cast<size_t>(ecLen), 0);
    for (size_t i = 0; i < dataLen; ++i) {
        const uint8_t factor = data[i] ^ rem[0];
        for (int j = 0; j < ecLen - 1; ++j) {
            rem[static_cast<size_t>(j)] = rem[static_cast<size_t>(j) + 1] ^ gfMul(gen[static_cast<size_t>(j) + 1], factor);
        }
        rem[static_cast<size_t>(ecLen) - 1] = gfMul(gen[static_cast<size_t>(ecLen)], factor);
    }
    return rem;
}

struct BitBuffer {
    std::vector<uint8_t> bytes;
    int bitLen = 0;

    void appendBits(uint32_t val, int numBits) {
        for (int i = numBits - 1; i >= 0; --i) {
            if ((bitLen & 7) == 0) bytes.push_back(0);
            if ((val >> i) & 1u) {
                bytes.back() |= static_cast<uint8_t>(1u << (7 - (bitLen & 7)));
            }
            ++bitLen;
        }
    }
};

void setModule(std::vector<uint8_t>& grid, std::vector<uint8_t>& isFunc, int sz, int x, int y, bool dark, bool func) {
    if (x < 0 || y < 0 || x >= sz || y >= sz) return;
    const size_t idx = static_cast<size_t>(y) * static_cast<size_t>(sz) + static_cast<size_t>(x);
    grid[idx] = dark ? 1u : 0u;
    if (func) isFunc[idx] = 1u;
}

void drawFinder(std::vector<uint8_t>& grid, std::vector<uint8_t>& isFunc, int sz, int cx, int cy) {
    for (int dy = -4; dy <= 4; ++dy) {
        for (int dx = -4; dx <= 4; ++dx) {
            const int dist = std::max(std::abs(dx), std::abs(dy));
            const bool dark = (dist != 2 && dist != 4);
            setModule(grid, isFunc, sz, cx + dx, cy + dy, dark, true);
        }
    }
}

void drawAlignment(std::vector<uint8_t>& grid, std::vector<uint8_t>& isFunc, int sz, int cx, int cy) {
    for (int dy = -2; dy <= 2; ++dy) {
        for (int dx = -2; dx <= 2; ++dx) {
            const int dist = std::max(std::abs(dx), std::abs(dy));
            setModule(grid, isFunc, sz, cx + dx, cy + dy, dist != 1, true);
        }
    }
}

void drawFormatBits(std::vector<uint8_t>& grid, std::vector<uint8_t>& isFunc, int sz, int mask) {
    // ECC Level L = 01 (2 bits), mask = 3 bits -> 5-bit data
    const uint32_t data = (0x01u << 3u) | static_cast<uint32_t>(mask & 7);
    uint32_t rem = data;
    for (int i = 0; i < 10; ++i) {
        rem = (rem << 1u) ^ (((rem >> 9u) & 1u) ? 0x537u : 0u);
    }
    const uint32_t bits = ((data << 10u) | rem) ^ 0x5412u;

    // First copy around top-left finder
    for (int i = 0; i <= 5; ++i) setModule(grid, isFunc, sz, 8, i, ((bits >> i) & 1u) != 0, true);
    setModule(grid, isFunc, sz, 8, 7, ((bits >> 6) & 1u) != 0, true);
    setModule(grid, isFunc, sz, 8, 8, ((bits >> 7) & 1u) != 0, true);
    setModule(grid, isFunc, sz, 7, 8, ((bits >> 8) & 1u) != 0, true);
    for (int i = 9; i < 15; ++i) setModule(grid, isFunc, sz, 14 - i, 8, ((bits >> i) & 1u) != 0, true);

    // Second copy around bottom-left & top-right finders
    for (int i = 0; i < 8; ++i) setModule(grid, isFunc, sz, sz - 1 - i, 8, ((bits >> i) & 1u) != 0, true);
    for (int i = 8; i < 15; ++i) setModule(grid, isFunc, sz, 8, sz - 15 + i, ((bits >> i) & 1u) != 0, true);
    setModule(grid, isFunc, sz, 8, sz - 8, true, true); // Dark module
}

bool maskBit(int mask, int x, int y) {
    switch (mask) {
        case 0: return ((x + y) % 2) == 0;
        case 1: return (y % 2) == 0;
        case 2: return (x % 3) == 0;
        case 3: return ((x + y) % 3) == 0;
        case 4: return (((y / 2) + (x / 3)) % 2) == 0;
        case 5: return (((x * y) % 2) + ((x * y) % 3)) == 0;
        case 6: return ((((x * y) % 2) + ((x * y) % 3)) % 2) == 0;
        case 7: return ((((x + y) % 2) + ((x * y) % 3)) % 2) == 0;
    }
    return false;
}

int evaluatePenalty(const std::vector<uint8_t>& grid, int sz) {
    int penalty = 0;
    // Rule 1: runs of 5+ same-color modules in rows & cols
    for (int y = 0; y < sz; ++y) {
        int run = 1;
        for (int x = 1; x < sz; ++x) {
            if (grid[static_cast<size_t>(y) * sz + x] == grid[static_cast<size_t>(y) * sz + x - 1]) {
                if (++run == 5) penalty += 3;
                else if (run > 5) penalty += 1;
            } else {
                run = 1;
            }
        }
    }
    for (int x = 0; x < sz; ++x) {
        int run = 1;
        for (int y = 1; y < sz; ++y) {
            if (grid[static_cast<size_t>(y) * sz + x] == grid[static_cast<size_t>(y - 1) * sz + x]) {
                if (++run == 5) penalty += 3;
                else if (run > 5) penalty += 1;
            } else {
                run = 1;
            }
        }
    }
    // Rule 2: 2x2 solid blocks
    for (int y = 0; y < sz - 1; ++y) {
        for (int x = 0; x < sz - 1; ++x) {
            uint8_t c = grid[static_cast<size_t>(y) * sz + x];
            if (c == grid[static_cast<size_t>(y) * sz + x + 1] &&
                c == grid[static_cast<size_t>(y + 1) * sz + x] &&
                c == grid[static_cast<size_t>(y + 1) * sz + x + 1]) {
                penalty += 3;
            }
        }
    }
    return penalty;
}

} // namespace

QrMatrix QrCode::encode(const std::string& text) {
    QrMatrix out{};
    if (text.empty()) return out;

    // Pick smallest version (1..6) that fits Byte mode (4-bit mode + 8-bit count + text bytes)
    const QrVersionSpec* spec = nullptr;
    for (const auto& s : kSpecs) {
        const int dataCodewords = s.totalCodewords - (s.ecCodewordsPerBlock * s.numBlocks);
        const int capacityBits = dataCodewords * 8;
        const int neededBits = 4 + 8 + static_cast<int>(text.size()) * 8;
        if (neededBits <= capacityBits) {
            spec = &s;
            break;
        }
    }
    if (!spec) return out;

    const int dataCodewords = spec->totalCodewords - (spec->ecCodewordsPerBlock * spec->numBlocks);

    // 1. Encode data stream (Byte mode 0100)
    BitBuffer bb;
    bb.appendBits(0x4u, 4);
    bb.appendBits(static_cast<uint32_t>(text.size()), 8);
    for (unsigned char ch : text) {
        bb.appendBits(ch, 8);
    }

    const int maxBits = dataCodewords * 8;
    const int termBits = std::min(4, maxBits - bb.bitLen);
    bb.appendBits(0, termBits);
    while ((bb.bitLen & 7) != 0) bb.appendBits(0, 1);

    constexpr uint8_t kPadBytes[2] = { 0xEC, 0x11 };
    int padIdx = 0;
    while (static_cast<int>(bb.bytes.size()) < dataCodewords) {
        bb.bytes.push_back(kPadBytes[padIdx & 1]);
        ++padIdx;
    }

    // 2. Compute Reed-Solomon ECC & interleave blocks
    const int blockDataLen = dataCodewords / spec->numBlocks;
    std::vector<std::vector<uint8_t>> dataBlocks(static_cast<size_t>(spec->numBlocks));
    std::vector<std::vector<uint8_t>> ecBlocks(static_cast<size_t>(spec->numBlocks));

    for (int b = 0; b < spec->numBlocks; ++b) {
        const size_t off = static_cast<size_t>(b) * static_cast<size_t>(blockDataLen);
        dataBlocks[static_cast<size_t>(b)].assign(bb.bytes.begin() + static_cast<std::ptrdiff_t>(off),
                                                  bb.bytes.begin() + static_cast<std::ptrdiff_t>(off + blockDataLen));
        ecBlocks[static_cast<size_t>(b)] = rsComputeRemainder(
            dataBlocks[static_cast<size_t>(b)].data(), static_cast<size_t>(blockDataLen), spec->ecCodewordsPerBlock);
    }

    std::vector<uint8_t> finalBytes;
    finalBytes.reserve(static_cast<size_t>(spec->totalCodewords));
    for (int i = 0; i < blockDataLen; ++i) {
        for (int b = 0; b < spec->numBlocks; ++b) {
            finalBytes.push_back(dataBlocks[static_cast<size_t>(b)][static_cast<size_t>(i)]);
        }
    }
    for (int i = 0; i < spec->ecCodewordsPerBlock; ++i) {
        for (int b = 0; b < spec->numBlocks; ++b) {
            finalBytes.push_back(ecBlocks[static_cast<size_t>(b)][static_cast<size_t>(i)]);
        }
    }

    // 3. Draw function patterns
    const int sz = spec->size;
    std::vector<uint8_t> baseGrid(static_cast<size_t>(sz * sz), 0);
    std::vector<uint8_t> isFunc(static_cast<size_t>(sz * sz), 0);

    // Timing patterns
    for (int i = 0; i < sz; ++i) {
        setModule(baseGrid, isFunc, sz, 6, i, (i % 2) == 0, true);
        setModule(baseGrid, isFunc, sz, i, 6, (i % 2) == 0, true);
    }

    // Three finder patterns
    drawFinder(baseGrid, isFunc, sz, 3, 3);
    drawFinder(baseGrid, isFunc, sz, sz - 4, 3);
    drawFinder(baseGrid, isFunc, sz, 3, sz - 4);

    // Alignment pattern (versions 2..6 have single bottom-right alignment center)
    if (spec->alignCenter > 0) {
        drawAlignment(baseGrid, isFunc, sz, spec->alignCenter, spec->alignCenter);
    }

    // Reserve format info modules
    drawFormatBits(baseGrid, isFunc, sz, 0);

    // 4. Zig-zag place data & ECC bits
    size_t bitIdx = 0;
    const size_t totalBits = finalBytes.size() * 8;
    for (int right = sz - 1; right >= 1; right -= 2) {
        if (right == 6) right = 5; // Skip vertical timing column
        const bool upward = (((right + 1) & 2) == 0);
        for (int vert = 0; vert < sz; ++vert) {
            const int y = upward ? (sz - 1 - vert) : vert;
            for (int j = 0; j < 2; ++j) {
                const int x = right - j;
                const size_t cell = static_cast<size_t>(y) * sz + static_cast<size_t>(x);
                if (!isFunc[cell]) {
                    bool dark = false;
                    if (bitIdx < totalBits) {
                        dark = ((finalBytes[bitIdx >> 3u] >> (7u - (bitIdx & 7u))) & 1u) != 0;
                    }
                    baseGrid[cell] = dark ? 1u : 0u;
                    ++bitIdx;
                }
            }
        }
    }

    // 5. Try all 8 masks and pick the lowest penalty score
    int bestMask = 0;
    int bestPenalty = 1'000'000'000;
    std::vector<uint8_t> bestGrid;

    for (int m = 0; m < 8; ++m) {
        std::vector<uint8_t> trial = baseGrid;
        for (int y = 0; y < sz; ++y) {
            for (int x = 0; x < sz; ++x) {
                const size_t cell = static_cast<size_t>(y) * sz + static_cast<size_t>(x);
                if (!isFunc[cell] && maskBit(m, x, y)) {
                    trial[cell] ^= 1u;
                }
            }
        }
        drawFormatBits(trial, isFunc, sz, m);
        const int pen = evaluatePenalty(trial, sz);
        if (pen < bestPenalty) {
            bestPenalty = pen;
            bestMask = m;
            bestGrid = std::move(trial);
        }
    }
    (void)bestMask;

    out.size = sz;
    out.modules = std::move(bestGrid);
    return out;
}

} // namespace xcited
