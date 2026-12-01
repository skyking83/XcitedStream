#include "vita_webrtc.h"
#include "vita_net_init.h"
#include "core/logger.h"
#include "protocol/input_packet.h"
#include "protocol/sdp_utils.h"

#include <psp2/kernel/rng.h>
#include <psp2/kernel/threadmgr.h>
#include <psp2/net/net.h>

#include <nlohmann/json.hpp>

#include <openssl/bio.h>
#include <openssl/err.h>
#include <openssl/evp.h>
#include <openssl/hmac.h>
#include <openssl/sha.h>
#include <openssl/ssl.h>
#include <openssl/x509.h>
#include <zlib.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <iomanip>
#include <map>
#include <random>
#include <sstream>
#include <unordered_map>

namespace xcited::vita {

namespace {

constexpr const char* kXboxControlAccessKey = "4BDB3609-C1F1-4195-9B37-FEFF45DA8B8E";
constexpr uint32_t kStunMagicCookie = 0x2112A442u;
constexpr uint16_t kStunBindingRequest = 0x0001u;
constexpr uint16_t kStunBindingResponse = 0x0101u;

// SCTP constants (RFC 4960 + RFC 8832)
constexpr uint32_t kPpidDcep = 50u;
constexpr uint32_t kPpidString = 51u;
constexpr uint32_t kPpidBinary = 53u;

double steadyNowMs() {
    return std::chrono::duration<double, std::milli>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

void randomBytes(uint8_t* buf, size_t len) {
    if (sceKernelGetRandomNumber(buf, static_cast<unsigned int>(len)) >= 0) {
        return;
    }
    static std::mt19937_64 rng(0x5843495456495441ull);
    for (size_t i = 0; i < len; ++i) {
        buf[i] = static_cast<uint8_t>(rng() & 0xFFu);
    }
}

std::string randomAlnum(size_t len) {
    static constexpr char kChars[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789";
    std::vector<uint8_t> raw(len);
    randomBytes(raw.data(), len);
    std::string out;
    out.reserve(len);
    for (uint8_t b : raw) {
        out.push_back(kChars[b % (sizeof(kChars) - 1)]);
    }
    return out;
}

std::string generateUuidV4() {
    uint8_t b[16];
    randomBytes(b, sizeof(b));
    b[6] = static_cast<uint8_t>((b[6] & 0x0Fu) | 0x40u);
    b[8] = static_cast<uint8_t>((b[8] & 0x3Fu) | 0x80u);
    char out[40];
    std::snprintf(out, sizeof(out),
                  "%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x",
                  b[0], b[1], b[2], b[3], b[4], b[5], b[6], b[7],
                  b[8], b[9], b[10], b[11], b[12], b[13], b[14], b[15]);
    return out;
}

inline uint16_t readBE16(const uint8_t* p) {
    return static_cast<uint16_t>((static_cast<uint16_t>(p[0]) << 8) | p[1]);
}
inline uint32_t readBE32(const uint8_t* p) {
    return (static_cast<uint32_t>(p[0]) << 24) |
           (static_cast<uint32_t>(p[1]) << 16) |
           (static_cast<uint32_t>(p[2]) << 8) |
           static_cast<uint32_t>(p[3]);
}
inline void writeBE16(uint8_t* p, uint16_t v) {
    p[0] = static_cast<uint8_t>((v >> 8) & 0xFF);
    p[1] = static_cast<uint8_t>(v & 0xFF);
}
inline void writeBE32(uint8_t* p, uint32_t v) {
    p[0] = static_cast<uint8_t>((v >> 24) & 0xFF);
    p[1] = static_cast<uint8_t>((v >> 16) & 0xFF);
    p[2] = static_cast<uint8_t>((v >> 8) & 0xFF);
    p[3] = static_cast<uint8_t>(v & 0xFF);
}
inline void pushBE16(std::vector<uint8_t>& out, uint16_t v) {
    out.push_back(static_cast<uint8_t>((v >> 8) & 0xFF));
    out.push_back(static_cast<uint8_t>(v & 0xFF));
}
inline void pushBE32(std::vector<uint8_t>& out, uint32_t v) {
    out.push_back(static_cast<uint8_t>((v >> 24) & 0xFF));
    out.push_back(static_cast<uint8_t>((v >> 16) & 0xFF));
    out.push_back(static_cast<uint8_t>((v >> 8) & 0xFF));
    out.push_back(static_cast<uint8_t>(v & 0xFF));
}
inline void writeLE32(uint8_t* p, uint32_t v) {
    p[0] = static_cast<uint8_t>(v & 0xFF);
    p[1] = static_cast<uint8_t>((v >> 8) & 0xFF);
    p[2] = static_cast<uint8_t>((v >> 16) & 0xFF);
    p[3] = static_cast<uint8_t>((v >> 24) & 0xFF);
}

// Castagnoli CRC32C for SCTP (RFC 4960 Appendix B)
uint32_t sctpCrc32c(const uint8_t* data, size_t len) {
    static uint32_t table[256];
    static bool init = false;
    if (!init) {
        for (uint32_t i = 0; i < 256; ++i) {
            uint32_t c = i;
            for (int k = 0; k < 8; ++k) {
                c = (c & 1u) ? (0x82F63B78u ^ (c >> 1)) : (c >> 1);
            }
            table[i] = c;
        }
        init = true;
    }
    uint32_t crc = 0xFFFFFFFFu;
    for (size_t i = 0; i < len; ++i) {
        crc = table[(crc ^ data[i]) & 0xFFu] ^ (crc >> 8);
    }
    return crc ^ 0xFFFFFFFFu;
}

// -----------------------------------------------------------------------------
// Peer endpoint & ICE candidate parsing
// -----------------------------------------------------------------------------
struct UdpEndpoint {
    uint32_t ipv4Net = 0; // network byte order
    uint16_t portHost = 0;
    std::string ipStr;
    std::string type = "host";

    bool valid() const { return ipv4Net != 0 && portHost != 0; }
    bool operator==(const UdpEndpoint& o) const {
        return ipv4Net == o.ipv4Net && portHost == o.portHost;
    }
};

bool parseIpv4Net(const std::string& ip, uint32_t& outNet) {
    SceNetInAddr addr{};
    if (sceNetInetPton(SCE_NET_AF_INET, ip.c_str(), &addr) != 1) {
        return false;
    }
    outNet = addr.s_addr;
    return outNet != 0;
}

std::string formatIpv4Net(uint32_t ipNet) {
    SceNetInAddr addr{};
    addr.s_addr = ipNet;
    char buf[32]{};
    if (sceNetInetNtop(SCE_NET_AF_INET, &addr, buf, sizeof(buf))) {
        return std::string(buf);
    }
    return {};
}

// Parses "candidate:<foundation> <component> <proto> <prio> <ip> <port> typ <type> ..."
bool parseIceCandidateLine(const std::string& line, UdpEndpoint& outEp) {
    std::string s = line;
    if (s.rfind("a=", 0) == 0) s = s.substr(2);
    if (s.rfind("candidate:", 0) == 0) s = s.substr(10);

    std::istringstream iss(s);
    std::string foundation, compStr, proto, prioStr, ip, portStr, typKw, typVal;
    if (!(iss >> foundation >> compStr >> proto >> prioStr >> ip >> portStr)) {
        return false;
    }
    // Only UDP IPv4 candidates (SceNet is IPv4-first; Teredo IPv6 already expanded to IPv4 by SdpUtils)
    std::string protoLow = proto;
    std::transform(protoLow.begin(), protoLow.end(), protoLow.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    if (protoLow != "udp") return false;
    if (ip.find(':') != std::string::npos) return false;

    uint32_t ipNet = 0;
    if (!parseIpv4Net(ip, ipNet)) return false;
    const int port = std::atoi(portStr.c_str());
    if (port <= 0 || port > 65535) return false;

    std::string ctype = "host";
    if ((iss >> typKw >> typVal) && typKw == "typ") {
        ctype = typVal;
    }

    outEp.ipv4Net = ipNet;
    outEp.portHost = static_cast<uint16_t>(port);
    outEp.ipStr = ip;
    outEp.type = ctype;
    return true;
}

// -----------------------------------------------------------------------------
// RFC 5389 STUN Builder & Parser
// -----------------------------------------------------------------------------
std::vector<uint8_t> buildStunBindingRequest(
    const std::string& username,
    const std::string& remoteIcePwd,
    uint64_t tieBreaker,
    bool useCandidate,
    uint8_t outTxId[12]) {

    randomBytes(outTxId, 12);
    std::vector<uint8_t> pkt;
    pkt.reserve(128);

    // Header (20 bytes)
    pushBE16(pkt, kStunBindingRequest);
    pushBE16(pkt, 0); // length placeholder
    pushBE32(pkt, kStunMagicCookie);
    pkt.insert(pkt.end(), outTxId, outTxId + 12);

    auto appendAttr = [&](uint16_t type, const uint8_t* val, uint16_t len) {
        pushBE16(pkt, type);
        pushBE16(pkt, len);
        if (len > 0 && val) pkt.insert(pkt.end(), val, val + len);
        while (pkt.size() % 4 != 0) pkt.push_back(0);
    };

    if (!username.empty()) {
        appendAttr(0x0006u, reinterpret_cast<const uint8_t*>(username.data()), static_cast<uint16_t>(username.size()));
    }

    // PRIORITY (0x0024)
    uint8_t prio[4];
    writeBE32(prio, 1853824767u);
    appendAttr(0x0024u, prio, 4);

    // ICE-CONTROLLING (0x802A)
    uint8_t tb[8];
    writeBE32(tb, static_cast<uint32_t>(tieBreaker >> 32));
    writeBE32(tb + 4, static_cast<uint32_t>(tieBreaker & 0xFFFFFFFFu));
    appendAttr(0x802Au, tb, 8);

    // USE-CANDIDATE (0x0025)
    if (useCandidate) {
        appendAttr(0x0025u, nullptr, 0);
    }

    // MESSAGE-INTEGRITY (0x0008, HMAC-SHA1 over packet with length including MI attribute = +24 bytes)
    if (!remoteIcePwd.empty()) {
        const uint16_t lenForHmac = static_cast<uint16_t>((pkt.size() - 20) + 24);
        writeBE16(pkt.data() + 2, lenForHmac);
        uint8_t hmacOut[20]{};
        unsigned int hmacLen = 20;
        HMAC(EVP_sha1(),
             remoteIcePwd.data(), static_cast<int>(remoteIcePwd.size()),
             pkt.data(), pkt.size(),
             hmacOut, &hmacLen);
        appendAttr(0x0008u, hmacOut, 20);
    }

    // FINGERPRINT (0x8028, CRC32 ^ 0x5354554E over packet with length including FP = +8 bytes)
    const uint16_t lenForFp = static_cast<uint16_t>((pkt.size() - 20) + 8);
    writeBE16(pkt.data() + 2, lenForFp);
    const uint32_t crc = static_cast<uint32_t>(crc32(0L, pkt.data(), static_cast<uInt>(pkt.size()))) ^ 0x5354554Eu;
    uint8_t fpBytes[4];
    writeBE32(fpBytes, crc);
    appendAttr(0x8028u, fpBytes, 4);

    return pkt;
}

std::vector<uint8_t> buildStunBindingResponse(
    const uint8_t txId[12],
    uint32_t peerIpv4Net,
    uint16_t peerPortHost,
    const std::string& localIcePwd) {

    std::vector<uint8_t> pkt;
    pkt.reserve(96);
    pushBE16(pkt, kStunBindingResponse);
    pushBE16(pkt, 0);
    pushBE32(pkt, kStunMagicCookie);
    pkt.insert(pkt.end(), txId, txId + 12);

    auto appendAttr = [&](uint16_t type, const uint8_t* val, uint16_t len) {
        pushBE16(pkt, type);
        pushBE16(pkt, len);
        if (len > 0 && val) pkt.insert(pkt.end(), val, val + len);
        while (pkt.size() % 4 != 0) pkt.push_back(0);
    };

    // XOR-MAPPED-ADDRESS (0x0020)
    uint8_t xma[8]{};
    xma[0] = 0x00;
    xma[1] = 0x01; // IPv4
    const uint16_t xport = peerPortHost ^ static_cast<uint16_t>(kStunMagicCookie >> 16);
    writeBE16(xma + 2, xport);
    const uint32_t ipHost = sceNetNtohl(peerIpv4Net);
    const uint32_t xip = ipHost ^ kStunMagicCookie;
    writeBE32(xma + 4, xip);
    appendAttr(0x0020u, xma, 8);

    // MESSAGE-INTEGRITY using local ICE pwd
    if (!localIcePwd.empty()) {
        const uint16_t lenForHmac = static_cast<uint16_t>((pkt.size() - 20) + 24);
        writeBE16(pkt.data() + 2, lenForHmac);
        uint8_t hmacOut[20]{};
        unsigned int hmacLen = 20;
        HMAC(EVP_sha1(),
             localIcePwd.data(), static_cast<int>(localIcePwd.size()),
             pkt.data(), pkt.size(),
             hmacOut, &hmacLen);
        appendAttr(0x0008u, hmacOut, 20);
    }

    // FINGERPRINT
    const uint16_t lenForFp = static_cast<uint16_t>((pkt.size() - 20) + 8);
    writeBE16(pkt.data() + 2, lenForFp);
    const uint32_t crc = static_cast<uint32_t>(crc32(0L, pkt.data(), static_cast<uInt>(pkt.size()))) ^ 0x5354554Eu;
    uint8_t fpBytes[4];
    writeBE32(fpBytes, crc);
    appendAttr(0x8028u, fpBytes, 4);

    return pkt;
}

bool parseStunXorMappedAddress(const uint8_t* pkt, size_t len, std::string& outIp, uint16_t& outPort) {
    if (len < 20 || readBE32(pkt + 4) != kStunMagicCookie) return false;
    size_t pos = 20;
    while (pos + 4 <= len) {
        const uint16_t attrType = readBE16(pkt + pos);
        const uint16_t attrLen = readBE16(pkt + pos + 2);
        pos += 4;
        if (pos + attrLen > len) break;
        if (attrType == 0x0020u && attrLen >= 8 && pkt[pos + 1] == 0x01u) {
            outPort = readBE16(pkt + pos + 2) ^ static_cast<uint16_t>(kStunMagicCookie >> 16);
            const uint32_t ipHost = readBE32(pkt + pos + 4) ^ kStunMagicCookie;
            outIp = formatIpv4Net(sceNetHtonl(ipHost));
            return !outIp.empty();
        }
        pos += (attrLen + 3u) & ~3u;
    }
    return false;
}

// -----------------------------------------------------------------------------
// RFC 3711 SRTP AES-128-CM Decryption (SRTP_AES128_CM_SHA1_80)
// -----------------------------------------------------------------------------
struct SrtpDecryptor {
    bool ready = false;
    uint8_t encKey[16]{};
    uint8_t salt[14]{};
    EVP_CIPHER_CTX* cipherCtx = nullptr;

    ~SrtpDecryptor() {
        if (cipherCtx) {
            EVP_CIPHER_CTX_free(cipherCtx);
            cipherCtx = nullptr;
        }
    }

    struct SsrcState {
        bool initialized = false;
        uint16_t highestSeq = 0;
        uint32_t roc = 0;
    };
    std::unordered_map<uint32_t, SsrcState> ssrcs;

    static void aes128CtrOneShot(const uint8_t key[16], const uint8_t iv[16],
                                 const uint8_t* in, uint8_t* out, size_t len) {
        EVP_CIPHER_CTX* ctx = EVP_CIPHER_CTX_new();
        if (!ctx) return;
        int outLen = 0;
        EVP_EncryptInit_ex(ctx, EVP_aes_128_ctr(), nullptr, key, iv);
        EVP_EncryptUpdate(ctx, out, &outLen, in, static_cast<int>(len));
        EVP_CIPHER_CTX_free(ctx);
    }

    // RFC 3711 §4.3.1 Key Derivation (PRF_n with label 0x00=enc, 0x02=salt)
    void initFromMaster(const uint8_t masterKey[16], const uint8_t masterSalt[14]) {
        auto derive = [&](uint8_t label, uint8_t* dst, size_t dstLen) {
            uint8_t iv[16]{};
            std::memcpy(iv, masterSalt, 14);
            iv[7] ^= label;
            uint8_t zeros[20]{};
            aes128CtrOneShot(masterKey, iv, zeros, dst, dstLen);
        };
        derive(0x00u, encKey, 16);
        derive(0x02u, salt, 14);
        if (!cipherCtx) {
            cipherCtx = EVP_CIPHER_CTX_new();
        }
        ssrcs.clear();
        ready = (cipherCtx != nullptr);
    }

    // Zero-allocation in-place SRTP decryption directly inside rxBuf; returns plaintext RTP length (0 on error).
    size_t unprotectRtpInPlace(uint8_t* pkt, size_t pktSize) {
        if (!ready || !cipherCtx || pktSize < 22) return 0; // 12 RTP hdr + 10 auth tag minimum
        const size_t rtpLen = pktSize - 10; // strip 80-bit tag

        // Parse RTP header length
        const uint8_t v = (pkt[0] >> 6) & 0x03u;
        if (v != 2) return 0;
        const uint8_t cc = pkt[0] & 0x0Fu;
        const bool hasExt = (pkt[0] & 0x10u) != 0;
        size_t hdrLen = 12 + static_cast<size_t>(cc) * 4;
        if (hdrLen > rtpLen) return 0;
        if (hasExt) {
            if (hdrLen + 4 > rtpLen) return 0;
            const uint16_t extWords = readBE16(pkt + hdrLen + 2);
            hdrLen += 4 + static_cast<size_t>(extWords) * 4;
            if (hdrLen > rtpLen) return 0;
        }

        const uint16_t seq = readBE16(pkt + 2);
        const uint32_t ssrc = readBE32(pkt + 8);

        // Estimate 48-bit packet index (RFC 3711 §3.3.1)
        auto& st = ssrcs[ssrc];
        uint32_t roc = st.roc;
        if (!st.initialized) {
            st.initialized = true;
            st.highestSeq = seq;
            st.roc = 0;
            roc = 0;
        } else {
            const int32_t diff = static_cast<int32_t>(seq) - static_cast<int32_t>(st.highestSeq);
            if (diff > 32768) {
                roc = (st.roc > 0) ? (st.roc - 1) : 0;
            } else if (diff < -32768) {
                roc = st.roc + 1;
                st.roc = roc;
                st.highestSeq = seq;
            } else if (diff > 0) {
                st.highestSeq = seq;
            }
        }

        const uint64_t pktIndex = (static_cast<uint64_t>(roc) << 16) | seq;

        // Build 128-bit AES-CM IV = (salt << 16) XOR (ssrc << 64) XOR (index << 16)
        uint8_t iv[16]{};
        std::memcpy(iv, salt, 14);
        iv[4]  ^= static_cast<uint8_t>((ssrc >> 24) & 0xFF);
        iv[5]  ^= static_cast<uint8_t>((ssrc >> 16) & 0xFF);
        iv[6]  ^= static_cast<uint8_t>((ssrc >> 8) & 0xFF);
        iv[7]  ^= static_cast<uint8_t>(ssrc & 0xFF);
        iv[8]  ^= static_cast<uint8_t>((pktIndex >> 40) & 0xFF);
        iv[9]  ^= static_cast<uint8_t>((pktIndex >> 32) & 0xFF);
        iv[10] ^= static_cast<uint8_t>((pktIndex >> 24) & 0xFF);
        iv[11] ^= static_cast<uint8_t>((pktIndex >> 16) & 0xFF);
        iv[12] ^= static_cast<uint8_t>((pktIndex >> 8) & 0xFF);
        iv[13] ^= static_cast<uint8_t>(pktIndex & 0xFF);
        iv[14] = 0;
        iv[15] = 0;

        const size_t payloadLen = rtpLen - hdrLen;
        if (payloadLen > 0) {
            int outLen = 0;
            EVP_EncryptInit_ex(cipherCtx, EVP_aes_128_ctr(), nullptr, encKey, iv);
            EVP_EncryptUpdate(cipherCtx, pkt + hdrLen, &outLen, pkt + hdrLen, static_cast<int>(payloadLen));
        }
        return rtpLen;
    }
};

// RFC 3711 §3.4 & §4.3.2 SRTCP Sender (AES128_CM_HMAC_SHA1_80) for RTCP RR, REMB, PLI & NACK
struct SrtcpSender {
    bool ready = false;
    uint8_t encKey[16]{};
    uint8_t authKey[20]{};
    uint8_t salt[14]{};
    uint32_t srtcpIndex = 0;
    EVP_CIPHER_CTX* cipherCtx = nullptr;

    ~SrtcpSender() {
        if (cipherCtx) {
            EVP_CIPHER_CTX_free(cipherCtx);
            cipherCtx = nullptr;
        }
    }

    void initFromMaster(const uint8_t masterKey[16], const uint8_t masterSalt[14]) {
        auto derive = [&](uint8_t label, uint8_t* dst, size_t dstLen) {
            uint8_t iv[16]{};
            std::memcpy(iv, masterSalt, 14);
            iv[7] ^= label;
            uint8_t zeros[20]{};
            SrtpDecryptor::aes128CtrOneShot(masterKey, iv, zeros, dst, dstLen);
        };
        derive(0x03u, encKey, 16);
        derive(0x04u, authKey, 20);
        derive(0x05u, salt, 14);
        if (!cipherCtx) cipherCtx = EVP_CIPHER_CTX_new();
        srtcpIndex = 0;
        ready = (cipherCtx != nullptr);
    }

    std::vector<uint8_t> protectRtcp(const std::vector<uint8_t>& rtcp) {
        if (!ready || !cipherCtx || rtcp.size() < 8) return {};
        std::vector<uint8_t> out = rtcp;
        const uint32_t ssrc = readBE32(out.data() + 4);
        const uint32_t idx = (srtcpIndex++) & 0x7FFFFFFFu;

        uint8_t iv[16]{};
        std::memcpy(iv, salt, 14);
        iv[4]  ^= static_cast<uint8_t>((ssrc >> 24) & 0xFF);
        iv[5]  ^= static_cast<uint8_t>((ssrc >> 16) & 0xFF);
        iv[6]  ^= static_cast<uint8_t>((ssrc >> 8) & 0xFF);
        iv[7]  ^= static_cast<uint8_t>(ssrc & 0xFF);
        iv[10] ^= static_cast<uint8_t>((idx >> 24) & 0xFF);
        iv[11] ^= static_cast<uint8_t>((idx >> 16) & 0xFF);
        iv[12] ^= static_cast<uint8_t>((idx >> 8) & 0xFF);
        iv[13] ^= static_cast<uint8_t>(idx & 0xFF);

        if (out.size() > 8) {
            int outLen = 0;
            EVP_EncryptInit_ex(cipherCtx, EVP_aes_128_ctr(), nullptr, encKey, iv);
            EVP_EncryptUpdate(cipherCtx, out.data() + 8, &outLen, out.data() + 8, static_cast<int>(out.size() - 8));
        }

        pushBE32(out, 0x80000000u | idx);

        uint8_t hmacOut[20]{};
        unsigned int hmacLen = 20;
        HMAC(EVP_sha1(), authKey, 20, out.data(), out.size(), hmacOut, &hmacLen);
        out.insert(out.end(), hmacOut, hmacOut + 10);
        return out;
    }

    // RFC 3550 Receiver Report (PT=201) so Xbox congestion control receives accurate jitter/loss feedback
    static std::vector<uint8_t> buildReceiverReport(uint32_t senderSsrc, uint32_t mediaSsrc,
                                                    uint8_t fracLost, uint32_t cumLost,
                                                    uint32_t extHighSeq, uint32_t jitter90k) {
        std::vector<uint8_t> p;
        p.reserve(32);
        p.push_back(0x81u); // V=2, RC=1
        p.push_back(201u);  // PT=201 (RR)
        pushBE16(p, 7u);    // length = 7 words (32 bytes)
        pushBE32(p, senderSsrc);
        pushBE32(p, mediaSsrc);
        pushBE32(p, (static_cast<uint32_t>(fracLost) << 24) | (cumLost & 0x00FFFFFFu));
        pushBE32(p, extHighSeq);
        pushBE32(p, jitter90k);
        pushBE32(p, 0u); // LSR
        pushBE32(p, 0u); // DLSR
        return p;
    }

    static std::vector<uint8_t> buildPli(uint32_t senderSsrc, uint32_t mediaSsrc) {
        std::vector<uint8_t> p;
        p.reserve(12);
        p.push_back(0x81u); // V=2, FMT=1 (PLI)
        p.push_back(206u);  // PT=206 (PSFB)
        pushBE16(p, 2u);    // length = 2 words (12 bytes total)
        pushBE32(p, senderSsrc);
        pushBE32(p, mediaSsrc);
        return p;
    }

    static std::vector<uint8_t> buildNack(uint32_t senderSsrc, uint32_t mediaSsrc, uint16_t pid, uint16_t blp) {
        std::vector<uint8_t> p;
        p.reserve(16);
        p.push_back(0x81u); // V=2, FMT=1 (Generic NACK)
        p.push_back(205u);  // PT=205 (RTPFB)
        pushBE16(p, 3u);    // length = 3 words (16 bytes total)
        pushBE32(p, senderSsrc);
        pushBE32(p, mediaSsrc);
        pushBE16(p, pid);
        pushBE16(p, blp);
        return p;
    }

    static std::vector<uint8_t> buildRemb(uint32_t senderSsrc, uint32_t mediaSsrc, uint32_t bitrateBps) {
        uint8_t exp = 0;
        uint32_t mantissa = bitrateBps;
        while (mantissa > 0x3FFFFu && exp < 63) {
            mantissa >>= 1;
            exp++;
        }
        std::vector<uint8_t> p;
        p.reserve(24);
        p.push_back(0x8Fu); // V=2, FMT=15 (AFB / REMB)
        p.push_back(206u);  // PT=206 (PSFB)
        pushBE16(p, 5u);    // length = 5 words (24 bytes total)
        pushBE32(p, senderSsrc);
        pushBE32(p, 0u);    // media SSRC = 0 per REMB spec
        p.push_back('R'); p.push_back('E'); p.push_back('M'); p.push_back('B');
        p.push_back(1u);    // num SSRCs = 1
        p.push_back(static_cast<uint8_t>((exp << 2) | ((mantissa >> 16) & 0x03u)));
        p.push_back(static_cast<uint8_t>((mantissa >> 8) & 0xFFu));
        p.push_back(static_cast<uint8_t>(mantissa & 0xFFu));
        pushBE32(p, mediaSsrc);
        return p;
    }
};

// -----------------------------------------------------------------------------
// OpenSSL DTLS 1.2 + SRTP Memory-BIO Wrapper
// -----------------------------------------------------------------------------
struct DtlsContext {
    SSL_CTX* ctx = nullptr;
    SSL* ssl = nullptr;
    BIO* rbio = nullptr;
    BIO* wbio = nullptr;
    EVP_PKEY* pkey = nullptr;
    X509* cert = nullptr;
    std::string fingerprintSha256;
    bool isClient = true;
    bool handshakeDone = false;

    ~DtlsContext() {
        cleanup();
    }

    void cleanup() {
        if (ssl) {
            SSL_free(ssl); // also frees attached rbio & wbio
            ssl = nullptr;
            rbio = nullptr;
            wbio = nullptr;
        }
        if (ctx) {
            SSL_CTX_free(ctx);
            ctx = nullptr;
        }
        if (cert) {
            X509_free(cert);
            cert = nullptr;
        }
        if (pkey) {
            EVP_PKEY_free(pkey);
            pkey = nullptr;
        }
        handshakeDone = false;
    }

    bool generateSelfSignedCert() {
        EVP_PKEY_CTX* pctx = EVP_PKEY_CTX_new_id(EVP_PKEY_EC, nullptr);
        if (!pctx) return false;
        if (EVP_PKEY_keygen_init(pctx) <= 0 ||
            EVP_PKEY_CTX_set_ec_paramgen_curve_nid(pctx, NID_X9_62_prime256v1) <= 0 ||
            EVP_PKEY_keygen(pctx, &pkey) <= 0) {
            EVP_PKEY_CTX_free(pctx);
            return false;
        }
        EVP_PKEY_CTX_free(pctx);

        cert = X509_new();
        if (!cert) return false;
        X509_set_version(cert, 2);
        ASN1_INTEGER_set(X509_get_serialNumber(cert), 1);
        X509_gmtime_adj(X509_get_notBefore(cert), -86400L);
        X509_gmtime_adj(X509_get_notAfter(cert), 31536000L);
        X509_set_pubkey(cert, pkey);

        X509_NAME* name = X509_get_subject_name(cert);
        X509_NAME_add_entry_by_txt(name, "CN", MBSTRING_ASC,
                                   reinterpret_cast<const unsigned char*>("XcitedStream-Vita"), -1, -1, 0);
        X509_set_issuer_name(cert, name);
        if (X509_sign(cert, pkey, EVP_sha256()) <= 0) return false;

        uint8_t digest[EVP_MAX_MD_SIZE]{};
        unsigned int dlen = 0;
        if (X509_digest(cert, EVP_sha256(), digest, &dlen) != 1 || dlen != 32) return false;

        std::ostringstream oss;
        oss << std::uppercase << std::hex << std::setfill('0');
        for (unsigned int i = 0; i < dlen; ++i) {
            if (i > 0) oss << ':';
            oss << std::setw(2) << static_cast<int>(digest[i]);
        }
        fingerprintSha256 = oss.str();
        return true;
    }

    static int verifyAlwaysOk(int, X509_STORE_CTX*) { return 1; }

    bool initTransport(bool clientRole) {
        isClient = clientRole;
        ctx = SSL_CTX_new(DTLS_method());
        if (!ctx) return false;

        SSL_CTX_set_verify(ctx, SSL_VERIFY_PEER, verifyAlwaysOk);
        if (SSL_CTX_use_certificate(ctx, cert) != 1) return false;
        if (SSL_CTX_use_PrivateKey(ctx, pkey) != 1) return false;
        if (SSL_CTX_set_tlsext_use_srtp(ctx, "SRTP_AES128_CM_SHA1_80") != 0) return false;

        ssl = SSL_new(ctx);
        if (!ssl) return false;

        rbio = BIO_new(BIO_s_mem());
        wbio = BIO_new(BIO_s_mem());
        BIO_set_mem_eof_return(rbio, -1);
        BIO_set_mem_eof_return(wbio, -1);
        SSL_set_bio(ssl, rbio, wbio);
        SSL_set_mtu(ssl, 1200);

        if (isClient) {
            SSL_set_connect_state(ssl);
        } else {
            SSL_set_accept_state(ssl);
        }
        return true;
    }

    void feedIncoming(const uint8_t* data, size_t len) {
        if (rbio && len > 0) {
            BIO_write(rbio, data, static_cast<int>(len));
        }
    }

    std::vector<std::vector<uint8_t>> drainOutgoing() {
        std::vector<std::vector<uint8_t>> out;
        if (!wbio) return out;
        while (BIO_ctrl_pending(wbio) > 0) {
            std::vector<uint8_t> pkt(2048);
            const int n = BIO_read(wbio, pkt.data(), static_cast<int>(pkt.size()));
            if (n > 0) {
                pkt.resize(static_cast<size_t>(n));
                out.push_back(std::move(pkt));
            } else {
                break;
            }
        }
        return out;
    }

    bool stepHandshake(SrtpDecryptor& remoteSrtpOut, SrtcpSender& localSrtcpOut) {
        if (!ssl || handshakeDone) return handshakeDone;
        const int rc = SSL_do_handshake(ssl);
        if (rc == 1) {
            handshakeDone = true;
            // Export RFC 5764 SRTP keying material:
            // client_key(16) | server_key(16) | client_salt(14) | server_salt(14) = 60 bytes
            uint8_t keyMat[60]{};
            if (SSL_export_keying_material(ssl, keyMat, sizeof(keyMat),
                                           "EXTRACTOR-dtls_srtp", 19, nullptr, 0, 0) == 1) {
                const uint8_t* remoteKey  = isClient ? (keyMat + 16) : (keyMat + 0);
                const uint8_t* remoteSalt = isClient ? (keyMat + 46) : (keyMat + 32);
                const uint8_t* localKey   = isClient ? (keyMat + 0)  : (keyMat + 16);
                const uint8_t* localSalt  = isClient ? (keyMat + 32) : (keyMat + 46);
                remoteSrtpOut.initFromMaster(remoteKey, remoteSalt);
                localSrtcpOut.initFromMaster(localKey, localSalt);
                LOG_INFO("VitaWebRTC", "DTLS 1.2 + SRTP/SRTCP keys exported (" +
                                           std::string(isClient ? "client" : "server") + ")");
            } else {
                LOG_ERROR("VitaWebRTC", "SSL_export_keying_material failed");
            }
            return true;
        }
        return false;
    }

    int readAppData(uint8_t* buf, size_t maxLen) {
        if (!ssl || !handshakeDone) return 0;
        const int n = SSL_read(ssl, buf, static_cast<int>(maxLen));
        return (n > 0) ? n : 0;
    }

    bool writeAppData(const uint8_t* data, size_t len) {
        if (!ssl || !handshakeDone || len == 0) return false;
        return SSL_write(ssl, data, static_cast<int>(len)) > 0;
    }
};

// -----------------------------------------------------------------------------
// Minimal RFC 4960 SCTP + RFC 8832 DCEP Engine (for WebRTC DataChannels)
// -----------------------------------------------------------------------------
class MiniSctp {
public:
    using SendRawFn = std::function<void(const uint8_t*, size_t)>;
    using OnChannelOpenFn = std::function<void(uint16_t sid, const std::string& label)>;
    using OnChannelMsgFn = std::function<void(uint16_t sid, uint32_t ppid, const uint8_t* data, size_t len)>;

    void init(uint16_t localPort, uint16_t remotePort, SendRawFn sendFn,
              OnChannelOpenFn openFn, OnChannelMsgFn msgFn) {
        localPort_ = localPort;
        remotePort_ = remotePort;
        sendRaw_ = std::move(sendFn);
        onOpen_ = std::move(openFn);
        onMsg_ = std::move(msgFn);

        uint8_t rnd[8];
        randomBytes(rnd, sizeof(rnd));
        myVerTag_ = readBE32(rnd);
        if (myVerTag_ == 0) myVerTag_ = 0x12345678u;
        nextTsn_ = readBE32(rnd + 4);
        peerVerTag_ = 0;
        established_ = false;
        hasPeerTsn_ = false;
        streams_.clear();
        reassembly_.clear();
    }

    bool isEstablished() const { return established_; }

    void sendInit() {
        std::vector<uint8_t> chunk;
        chunk.push_back(1); // INIT
        chunk.push_back(0);
        pushBE16(chunk, 20);
        pushBE32(chunk, myVerTag_);
        pushBE32(chunk, 262144u); // a_rwnd = 256 KB
        pushBE16(chunk, 64);      // outbound streams
        pushBE16(chunk, 64);      // inbound streams
        pushBE32(chunk, nextTsn_);
        sendPacket(0, chunk);
    }

    // Opens a WebRTC DataChannel via RFC 8832 DCEP DATA_CHANNEL_OPEN
    void openDataChannel(uint16_t sid, const std::string& label, const std::string& protocol, bool unordered) {
        StreamInfo& info = streams_[sid];
        info.label = label;
        info.protocol = protocol;
        info.unordered = unordered;
        info.openSent = true;

        std::vector<uint8_t> dcep;
        dcep.push_back(0x03u); // DATA_CHANNEL_OPEN
        dcep.push_back(unordered ? 0x80u : 0x00u); // RELIABLE_UNORDERED vs RELIABLE
        pushBE16(dcep, 0);     // priority
        pushBE32(dcep, 0);     // reliability param
        pushBE16(dcep, static_cast<uint16_t>(label.size()));
        pushBE16(dcep, static_cast<uint16_t>(protocol.size()));
        dcep.insert(dcep.end(), label.begin(), label.end());
        dcep.insert(dcep.end(), protocol.begin(), protocol.end());

        sendData(sid, kPpidDcep, dcep.data(), dcep.size(), false);
    }

    void sendText(uint16_t sid, const std::string& text) {
        sendData(sid, kPpidString, reinterpret_cast<const uint8_t*>(text.data()), text.size(), false);
    }

    void sendBinary(uint16_t sid, const uint8_t* data, size_t len, bool unordered) {
        sendData(sid, kPpidBinary, data, len, unordered);
    }

    void handleIncoming(const uint8_t* pkt, size_t len) {
        if (len < 12) return;
        // Verify CRC32C? (already protected by DTLS AEAD/HMAC; parse chunks cleanly)
        size_t pos = 12;
        bool needSack = false;

        while (pos + 4 <= len) {
            const uint8_t type = pkt[pos];
            const uint8_t flags = pkt[pos + 1];
            const uint16_t clen = readBE16(pkt + pos + 2);
            if (clen < 4 || pos + clen > len) break;

            const uint8_t* cdata = pkt + pos;
            if (type == 1 && clen >= 20) {
                // Peer sent INIT -> reply INIT-ACK with small state cookie
                peerVerTag_ = readBE32(cdata + 4);
                const uint32_t peerInitTsn = readBE32(cdata + 16);
                peerCumTsn_ = peerInitTsn - 1u;
                hasPeerTsn_ = true;

                std::vector<uint8_t> ack;
                ack.push_back(2); // INIT-ACK
                ack.push_back(0);
                pushBE16(ack, 28); // 20 header + 8 cookie param
                pushBE32(ack, myVerTag_);
                pushBE32(ack, 262144u);
                pushBE16(ack, 64);
                pushBE16(ack, 64);
                pushBE32(ack, nextTsn_);
                // State Cookie parameter (type 7, len 8, 4-byte cookie)
                pushBE16(ack, 7);
                pushBE16(ack, 8);
                pushBE32(ack, 0x58434954u);
                sendPacket(peerVerTag_, ack);
            } else if (type == 2 && clen >= 20) {
                // Peer sent INIT-ACK -> extract State Cookie (param type 7) and send COOKIE-ECHO
                peerVerTag_ = readBE32(cdata + 4);
                const uint32_t peerInitTsn = readBE32(cdata + 16);
                peerCumTsn_ = peerInitTsn - 1u;
                hasPeerTsn_ = true;

                size_t p = 20;
                while (p + 4 <= clen) {
                    const uint16_t ptype = readBE16(cdata + p);
                    const uint16_t plen = readBE16(cdata + p + 2);
                    if (plen < 4 || p + plen > clen) break;
                    if (ptype == 7) {
                        std::vector<uint8_t> ce;
                        ce.push_back(10); // COOKIE-ECHO
                        ce.push_back(0);
                        pushBE16(ce, static_cast<uint16_t>(plen)); // 4 + cookie payload
                        ce.insert(ce.end(), cdata + p + 4, cdata + p + plen);
                        sendPacket(peerVerTag_, ce);
                        break;
                    }
                    p += (plen + 3u) & ~3u;
                }
            } else if (type == 10) {
                // COOKIE-ECHO -> send COOKIE-ACK & mark established
                std::vector<uint8_t> ca = {11, 0, 0, 4};
                sendPacket(peerVerTag_, ca);
                established_ = true;
            } else if (type == 11) {
                // COOKIE-ACK -> association established!
                established_ = true;
            } else if (type == 4) {
                // HEARTBEAT -> echo back as HEARTBEAT-ACK (type 5)
                std::vector<uint8_t> hb(cdata, cdata + clen);
                hb[0] = 5;
                sendPacket(peerVerTag_, hb);
            } else if (type == 0 && clen >= 16) {
                // DATA chunk
                const uint32_t tsn = readBE32(cdata + 4);
                const uint16_t sid = readBE16(cdata + 8);
                const uint32_t ppid = readBE32(cdata + 12);
                const bool isB = (flags & 0x02u) != 0;
                const bool isE = (flags & 0x01u) != 0;

                if (!hasPeerTsn_ || static_cast<int32_t>(tsn - peerCumTsn_) > 0) {
                    peerCumTsn_ = tsn;
                    hasPeerTsn_ = true;
                }
                needSack = true;

                const uint8_t* payload = cdata + 16;
                const size_t payloadLen = clen - 16;

                if (isB && isE) {
                    deliverPayload(sid, ppid, payload, payloadLen);
                } else {
                    auto& buf = reassembly_[sid];
                    if (isB) buf.clear();
                    buf.insert(buf.end(), payload, payload + payloadLen);
                    if (isE) {
                        deliverPayload(sid, ppid, buf.data(), buf.size());
                        buf.clear();
                    }
                }
            }

            pos += (clen + 3u) & ~3u;
        }

        if (needSack && established_) {
            sendSack();
        }
    }

private:
    struct StreamInfo {
        std::string label;
        std::string protocol;
        bool unordered = false;
        bool openSent = false;
        bool openAcked = false;
        uint16_t nextSsn = 0;
    };

    void deliverPayload(uint16_t sid, uint32_t ppid, const uint8_t* data, size_t len) {
        if (ppid == kPpidDcep && len >= 1) {
            if (data[0] == 0x02u) {
                // DATA_CHANNEL_ACK
                auto& info = streams_[sid];
                if (!info.openAcked) {
                    info.openAcked = true;
                    if (onOpen_) onOpen_(sid, info.label);
                }
            } else if (data[0] == 0x03u && len >= 12) {
                // Peer initiated DATA_CHANNEL_OPEN -> reply DATA_CHANNEL_ACK
                const uint16_t labelLen = readBE16(data + 8);
                std::string lbl;
                if (12u + labelLen <= len) {
                    lbl.assign(reinterpret_cast<const char*>(data + 12), labelLen);
                }
                auto& info = streams_[sid];
                info.label = lbl;
                info.openAcked = true;
                uint8_t ackByte = 0x02u;
                sendData(sid, kPpidDcep, &ackByte, 1, false);
                if (onOpen_) onOpen_(sid, lbl);
            }
            return;
        }

        // If peer starts sending data on a channel we opened before ACK arrived, consider it open
        auto it = streams_.find(sid);
        if (it != streams_.end() && it->second.openSent && !it->second.openAcked) {
            it->second.openAcked = true;
            if (onOpen_) onOpen_(sid, it->second.label);
        }

        if (onMsg_) {
            onMsg_(sid, ppid, data, len);
        }
    }

    void sendData(uint16_t sid, uint32_t ppid, const uint8_t* data, size_t len, bool unordered) {
        if (!established_) return;
        constexpr size_t kMaxChunkPayload = 1000;
        auto& st = streams_[sid];
        const uint16_t ssn = unordered ? 0u : st.nextSsn++;

        size_t offset = 0;
        do {
            const size_t piece = std::min(kMaxChunkPayload, len - offset);
            const bool isFirst = (offset == 0);
            const bool isLast = (offset + piece >= len);
            uint8_t flags = 0;
            if (unordered) flags |= 0x04u; // U
            if (isFirst)   flags |= 0x02u; // B
            if (isLast)    flags |= 0x01u; // E

            std::vector<uint8_t> chunk;
            chunk.reserve(16 + piece);
            chunk.push_back(0); // DATA
            chunk.push_back(flags);
            pushBE16(chunk, static_cast<uint16_t>(16 + piece));
            pushBE32(chunk, nextTsn_++);
            pushBE16(chunk, sid);
            pushBE16(chunk, ssn);
            pushBE32(chunk, ppid);
            if (piece > 0 && data) {
                chunk.insert(chunk.end(), data + offset, data + offset + piece);
            }
            sendPacket(peerVerTag_, chunk);
            offset += piece;
        } while (offset < len);
    }

    void sendSack() {
        std::vector<uint8_t> sack;
        sack.push_back(3); // SACK
        sack.push_back(0);
        pushBE16(sack, 16);
        pushBE32(sack, peerCumTsn_);
        pushBE32(sack, 262144u); // a_rwnd
        pushBE16(sack, 0);       // gap ack blocks
        pushBE16(sack, 0);       // duplicate tsns
        sendPacket(peerVerTag_, sack);
    }

    void sendPacket(uint32_t verTag, const std::vector<uint8_t>& chunk) {
        if (!sendRaw_) return;
        std::vector<uint8_t> pkt;
        pkt.reserve(12 + chunk.size() + 3);
        pushBE16(pkt, localPort_);
        pushBE16(pkt, remotePort_);
        pushBE32(pkt, verTag);
        pushBE32(pkt, 0); // CRC32C placeholder
        pkt.insert(pkt.end(), chunk.begin(), chunk.end());
        while (pkt.size() % 4 != 0) pkt.push_back(0);

        const uint32_t crc = sctpCrc32c(pkt.data(), pkt.size());
        writeLE32(pkt.data() + 8, crc); // RFC 4960 checksum is little-endian!
        sendRaw_(pkt.data(), pkt.size());
    }

    uint16_t localPort_ = 5000;
    uint16_t remotePort_ = 5000;
    uint32_t myVerTag_ = 0;
    uint32_t peerVerTag_ = 0;
    uint32_t nextTsn_ = 1;
    uint32_t peerCumTsn_ = 0;
    bool hasPeerTsn_ = false;
    bool established_ = false;

    SendRawFn sendRaw_;
    OnChannelOpenFn onOpen_;
    OnChannelMsgFn onMsg_;

    std::unordered_map<uint16_t, StreamInfo> streams_;
    std::unordered_map<uint16_t, std::vector<uint8_t>> reassembly_;
};

// -----------------------------------------------------------------------------
// WebRTC SDP Offer Generator & Remote SDP Parser
// -----------------------------------------------------------------------------
std::string buildVitaOfferSdp(const std::string& iceUfrag,
                              const std::string& icePwd,
                              const std::string& fpSha256,
                              uint16_t sctpPort) {
    std::ostringstream s;
    s << "v=0\r\n"
      << "o=- 4242424242 2 IN IP4 127.0.0.1\r\n"
      << "s=-\r\n"
      << "t=0 0\r\n"
      << "a=group:BUNDLE 0 1 2\r\n"
      << "a=msid-semantic: WMS\r\n"
      // Video (mid 0) - 720p H.264 RecvOnly
      << "m=video 9 UDP/TLS/RTP/SAVPF 96 98 100\r\n"
      << "c=IN IP4 0.0.0.0\r\n"
      << "a=rtcp:9 IN IP4 0.0.0.0\r\n"
      << "a=ice-ufrag:" << iceUfrag << "\r\n"
      << "a=ice-pwd:" << icePwd << "\r\n"
      << "a=ice-options:trickle\r\n"
      << "a=fingerprint:sha-256 " << fpSha256 << "\r\n"
      << "a=setup:actpass\r\n"
      << "a=mid:0\r\n"
      << "a=recvonly\r\n"
      << "a=rtcp-mux\r\n"
      << "a=rtcp-rsize\r\n"
      << "a=rtpmap:96 H264/90000\r\n"
      << "a=rtcp-fb:96 nack\r\n"
      << "a=rtcp-fb:96 nack pli\r\n"
      << "a=rtcp-fb:96 goog-remb\r\n"
      << "a=fmtp:96 level-asymmetry-allowed=1;packetization-mode=1;profile-level-id=64001f\r\n"
      << "a=rtpmap:98 H264/90000\r\n"
      << "a=rtcp-fb:98 nack\r\n"
      << "a=rtcp-fb:98 nack pli\r\n"
      << "a=rtcp-fb:98 goog-remb\r\n"
      << "a=fmtp:98 level-asymmetry-allowed=1;packetization-mode=1;profile-level-id=4d001f\r\n"
      << "a=rtpmap:100 H264/90000\r\n"
      << "a=rtcp-fb:100 nack\r\n"
      << "a=rtcp-fb:100 nack pli\r\n"
      << "a=rtcp-fb:100 goog-remb\r\n"
      << "a=fmtp:100 level-asymmetry-allowed=1;packetization-mode=1;profile-level-id=42e01f\r\n"
      // Audio (mid 1) - Opus 48kHz stereo RecvOnly
      << "m=audio 9 UDP/TLS/RTP/SAVPF 111\r\n"
      << "c=IN IP4 0.0.0.0\r\n"
      << "a=rtcp:9 IN IP4 0.0.0.0\r\n"
      << "a=ice-ufrag:" << iceUfrag << "\r\n"
      << "a=ice-pwd:" << icePwd << "\r\n"
      << "a=ice-options:trickle\r\n"
      << "a=fingerprint:sha-256 " << fpSha256 << "\r\n"
      << "a=setup:actpass\r\n"
      << "a=mid:1\r\n"
      << "a=recvonly\r\n"
      << "a=rtcp-mux\r\n"
      << "a=rtpmap:111 opus/48000/2\r\n"
      << "a=fmtp:111 minptime=10;useinbandfec=1;stereo=1\r\n"
      // DataChannel SCTP (mid 2)
      << "m=application 9 UDP/DTLS/SCTP webrtc-datachannel\r\n"
      << "c=IN IP4 0.0.0.0\r\n"
      << "a=ice-ufrag:" << iceUfrag << "\r\n"
      << "a=ice-pwd:" << icePwd << "\r\n"
      << "a=ice-options:trickle\r\n"
      << "a=fingerprint:sha-256 " << fpSha256 << "\r\n"
      << "a=setup:actpass\r\n"
      << "a=mid:2\r\n"
      << "a=sctp-port:" << sctpPort << "\r\n"
      << "a=max-message-size:262144\r\n";
    return s.str();
}

struct ParsedRemoteSdp {
    std::string iceUfrag;
    std::string icePwd;
    std::string setup = "passive"; // default: Xbox is passive -> Vita is active DTLS client
    uint16_t sctpPort = 5000;
    std::vector<RemoteIceCandidate> embeddedCandidates;
};

ParsedRemoteSdp parseRemoteSdp(const std::string& sdp) {
    ParsedRemoteSdp out;
    std::istringstream iss(sdp);
    std::string line;
    while (std::getline(iss, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.rfind("a=ice-ufrag:", 0) == 0 && out.iceUfrag.empty()) {
            out.iceUfrag = line.substr(12);
        } else if (line.rfind("a=ice-pwd:", 0) == 0 && out.icePwd.empty()) {
            out.icePwd = line.substr(10);
        } else if (line.rfind("a=setup:", 0) == 0) {
            out.setup = line.substr(8);
        } else if (line.rfind("a=sctp-port:", 0) == 0) {
            const int p = std::atoi(line.substr(12).c_str());
            if (p > 0 && p <= 65535) out.sctpPort = static_cast<uint16_t>(p);
        } else if (line.rfind("a=candidate:", 0) == 0) {
            RemoteIceCandidate rc;
            rc.candidate = line.substr(2);
            rc.sdpMid = "0";
            rc.sdpMLineIndex = 0;
            out.embeddedCandidates.push_back(std::move(rc));
        }
    }
    return out;
}

} // namespace

// -----------------------------------------------------------------------------
// VitaWebRtcSession Implementation
// -----------------------------------------------------------------------------
VitaWebRtcSession::VitaWebRtcSession() = default;

VitaWebRtcSession::~VitaWebRtcSession() {
    stop();
}

void VitaWebRtcSession::setState(SessionState st, const std::string& msg) {
    state_.store(st);
    {
        std::lock_guard<std::mutex> lock(statusMutex_);
        statusText_ = msg;
    }
    LOG_INFO("VitaSession", msg);
    if (onState_) {
        onState_(st, msg);
    }
}

std::string VitaWebRtcSession::statusText() const {
    std::lock_guard<std::mutex> lock(statusMutex_);
    return statusText_;
}

StreamStats VitaWebRtcSession::getStats() const {
    StreamStats st;
    {
        std::lock_guard<std::mutex> lock(statsMutex_);
        st = stats_;
    }
    const RtpMetrics rm = h264_.getMetrics();
    st.jitterMs = rm.jitterMs;
    st.framesDropped = rm.framesDropped;
    const uint64_t total = rm.packetsReceived + rm.packetsLost;
    if (total > 0) {
        st.packetLossPct = 100.0 * static_cast<double>(rm.packetsLost) / static_cast<double>(total);
    }
    st.codecName = "H.264";
    st.hardwareDecodeActive = true;
    st.unorderedInputActive = true;
    return st;
}

VitaWebRtcSession::LiveDiagnostics VitaWebRtcSession::getDiagnostics(bool resetPeaks) {
    LiveDiagnostics d{};
    {
        std::lock_guard<std::mutex> lock(statsMutex_);
        d.bitrateMbps = stats_.bitrateMbps;
        d.rembMbps = stats_.rembMbps;
        d.nacksSent = stats_.nacksSent;
        d.idrRequests = stats_.keyframeRequests;
        d.iceType = stats_.iceCandidateType;
    }
    d.rtp = h264_.getMetrics(resetPeaks);
    d.loss1sPct = loss1sPct_.load(std::memory_order_relaxed);
    d.targetKbps = targetBitrateKbps_.load(std::memory_order_relaxed);
    d.maxUdpGapMs = resetPeaks ? maxUdpGapMs_.exchange(0.0, std::memory_order_relaxed)
                               : maxUdpGapMs_.load(std::memory_order_relaxed);
    d.maxUdpBurst = resetPeaks ? maxUdpBurst_.exchange(0, std::memory_order_relaxed)
                               : maxUdpBurst_.load(std::memory_order_relaxed);
    return d;
}

void VitaWebRtcSession::requestKeyframe(bool) {
    keyframeRequested_.store(true);
}

void VitaWebRtcSession::sendGuideButtonPulse() {
    guidePulsePending_.store(true);
}

void VitaWebRtcSession::setTargetBitrateKbps(uint32_t kbps) {
    targetBitrateKbps_.store(std::clamp<uint32_t>(kbps, 2500u, 15000u));
}

bool VitaWebRtcSession::startRemotePlay(XboxAuth* auth, const std::string& serverId, const AppConfig& config) {
    stop();
    if (!auth || serverId.empty()) return false;
    stopRequested_.store(false);
    keyframeRequested_.store(false);
    guidePulsePending_.store(false);
    targetBitrateKbps_.store(std::clamp<uint32_t>(config.video.maxBitrateKbps, 2500u, 15000u));
    {
        std::lock_guard<std::mutex> lock(statsMutex_);
        stats_ = {};
    }
    loss1sPct_.store(0.0, std::memory_order_relaxed);
    maxUdpGapMs_.store(0.0, std::memory_order_relaxed);
    maxUdpBurst_.store(0, std::memory_order_relaxed);
    // Pin WebRTC UDP/SRTP/SCTP worker to User CPU Core 1 (priority 0x64) so it never competes
    // with 60 Hz vita2d rendering (Core 0) or SceAvcdec hardware video decoding (Core 2)!
    workerThread_.start("XcitedWebRTC", [this, auth, serverId, config]() {
        runSession(auth, serverId, config);
    }, 1024 * 1024, 0x64, SCE_KERNEL_CPU_MASK_USER_1);
    return true;
}

void VitaWebRtcSession::stop(bool skipRemoteStop) {
    stopRequested_.store(true);
    if (workerThread_.joinable()) {
        workerThread_.join();
    }
    if (!sessionHandle_.sessionId.empty()) {
        if (!skipRemoteStop && isNetworkConnected()) {
            VideoSettings vs{};
            vs.resolution = ResolutionTier::Res720p;
            gssv_.stopSession(sessionHandle_, vs);
        }
        sessionHandle_ = {};
    }
    if (state_.load() != SessionState::Error) {
        setState(SessionState::Disconnected, "Disconnected");
    }
}

void VitaWebRtcSession::runSession(XboxAuth* auth, std::string serverId, AppConfig config) {
    // Force Vita-optimal 720p H.264 profile (up to 10 Mbps on Vita Wi-Fi)
    config.video.resolution = ResolutionTier::Res720p;
    config.video.maxBitrateKbps = std::clamp<uint32_t>(config.video.maxBitrateKbps, 3000u, 15000u);

    auto sleepInterruptible = [this](int ms) -> bool {
        int left = ms;
        while (left > 0 && !stopRequested_.load()) {
            const int step = std::min(left, 25);
            sceKernelDelayThread(static_cast<SceUInt>(step) * 1000u);
            left -= step;
        }
        return !stopRequested_.load();
    };

    int udpSock = -1;
    auto closeSock = [&]() {
        if (udpSock >= 0) {
            sceNetSocketClose(udpSock);
            udpSock = -1;
        }
    };

    // Dedicated background thread for 30-second HTTPS GSSV keepalives so synchronous
    // TLS/HTTP round-trips NEVER stall the real-time Core 1 UDP/SRTP packet drain!
    std::atomic<bool> keepaliveStop{false};
    VitaThread keepaliveThread;
    auto stopKeepalive = [&]() {
        keepaliveStop.store(true);
        keepaliveThread.join();
    };

    try {
        // 1. Validate Xbox xHome streaming token
        setState(SessionState::Authenticating, "Validating Xbox xHome token...");
        StreamingToken token = auth->state().xHomeToken;
        std::string err;
        if (!token.valid()) {
            if (!auth->refreshStreamingTokens(err)) {
                setState(SessionState::Error, "Token refresh failed: " + err);
                return;
            }
            token = auth->state().xHomeToken;
            if (!token.valid()) {
                setState(SessionState::Error, "No valid Xbox Remote Play token.");
                return;
            }
        }
        if (stopRequested_.load()) return;

        // 2. Start GSSV xHome session
        setState(SessionState::Provisioning, "Waking & provisioning Xbox...");
        if (!gssv_.startSession(StreamMode::RemotePlay, token, serverId, config, sessionHandle_, err)) {
            setState(SessionState::Error, "Start session failed: " + err);
            return;
        }
        if (stopRequested_.load()) return;

        // 3. Poll until Provisioned (handling ReadyToConnect MSAL auth)
        bool msalSent = false;
        bool provisioned = false;
        for (int attempt = 0; attempt < 240 && !stopRequested_.load(); ++attempt) {
            std::string st;
            err.clear();
            if (!gssv_.pollSessionState(sessionHandle_, config.video, st, err)) {
                setState(SessionState::Error, "Provision poll failed: " + err);
                return;
            }
            if (st == "Provisioned") {
                provisioned = true;
                break;
            } else if (st == "ReadyToConnect") {
                if (!msalSent) {
                    setState(SessionState::WaitingForConsoleAuth, "Authorizing console (MSAL)...");
                    std::string lpt;
                    if (!auth->acquireMsalTransferToken(lpt, err) ||
                        !gssv_.sendMsalConnect(sessionHandle_, config.video, lpt, err)) {
                        setState(SessionState::Error, "MSAL auth failed: " + err);
                        return;
                    }
                    msalSent = true;
                    setState(SessionState::Provisioning, "Console authorized, waiting for stream...");
                }
            } else if (st == "Failed" || st == "Error") {
                setState(SessionState::Error, err.empty() ? "Xbox rejected session." : err);
                return;
            } else {
                setState(SessionState::Provisioning, "Provisioning (" + st + ")...");
            }
            if (!sleepInterruptible(500)) return;
        }
        if (!provisioned || stopRequested_.load()) {
            if (!stopRequested_.load()) setState(SessionState::Error, "Timed out waiting for Xbox.");
            return;
        }

        // 4. Bind non-blocking SceNet UDP socket & generate DTLS ECDSA cert
        setState(SessionState::NegotiatingWebRTC, "Generating DTLS cert & SDP offer...");
        udpSock = sceNetSocket("XcitedWebRTC", SCE_NET_AF_INET, SCE_NET_SOCK_DGRAM, SCE_NET_IPPROTO_UDP);
        if (udpSock < 0) {
            setState(SessionState::Error, "sceNetSocket UDP failed: " + std::to_string(udpSock));
            return;
        }
        int nonBlock = 1;
        sceNetSetsockopt(udpSock, SCE_NET_SOL_SOCKET, SCE_NET_SO_NBIO, &nonBlock, sizeof(nonBlock));
        int rcvBuf = 1024 * 1024;
        sceNetSetsockopt(udpSock, SCE_NET_SOL_SOCKET, SCE_NET_SO_RCVBUF, &rcvBuf, sizeof(rcvBuf));
        int sndBuf = 256 * 1024;
        sceNetSetsockopt(udpSock, SCE_NET_SOL_SOCKET, SCE_NET_SO_SNDBUF, &sndBuf, sizeof(sndBuf));
        // DSCP EF (0xB8) maps to WMM Voice/Video high-priority queue on Wi-Fi routers
        int ipTos = 0xB8;
        sceNetSetsockopt(udpSock, SCE_NET_IPPROTO_IP, SCE_NET_IP_TOS, &ipTos, sizeof(ipTos));

        SceNetSockaddrIn bindAddr{};
        bindAddr.sin_len = sizeof(bindAddr);
        bindAddr.sin_family = SCE_NET_AF_INET;
        bindAddr.sin_addr.s_addr = SCE_NET_INADDR_ANY;
        bindAddr.sin_port = 0;
        if (sceNetBind(udpSock, reinterpret_cast<SceNetSockaddr*>(&bindAddr), sizeof(bindAddr)) < 0) {
            closeSock();
            setState(SessionState::Error, "UDP bind failed");
            return;
        }

        SceNetSockaddrIn boundAddr{};
        unsigned int boundLen = sizeof(boundAddr);
        sceNetGetsockname(udpSock, reinterpret_cast<SceNetSockaddr*>(&boundAddr), &boundLen);
        const uint16_t localUdpPort = sceNetNtohs(boundAddr.sin_port);
        const std::string localIp = getLocalIpv4();

        DtlsContext dtls;
        if (!dtls.generateSelfSignedCert()) {
            closeSock();
            setState(SessionState::Error, "Failed to generate DTLS ECDSA certificate");
            return;
        }

        const std::string localUfrag = randomAlnum(8);
        const std::string localPwd = randomAlnum(24);
        constexpr uint16_t kLocalSctpPort = 5000;

        const std::string rawOffer = buildVitaOfferSdp(localUfrag, localPwd, dtls.fingerprintSha256, kLocalSctpPort);
        const std::string tunedOffer = SdpUtils::tuneLocalOfferSdp(rawOffer, config.video, config.audio);

        std::string answerSdp;
        if (!gssv_.exchangeSdp(sessionHandle_, config.video, tunedOffer, answerSdp, err)) {
            closeSock();
            setState(SessionState::Error, "SDP exchange failed: " + err);
            return;
        }
        if (stopRequested_.load()) { closeSock(); return; }

        const ParsedRemoteSdp remoteSdp = parseRemoteSdp(answerSdp);
        const bool vitaIsDtlsClient = (remoteSdp.setup != "active");
        if (!dtls.initTransport(vitaIsDtlsClient)) {
            closeSock();
            setState(SessionState::Error, "DTLS init failed");
            return;
        }

        // 5. Gather local host (+ optional STUN srflx) candidate and exchange ICE with GSSV
        setState(SessionState::ConnectingICE, "Exchanging ICE candidates...");
        std::vector<RemoteIceCandidate> localCands;
        if (!localIp.empty()) {
            RemoteIceCandidate hostCand;
            hostCand.candidate = "candidate:1 1 udp 2122260223 " + localIp + " " +
                                 std::to_string(localUdpPort) + " typ host generation 0";
            hostCand.sdpMid = "0";
            hostCand.sdpMLineIndex = 0;
            localCands.push_back(hostCand);
        }

        // Quick 350ms STUN query to Google STUN for NAT traversal (srflx) if not on same LAN
        {
            const int rid = sceNetResolverCreate("XcitedStun", nullptr, 0);
            SceNetInAddr stunAddr{};
            if (rid >= 0) {
                if (sceNetResolverStartNtoa(rid, "stun.l.google.com", &stunAddr, 0, 0, 0) >= 0) {
                    uint8_t tx[12];
                    auto stunReq = buildStunBindingRequest("", "", 1ull, false, tx);
                    SceNetSockaddrIn sa{};
                    sa.sin_len = sizeof(sa);
                    sa.sin_family = SCE_NET_AF_INET;
                    sa.sin_addr = stunAddr;
                    sa.sin_port = sceNetHtons(19302);
                    sceNetSendto(udpSock, stunReq.data(), stunReq.size(), 0,
                                 reinterpret_cast<SceNetSockaddr*>(&sa), sizeof(sa));

                    const double tStart = steadyNowMs();
                    uint8_t buf[512];
                    while (steadyNowMs() - tStart < 350.0 && !stopRequested_.load()) {
                        SceNetSockaddrIn from{};
                        unsigned int flen = sizeof(from);
                        const int n = sceNetRecvfrom(udpSock, buf, sizeof(buf), 0,
                                                     reinterpret_cast<SceNetSockaddr*>(&from), &flen);
                        if (n >= 20 && readBE16(buf) == kStunBindingResponse) {
                            std::string pubIp;
                            uint16_t pubPort = 0;
                            if (parseStunXorMappedAddress(buf, static_cast<size_t>(n), pubIp, pubPort)) {
                                RemoteIceCandidate srflx;
                                srflx.candidate = "candidate:2 1 udp 1686052607 " + pubIp + " " +
                                                  std::to_string(pubPort) + " typ srflx raddr " +
                                                  localIp + " rport " + std::to_string(localUdpPort) + " generation 0";
                                srflx.sdpMid = "0";
                                srflx.sdpMLineIndex = 0;
                                localCands.push_back(srflx);
                                LOG_INFO("VitaWebRTC", "STUN srflx candidate: " + pubIp + ":" + std::to_string(pubPort));
                                break;
                            }
                        }
                        sceKernelDelayThread(10000);
                    }
                }
                sceNetResolverDestroy(rid);
            }
        }

        std::vector<RemoteIceCandidate> rawRemote;
        if (!gssv_.exchangeIce(sessionHandle_, config.video, localCands, rawRemote, err)) {
            closeSock();
            setState(SessionState::Error, "ICE exchange failed: " + err);
            return;
        }
        if (stopRequested_.load()) { closeSock(); return; }

        // Combine SDP-embedded + HTTP ICE candidates and expand Xbox Teredo IPv6 -> direct IPv4!
        rawRemote.insert(rawRemote.end(), remoteSdp.embeddedCandidates.begin(), remoteSdp.embeddedCandidates.end());
        const auto expanded = SdpUtils::expandRemoteCandidates(rawRemote);

        std::vector<UdpEndpoint> peers;
        for (const auto& c : expanded) {
            UdpEndpoint ep;
            if (parseIceCandidateLine(c.candidate, ep)) {
                if (std::find(peers.begin(), peers.end(), ep) == peers.end()) {
                    peers.push_back(ep);
                }
            }
        }
        if (peers.empty()) {
            closeSock();
            setState(SessionState::Error, "No IPv4 ICE candidates received from Xbox.");
            return;
        }
        LOG_INFO("VitaWebRTC", "Probing " + std::to_string(peers.size()) + " Xbox IPv4 ICE endpoints...");

        auto sendUdp = [&](const UdpEndpoint& ep, const uint8_t* data, size_t len) {
            SceNetSockaddrIn dst{};
            dst.sin_len = sizeof(dst);
            dst.sin_family = SCE_NET_AF_INET;
            dst.sin_addr.s_addr = ep.ipv4Net;
            dst.sin_port = sceNetHtons(ep.portHost);
            sceNetSendto(udpSock, data, len, 0, reinterpret_cast<SceNetSockaddr*>(&dst), sizeof(dst));
        };

        // 6. Main ICE + DTLS + SRTP + SCTP + Xbox DataChannel Event Loop!
        setState(SessionState::ConnectingICE, "Establishing ICE/DTLS/SRTP link...");

        uint8_t tbRaw[8];
        randomBytes(tbRaw, 8);
        const uint64_t tieBreaker = (static_cast<uint64_t>(readBE32(tbRaw)) << 32) | readBE32(tbRaw + 4);
        const std::string stunUser = remoteSdp.iceUfrag + ":" + localUfrag;

        UdpEndpoint activePeer{};
        bool iceConnected = false;
        bool sctpInitSent = false;
        bool channelsOpened = false;
        bool handshakeSent = false;
        bool handshakeDone = false;
        bool clientMetaSent = false;

        constexpr uint16_t kSidControl = 0;
        constexpr uint16_t kSidMessage = 2;
        constexpr uint16_t kSidInput   = 4;
        constexpr uint16_t kSidChat    = 6;

        bool controlOpen = false;
        bool messageOpen = false;
        bool inputOpen = false;

        SrtpDecryptor remoteSrtp;
        SrtcpSender localSrtcp;
        MiniSctp sctp;

        constexpr uint32_t kVitaRtcpSenderSsrc = 0x58564954u; // "XVIT"
        uint32_t remoteVideoSsrc = 0;
        bool hasLastVidSeq = false;
        uint16_t lastVidSeq = 0;
        uint32_t vidSeqCycles = 0;
        // Zero-allocation fixed array for pending missing video seqs (2 ms grace + instant flush on RTP Marker!)
        struct PendingNack {
            uint16_t seq = 0;
            double addedMs = 0.0;
        };
        PendingNack pendingNacks[32]{};
        size_t pendingNackCount = 0;
        double lastNackFlushMs = 0.0;
        double lastH264TickMs = 0.0;
        uint32_t adaptiveKbps = std::min<uint32_t>(targetBitrateKbps_.load(), 6000u);
        double lastRembMs = 0.0;
        uint64_t lastAdaptLost = 0;
        uint64_t lastAdaptRecv = 0;
        uint64_t lastAdaptGapDrops = 0;
        int cleanAdaptSecs = 0;

        auto sendSrtcp = [&](const std::vector<uint8_t>& rtcpPkt) {
            if (!iceConnected || !localSrtcp.ready) return;
            auto enc = localSrtcp.protectRtcp(rtcpPkt);
            if (!enc.empty()) sendUdp(activePeer, enc.data(), enc.size());
        };

        auto flushPendingNacks = [&](double nowMs, bool forceImmediate) {
            if (!handshakeDone || remoteVideoSsrc == 0 || !config.video.enableRtcpNack || pendingNackCount == 0) {
                return;
            }
            uint16_t toNack[16];
            size_t toNackCount = 0;
            size_t keep = 0;
            for (size_t i = 0; i < pendingNackCount; ++i) {
                const double ageMs = nowMs - pendingNacks[i].addedMs;
                if (ageMs >= 58.0) {
                    continue; // Too old; drop
                }
                // Wait 12 ms so 802.11n Layer-2 Wi-Fi retries resolve naturally without
                // uplink NACK collisions; genuinely lost packets still recover by ~20 ms!
                if ((forceImmediate || ageMs >= 12.0) && toNackCount < 16) {
                    toNack[toNackCount++] = pendingNacks[i].seq;
                } else {
                    pendingNacks[keep++] = pendingNacks[i];
                }
            }
            pendingNackCount = keep;
            if (toNackCount == 0) return;

            std::sort(toNack, toNack + toNackCount, [](uint16_t a, uint16_t b) {
                return static_cast<int16_t>(a - b) < 0;
            });
            const uint16_t pid = toNack[0];
            uint16_t blp = 0;
            for (size_t k = 1; k < toNackCount; ++k) {
                const int16_t d = static_cast<int16_t>(toNack[k] - pid);
                if (d >= 1 && d <= 16) blp |= static_cast<uint16_t>(1u << (d - 1));
            }
            sendSrtcp(SrtcpSender::buildNack(kVitaRtcpSenderSsrc, remoteVideoSsrc, pid, blp));
            std::lock_guard<std::mutex> lock(statsMutex_);
            stats_.nacksSent++;
        };

        // Wire up zero-alloc Vita H.264 assembler (honors Auto-Tuned jitter buffer depth)
        h264_.reset();
        h264_.setLowLatencyMode(config.video.forceLowLatencyJitter,
                                std::clamp(config.video.jitterBufferMaxFrames, 1, 3));
        h264_.setFrameCallback([this](const uint8_t* annexB, size_t size, bool isKeyframe) {
            if (onVideoFrame_ && annexB && size > 0) {
                onVideoFrame_(annexB, size, isKeyframe);
            }
        });
        h264_.setKeyframeRequestCallback([this]() {
            keyframeRequested_.store(true);
        });

        auto flushDtlsOut = [&]() {
            if (!iceConnected) return;
            for (const auto& pkt : dtls.drainOutgoing()) {
                sendUdp(activePeer, pkt.data(), pkt.size());
            }
        };

        auto sendControlAuthAndGamepad = [&]() {
            if (!controlOpen) return;
            nlohmann::json authMsg = {
                {"message", "authorizationRequest"},
                {"accessKey", kXboxControlAccessKey},
            };
            sctp.sendText(kSidControl, authMsg.dump());
            nlohmann::json gpMsg = {
                {"message", "gamepadChanged"},
                {"gamepadIndex", 0},
                {"wasAdded", true},
            };
            sctp.sendText(kSidControl, gpMsg.dump());
            flushDtlsOut();
        };

        auto sendMessageConfig = [&]() {
            if (!messageOpen) return;
            auto sendMsg = [&](const std::string& target, const nlohmann::json& content) {
                nlohmann::json env = {
                    {"type", "Message"},
                    {"id", generateUuidV4()},
                    {"target", target},
                    {"content", content.dump()},
                };
                sctp.sendText(kSidMessage, env.dump());
            };
            sendMsg("/streaming/systemUi/configuration", {
                {"version", {0, 2, 0}},
                {"systemUis", {10, 19, 31, 27, 32, -41}},
            });
            sendMsg("/streaming/properties/clientappinstallidchanged", {
                {"clientAppInstallId", generateUuidV4()},
            });
            sendMsg("/streaming/characteristics/orientationchanged", {{"orientation", 0}});
            sendMsg("/streaming/characteristics/touchinputenabledchanged", {{"touchInputEnabled", false}});
            sendMsg("/streaming/characteristics/dimensionschanged", {
                {"horizontal", 1280},
                {"vertical", 720},
                {"preferredWidth", 1280},
                {"preferredHeight", 720},
                {"safeAreaLeft", 0},
                {"safeAreaTop", 0},
                {"safeAreaRight", 1280},
                {"safeAreaBottom", 720},
                {"supportsCustomResolution", false},
            });
            sendMsg("/streaming/characteristics/clientdevicecapabilities", nlohmann::json::object());
            flushDtlsOut();
        };

        uint32_t inputSeq = 0;

        sctp.init(
            kLocalSctpPort, remoteSdp.sctpPort,
            [&](const uint8_t* data, size_t len) {
                if (dtls.writeAppData(data, len)) {
                    flushDtlsOut();
                }
            },
            [&](uint16_t sid, const std::string& label) {
                LOG_INFO("VitaWebRTC", "DataChannel open: " + label + " (sid=" + std::to_string(sid) + ")");
                if (sid == kSidControl || label == "control") {
                    controlOpen = true;
                    if (handshakeDone) sendControlAuthAndGamepad();
                } else if (sid == kSidMessage || label == "message") {
                    messageOpen = true;
                    if (!handshakeSent) {
                        handshakeSent = true;
                        nlohmann::json hs = {
                            {"type", "Handshake"},
                            {"version", "messageV1"},
                            {"id", generateUuidV4()},
                            {"cv", "0"},
                        };
                        sctp.sendText(kSidMessage, hs.dump());
                        flushDtlsOut();
                    }
                } else if (sid == kSidInput || label == "input") {
                    inputOpen = true;
                }
            },
            [&](uint16_t sid, uint32_t ppid, const uint8_t* data, size_t len) {
                if (ppid == kPpidString && (sid == kSidMessage)) {
                    std::string text(reinterpret_cast<const char*>(data), len);
                    try {
                        auto j = nlohmann::json::parse(text);
                        const std::string type = j.value("type", "");
                        if (type == "HandshakeAck" && !handshakeDone) {
                            handshakeDone = true;
                            LOG_INFO("VitaWebRTC", "Xbox HandshakeAck received!");
                            sendControlAuthAndGamepad();
                            sendMessageConfig();
                            if (inputOpen && !clientMetaSent) {
                                auto meta = InputPacketBuilder::buildClientMetadata(++inputSeq, steadyNowMs(), 1);
                                sctp.sendBinary(kSidInput, meta.data(), meta.size(), true);
                                clientMetaSent = true;
                            }
                            keyframeRequested_.store(true);
                            setState(SessionState::Streaming, "Streaming");

                            // Start non-blocking 30s HTTPS keepalive worker on Core 0 (512 KB stack for OpenSSL TLS)
                            const SessionHandle kaSession = sessionHandle_;
                            const VideoSettings kaVideo = config.video;
                            keepaliveStop.store(false);
                            keepaliveThread.start(
                                "XcitedKeepalive",
                                [kaSession, kaVideo, &keepaliveStop, this]() {
                                    GssvClient kaGssv;
                                    int elapsedMs = 0;
                                    while (!keepaliveStop.load() && !stopRequested_.load()) {
                                        sceKernelDelayThread(100 * 1000);
                                        elapsedMs += 100;
                                        if (elapsedMs >= 30000) {
                                            elapsedMs = 0;
                                            if (!keepaliveStop.load() && !stopRequested_.load()) {
                                                kaGssv.sendKeepalive(kaSession, kaVideo);
                                            }
                                        }
                                    }
                                },
                                512 * 1024, 0x80, SCE_KERNEL_CPU_MASK_USER_0);
                        } else if (type == "TransactionStart") {
                            const std::string id = j.value("id", "");
                            const std::string target = j.value("target", "");
                            nlohmann::json ack = {
                                {"type", "TransactionComplete"},
                                {"id", id},
                                {"content", "{}"},
                            };
                            sctp.sendText(kSidMessage, ack.dump());
                            flushDtlsOut();
                            if (target.find("serverInitiatedDisconnect") != std::string::npos) {
                                stopRequested_.store(true);
                                setState(SessionState::Disconnected, "Disconnected by Xbox");
                            }
                        }
                    } catch (...) {
                    }
                }
            });

        double lastStunProbeMs = 0.0;
        double lastDtlsStepMs = 0.0;
        double lastSctpInitMs = 0.0;
        double lastInputMs = 0.0;
        double lastBitrateMs = steadyNowMs();
        double lastAnyUdpRxMs = 0.0;
        uint64_t lastBitrateBytes = 0;
        const double connectStartMs = steadyNowMs();
        int guideHoldTicks = 0;

        std::vector<uint8_t> rxBuf(2048);

        while (!stopRequested_.load()) {
            const double now = steadyNowMs();

            // Timeout if ICE+DTLS fails to connect within 25 seconds
            if (!handshakeDone && (now - connectStartMs) > 25000.0) {
                setState(SessionState::Error, "Timed out establishing ICE/DTLS stream with Xbox.");
                break;
            }
            // Watchdog: if streaming and no UDP packets arrive for >8s (e.g. Wi-Fi drop / console sleep)
            if (handshakeDone && lastAnyUdpRxMs > 0.0 && (now - lastAnyUdpRxMs) > 8000.0) {
                LOG_WARN("VitaWebRTC", "UDP stream timed out (>8s without packets); disconnecting cleanly");
                setState(SessionState::Disconnected, "Connection lost (no packets from Xbox)");
                break;
            }

            // A. Periodic STUN ICE probes (every 200ms until connected, then 2500ms keepalive)
            const double stunInterval = iceConnected ? 2500.0 : 200.0;
            if (now - lastStunProbeMs >= stunInterval) {
                lastStunProbeMs = now;
                uint8_t tx[12];
                auto req = buildStunBindingRequest(stunUser, remoteSdp.icePwd, tieBreaker, true, tx);
                if (iceConnected) {
                    sendUdp(activePeer, req.data(), req.size());
                } else {
                    for (const auto& ep : peers) {
                        sendUdp(ep, req.data(), req.size());
                    }
                }
            }

            // B. Step DTLS handshake + timeout retransmits until done
            if (iceConnected && !dtls.handshakeDone && (now - lastDtlsStepMs >= 100.0)) {
                lastDtlsStepMs = now;
                DTLSv1_handle_timeout(dtls.ssl);
                dtls.stepHandshake(remoteSrtp, localSrtcp);
                flushDtlsOut();
            }

            // C. Once DTLS is done, bring up SCTP & open the 4 Xbox DataChannels
            if (dtls.handshakeDone && !sctp.isEstablished() && (now - lastSctpInitMs >= 300.0)) {
                lastSctpInitMs = now;
                if (vitaIsDtlsClient || !sctpInitSent) {
                    sctp.sendInit();
                    sctpInitSent = true;
                }
            }
            if (dtls.handshakeDone && sctp.isEstablished() && !channelsOpened) {
                channelsOpened = true;
                sctp.openDataChannel(kSidControl, "control", "controlV1", false);
                sctp.openDataChannel(kSidMessage, "message", "messageV1", false);
                sctp.openDataChannel(kSidInput, "input", "1.0", true);
                sctp.openDataChannel(kSidChat, "chat", "chatV1", false);
                flushDtlsOut();
            }

            // D. Handle on-demand keyframe requests via Control DataChannel + RTCP PLI
            if (handshakeDone && controlOpen && keyframeRequested_.exchange(false)) {
                nlohmann::json kf = {
                    {"message", "videoKeyframeRequested"},
                    {"ifrRequested", true},
                };
                sctp.sendText(kSidControl, kf.dump());
                flushDtlsOut();
                if (remoteVideoSsrc != 0) {
                    sendSrtcp(SrtcpSender::buildPli(kVitaRtcpSenderSsrc, remoteVideoSsrc));
                }
                std::lock_guard<std::mutex> lock(statsMutex_);
                stats_.keyframeRequests++;
            }

            // D2. Periodic RTCP RR (true 1-second delta loss!) + REMB bitrate guidance (1 Hz)
            if (handshakeDone && remoteVideoSsrc != 0 && (now - lastRembMs >= 1000.0)) {
                lastRembMs = now;
                const uint32_t userMaxKbps = targetBitrateKbps_.load();
                if (adaptiveKbps > userMaxKbps) adaptiveKbps = userMaxKbps;

                const RtpMetrics rmNow = h264_.getMetrics();
                const uint64_t dRecv = (rmNow.packetsReceived >= lastAdaptRecv) ? (rmNow.packetsReceived - lastAdaptRecv) : 0;
                const uint64_t dLost = (rmNow.packetsLost >= lastAdaptLost) ? (rmNow.packetsLost - lastAdaptLost) : 0;
                const uint64_t dGapDrops = (rmNow.gapDrops >= lastAdaptGapDrops) ? (rmNow.gapDrops - lastAdaptGapDrops) : 0;
                lastAdaptRecv = rmNow.packetsReceived;
                lastAdaptLost = rmNow.packetsLost;
                lastAdaptGapDrops = rmNow.gapDrops;

                const uint64_t dTot = dRecv + dLost;
                const double lossPct = (dTot > 20) ? (100.0 * static_cast<double>(dLost) / static_cast<double>(dTot)) : 0.0;
                loss1sPct_.store(lossPct, std::memory_order_relaxed);
                if (lossPct > 2.0 || dGapDrops >= 2) {
                    cleanAdaptSecs = 0;
                    if (adaptiveKbps > 3500u) {
                        adaptiveKbps = std::max<uint32_t>(3500u, adaptiveKbps - 500u);
                        LOG_INFO("VitaAdapt", "Congestion (loss=" + std::to_string(static_cast<int>(lossPct)) +
                                                  "%, gapDrops=" + std::to_string(dGapDrops) +
                                                  ") -> easing REMB to " + std::to_string(adaptiveKbps) + " kbps");
                    }
                } else if (dRecv > 20 && dGapDrops == 0 && lossPct < 0.5) {
                    cleanAdaptSecs++;
                    if (cleanAdaptSecs >= 8 && adaptiveKbps < userMaxKbps) {
                        adaptiveKbps = std::min<uint32_t>(userMaxKbps, adaptiveKbps + 250u);
                        cleanAdaptSecs = 0;
                    }
                }

                // RFC 3550 fraction lost MUST be the 1-second interval delta (not cumulative lifetime loss!)
                const uint8_t fracLost = (dTot > 0)
                                             ? static_cast<uint8_t>(std::min<uint64_t>(255, (dLost * 256) / dTot))
                                             : 0u;
                const uint32_t extHighSeq = (vidSeqCycles << 16) | lastVidSeq;
                sendSrtcp(SrtcpSender::buildReceiverReport(
                    kVitaRtcpSenderSsrc, remoteVideoSsrc, fracLost,
                    static_cast<uint32_t>(rmNow.packetsLost), extHighSeq,
                    static_cast<uint32_t>(rmNow.jitterMs * 90.0)));
                sendSrtcp(SrtcpSender::buildRemb(kVitaRtcpSenderSsrc, remoteVideoSsrc, adaptiveKbps * 1000u));
                std::lock_guard<std::mutex> lock(statsMutex_);
                stats_.rembMbps = adaptiveKbps / 1000u;
            }

            // D3. Flush confirmed missing video packets as RFC 4585 RTCP NACK (2 ms grace window)
            if (now - lastNackFlushMs >= 2.0) {
                lastNackFlushMs = now;
                flushPendingNacks(now, false);
            }
            if (now - lastH264TickMs >= 2.0) {
                lastH264TickMs = now;
                h264_.tick(now);
            }

            // E. 60 Hz Input loop over unordered SCTP input channel
            if (handshakeDone && inputOpen && (now - lastInputMs >= 16.0)) {
                lastInputMs = now;
                if (!clientMetaSent) {
                    auto meta = InputPacketBuilder::buildClientMetadata(++inputSeq, now, 1);
                    sctp.sendBinary(kSidInput, meta.data(), meta.size(), true);
                    clientMetaSent = true;
                }
                if (gamepadProvider_) {
                    GamepadState gp = gamepadProvider_();
                    if (guidePulsePending_.exchange(false)) {
                        guideHoldTicks = 12; // ~200 ms Guide press
                    }
                    if (guideHoldTicks > 0) {
                        gp.nexus = true;
                        guideHoldTicks--;
                    }
                    std::vector<GamepadState> gps = {gp};
                    auto pkt = InputPacketBuilder::buildInputReport(++inputSeq, now, {}, gps, {}, {});
                    sctp.sendBinary(kSidInput, pkt.data(), pkt.size(), true);
                    flushDtlsOut();
                }
            }

            // F. 30-second GSSV HTTP keepalive runs asynchronously on keepaliveThread (Core 0)
            //    so UDP packet drain on Core 1 never stalls for ~500 ms every 30 s.

            // G. Drain ALL pending UDP packets in one uninterrupted 256-packet burst BEFORE
            //    flushing H.264 frames or firing NACKs (prevents intra-burst reordering drops!)
            bool gotAnyPacket = false;
            bool sawVideoInBurst = false;
            bool sawMarkerInBurst = false;
            uint32_t burstCount = 0;
            for (int burst = 0; burst < 256; ++burst) {
                SceNetSockaddrIn from{};
                unsigned int flen = sizeof(from);
                const int n = sceNetRecvfrom(udpSock, rxBuf.data(), rxBuf.size(), 0,
                                             reinterpret_cast<SceNetSockaddr*>(&from), &flen);
                if (n <= 0) break;
                if (!gotAnyPacket && handshakeDone && lastAnyUdpRxMs > 0.0) {
                    const double udpGap = now - lastAnyUdpRxMs;
                    if (udpGap > maxUdpGapMs_.load(std::memory_order_relaxed)) {
                        maxUdpGapMs_.store(udpGap, std::memory_order_relaxed);
                    }
                }
                gotAnyPacket = true;
                burstCount++;
                if (handshakeDone) lastAnyUdpRxMs = now;

                const uint8_t b0 = rxBuf[0];
                const uint32_t fromIp = from.sin_addr.s_addr;
                const uint16_t fromPort = sceNetNtohs(from.sin_port);

                if (b0 <= 3 && n >= 20 && readBE32(rxBuf.data() + 4) == kStunMagicCookie) {
                    // STUN packet
                    const uint16_t msgType = readBE16(rxBuf.data());
                    if (msgType == kStunBindingRequest) {
                        auto resp = buildStunBindingResponse(rxBuf.data() + 8, fromIp, fromPort, localPwd);
                        UdpEndpoint ep{fromIp, fromPort, formatIpv4Net(fromIp), "host"};
                        sendUdp(ep, resp.data(), resp.size());
                        if (!iceConnected) {
                            activePeer = ep;
                            iceConnected = true;
                            LOG_INFO("VitaWebRTC", "ICE connected (peer req): " + ep.ipStr + ":" + std::to_string(ep.portHost));
                            {
                                std::lock_guard<std::mutex> lock(statsMutex_);
                                stats_.iceCandidateType = ep.type;
                            }
                            dtls.stepHandshake(remoteSrtp, localSrtcp);
                            flushDtlsOut();
                        }
                    } else if (msgType == kStunBindingResponse) {
                        if (!iceConnected) {
                            activePeer = {fromIp, fromPort, formatIpv4Net(fromIp), "host"};
                            for (const auto& p : peers) {
                                if (p.ipv4Net == fromIp && p.portHost == fromPort) {
                                    activePeer.type = p.type;
                                    break;
                                }
                            }
                            iceConnected = true;
                            LOG_INFO("VitaWebRTC", "ICE connected (" + activePeer.type + "): " +
                                                       activePeer.ipStr + ":" + std::to_string(activePeer.portHost));
                            {
                                std::lock_guard<std::mutex> lock(statsMutex_);
                                stats_.iceCandidateType = activePeer.type;
                            }
                            dtls.stepHandshake(remoteSrtp, localSrtcp);
                            flushDtlsOut();
                        }
                    }
                } else if (b0 >= 20 && b0 <= 63) {
                    // DTLS packet
                    if (!iceConnected) {
                        activePeer = {fromIp, fromPort, formatIpv4Net(fromIp), "host"};
                        iceConnected = true;
                    }
                    dtls.feedIncoming(rxBuf.data(), static_cast<size_t>(n));
                    if (!dtls.handshakeDone) {
                        dtls.stepHandshake(remoteSrtp, localSrtcp);
                        flushDtlsOut();
                    }
                    if (dtls.handshakeDone) {
                        uint8_t plain[2048];
                        int pn = 0;
                        while ((pn = dtls.readAppData(plain, sizeof(plain))) > 0) {
                            sctp.handleIncoming(plain, static_cast<size_t>(pn));
                        }
                        flushDtlsOut();
                    }
                } else if (b0 >= 128 && b0 <= 191 && n >= 22) {
                    // SRTP / SRTCP packet (zero-allocation in-place decryption in rxBuf!)
                    const uint8_t ptRaw = rxBuf[1];
                    if (ptRaw >= 200 && ptRaw <= 207) {
                        continue;
                    }
                    if (!remoteSrtp.ready) continue;

                    const size_t rtpLen = remoteSrtp.unprotectRtpInPlace(rxBuf.data(), static_cast<size_t>(n));
                    if (rtpLen < 12) continue;

                    const uint8_t* rtp = rxBuf.data();
                    const uint8_t pt = rtp[1] & 0x7Fu;
                    if (pt == 96 || pt == 98 || pt == 100) {
                        const uint16_t seq = readBE16(rtp + 2);
                        const uint32_t ssrc = readBE32(rtp + 8);
                        const bool marker = (rtp[1] & 0x80u) != 0;
                        if (remoteVideoSsrc == 0) remoteVideoSsrc = ssrc;

                        // Clear seq if it arrived late (reordered or NACK-retransmitted)
                        for (size_t i = 0; i < pendingNackCount; ++i) {
                            if (pendingNacks[i].seq == seq) {
                                pendingNacks[i] = pendingNacks[--pendingNackCount];
                                break;
                            }
                        }

                        if (!hasLastVidSeq) {
                            hasLastVidSeq = true;
                            lastVidSeq = seq;
                        } else {
                            const int16_t diff = static_cast<int16_t>(seq - lastVidSeq);
                            if (diff > 1 && diff <= 12 && config.video.enableRtcpNack) {
                                for (int k = 1; k < diff && pendingNackCount < 32; ++k) {
                                    const uint16_t missSeq = static_cast<uint16_t>(lastVidSeq + k);
                                    bool exists = false;
                                    for (size_t j = 0; j < pendingNackCount; ++j) {
                                        if (pendingNacks[j].seq == missSeq) { exists = true; break; }
                                    }
                                    if (!exists) {
                                        pendingNacks[pendingNackCount++] = {missSeq, now};
                                    }
                                }
                            }
                            if (diff > 0) {
                                if (seq < lastVidSeq) vidSeqCycles++;
                                lastVidSeq = seq;
                            }
                        }

                        sawVideoInBurst = true;
                        if (marker) sawMarkerInBurst = true;

                        // Defer frame flush until AFTER the entire 256-packet kernel UDP burst is drained!
                        h264_.pushRtpPacket(rtp, rtpLen, now, true);
                    } else if (pt == 111) {
                        // Opus Audio RTP -> strip RTP header and feed VitaAudio
                        const bool hasPad = (rtp[0] & 0x20u) != 0;
                        const bool hasExt = (rtp[0] & 0x10u) != 0;
                        const uint8_t cc = rtp[0] & 0x0Fu;
                        size_t off = 12 + static_cast<size_t>(cc) * 4;
                        if (hasExt && off + 4 <= rtpLen) {
                            off += 4 + static_cast<size_t>(readBE16(rtp + off + 2)) * 4;
                        }
                        size_t end = rtpLen;
                        if (hasPad && end > off) {
                            const uint8_t pad = rtp[end - 1];
                            if (pad > 0 && pad <= end - off) end -= pad;
                        }
                        if (end > off && onAudioPacket_) {
                            onAudioPacket_(rtp + off, end - off);
                        }
                    }
                }
            }

            if (burstCount > maxUdpBurst_.load(std::memory_order_relaxed)) {
                maxUdpBurst_.store(burstCount, std::memory_order_relaxed);
            }
            if (sawVideoInBurst) {
                // Flush all complete/ready H.264 frames now that the entire Wi-Fi burst is ingested!
                h264_.tick(now);
                // Let 12 ms NACK holdoff handle genuine misses so 802.11n Layer-2 retries
                // don't cause duplicate bursts on half-duplex 2.4 GHz Wi-Fi.
                if (sawMarkerInBurst && pendingNackCount > 0) {
                    flushPendingNacks(now, false);
                }
            }

            // H. Update bitrate stat every 500ms
            if (now - lastBitrateMs >= 500.0) {
                const uint64_t totalBytes = h264_.getMetrics().bytesReceived;
                const double sec = (now - lastBitrateMs) / 1000.0;
                const uint64_t delta = (totalBytes >= lastBitrateBytes) ? (totalBytes - lastBitrateBytes) : 0;
                const double mbps = (static_cast<double>(delta) * 8.0) / (sec * 1'000'000.0);
                {
                    std::lock_guard<std::mutex> lock(statsMutex_);
                    stats_.bitrateMbps = (stats_.bitrateMbps > 0.0) ? (0.7 * stats_.bitrateMbps + 0.3 * mbps) : mbps;
                }
                lastBitrateBytes = totalBytes;
                lastBitrateMs = now;
            }

            if (!gotAnyPacket) {
                sceKernelDelayThread(500); // 0.5 ms yield for razor-sharp UDP drain
            }
        }
    } catch (const std::exception& e) {
        if (!stopRequested_.load()) {
            setState(SessionState::Error, std::string("Exception: ") + e.what());
        }
    }

    stopKeepalive();
    closeSock();
}

} // namespace xcited::vita
