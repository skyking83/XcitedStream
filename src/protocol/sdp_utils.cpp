#include "protocol/sdp_utils.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <cstdint>
#include <map>
#include <set>
#include <sstream>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace xcited {
namespace {

std::string trim(const std::string& s) {
    size_t start = 0;
    while (start < s.size() && std::isspace(static_cast<unsigned char>(s[start]))) {
        ++start;
    }
    size_t end = s.size();
    while (end > start && std::isspace(static_cast<unsigned char>(s[end - 1]))) {
        --end;
    }
    return s.substr(start, end - start);
}

std::string toLower(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) {
        return static_cast<char>(std::tolower(c));
    });
    return s;
}

bool startsWith(const std::string& s, const std::string& prefix) {
    return s.size() >= prefix.size() && s.compare(0, prefix.size(), prefix) == 0;
}

std::vector<std::string> splitWhitespace(const std::string& s) {
    std::vector<std::string> tokens;
    std::istringstream iss(s);
    std::string tok;
    while (iss >> tok) {
        tokens.push_back(tok);
    }
    return tokens;
}

std::vector<std::string> splitSdpLines(const std::string& sdp) {
    std::vector<std::string> lines;
    std::string cur;
    for (size_t i = 0; i < sdp.size(); ++i) {
        const char c = sdp[i];
        if (c == '\r') {
            continue;
        }
        if (c == '\n') {
            if (!cur.empty()) {
                lines.push_back(cur);
                cur.clear();
            }
        } else {
            cur.push_back(c);
        }
    }
    if (!cur.empty()) {
        lines.push_back(cur);
    }
    return lines;
}

std::string extractFmtpParam(const std::string& params, const std::string& keyLower) {
    const std::string lower = toLower(params);
    size_t pos = 0;
    while (pos < lower.size()) {
        const size_t sep = lower.find(';', pos);
        const std::string part = trim(lower.substr(pos, sep == std::string::npos ? std::string::npos : sep - pos));
        const size_t eq = part.find('=');
        if (eq != std::string::npos) {
            const std::string k = trim(part.substr(0, eq));
            if (k == keyLower) {
                return trim(part.substr(eq + 1));
            }
        }
        if (sep == std::string::npos) {
            break;
        }
        pos = sep + 1;
    }
    return {};
}

std::string setOrAppendFmtpParam(const std::string& params, const std::string& key, const std::string& value) {
    const std::string keyLower = toLower(key);
    std::vector<std::string> parts;
    bool replaced = false;

    size_t pos = 0;
    while (pos <= params.size()) {
        const size_t sep = params.find(';', pos);
        std::string part = trim(params.substr(pos, sep == std::string::npos ? std::string::npos : sep - pos));
        if (!part.empty()) {
            const size_t eq = part.find('=');
            if (eq != std::string::npos && toLower(trim(part.substr(0, eq))) == keyLower) {
                parts.push_back(key + "=" + value);
                replaced = true;
            } else {
                parts.push_back(part);
            }
        }
        if (sep == std::string::npos) {
            break;
        }
        pos = sep + 1;
    }

    if (!replaced) {
        parts.push_back(key + "=" + value);
    }

    std::string out;
    for (size_t i = 0; i < parts.size(); ++i) {
        if (i > 0) {
            out += ';';
        }
        out += parts[i];
    }
    return out;
}

int h264ProfileRank(const std::string& profileLevelIdLower, CodecProfilePreference pref) {
    const bool isHigh = startsWith(profileLevelIdLower, "6400") || startsWith(profileLevelIdLower, "64");
    const bool isMain = startsWith(profileLevelIdLower, "4d");
    const bool isConstrained = startsWith(profileLevelIdLower, "42e");
    const bool isBaseline = startsWith(profileLevelIdLower, "420");

    switch (pref) {
        case CodecProfilePreference::H264High:
            if (isHigh) return 0;
            if (isMain) return 1;
            if (isConstrained) return 2;
            if (isBaseline) return 3;
            return 4;
        case CodecProfilePreference::H264Main:
            if (isMain) return 0;
            if (isConstrained) return 1;
            if (isHigh) return 2;
            if (isBaseline) return 3;
            return 4;
        case CodecProfilePreference::H264Constrained:
            if (isConstrained) return 0;
            if (isBaseline) return 1;
            if (isMain) return 2;
            if (isHigh) return 3;
            return 4;
    }
    return 4;
}

void processVideoSection(std::vector<std::string>& section, const VideoSettings& video) {
    if (section.empty()) {
        return;
    }

    // Parse m=video <port> <proto> <pt...>
    std::vector<std::string> mTokens = splitWhitespace(section[0]);
    if (mTokens.size() >= 4) {
        std::vector<std::string> origPts(mTokens.begin() + 3, mTokens.end());

        std::unordered_map<std::string, std::string> ptCodec;
        std::unordered_map<std::string, std::string> ptFmtp;

        for (size_t i = 1; i < section.size(); ++i) {
            const std::string& line = section[i];
            if (startsWith(line, "a=rtpmap:")) {
                const std::string rest = line.substr(9);
                const size_t sp = rest.find(' ');
                if (sp != std::string::npos) {
                    const std::string pt = rest.substr(0, sp);
                    std::string encoding = rest.substr(sp + 1);
                    const size_t slash = encoding.find('/');
                    if (slash != std::string::npos) {
                        encoding = encoding.substr(0, slash);
                    }
                    ptCodec[pt] = toLower(trim(encoding));
                }
            } else if (startsWith(line, "a=fmtp:")) {
                const std::string rest = line.substr(7);
                const size_t sp = rest.find(' ');
                if (sp != std::string::npos) {
                    ptFmtp[rest.substr(0, sp)] = rest.substr(sp + 1);
                }
            }
        }

        // Map H.264 PTs, RTX PTs (associated with H.264 or general), and FEC/RED PTs
        std::vector<std::pair<int, size_t>> h264Order; // (rank, origIndex)
        std::unordered_set<std::string> h264PtSet;
        std::unordered_set<std::string> fecRtxPtSet;

        for (size_t idx = 0; idx < origPts.size(); ++idx) {
            const std::string& pt = origPts[idx];
            const auto it = ptCodec.find(pt);
            if (it == ptCodec.end()) {
                continue;
            }
            if (it->second == "h264") {
                const std::string plid = extractFmtpParam(ptFmtp[pt], "profile-level-id");
                h264Order.emplace_back(h264ProfileRank(plid, video.codecProfile), idx);
                h264PtSet.insert(pt);
            } else if (it->second == "rtx" || it->second == "red" ||
                       it->second == "ulpfec" || startsWith(it->second, "flexfec")) {
                fecRtxPtSet.insert(pt);
            }
        }

        if (!h264Order.empty()) {
            std::stable_sort(h264Order.begin(), h264Order.end(),
                             [](const auto& a, const auto& b) { return a.first < b.first; });

            // Map apt -> rtx PT so H.264's RTX PTs come first in the FEC/RTX group
            std::unordered_map<std::string, std::vector<std::string>> aptToRtx;
            for (const auto& pt : origPts) {
                const auto it = ptCodec.find(pt);
                if (it != ptCodec.end() && it->second == "rtx") {
                    const std::string apt = extractFmtpParam(ptFmtp[pt], "apt");
                    if (!apt.empty()) {
                        aptToRtx[apt].push_back(pt);
                    }
                }
            }

            std::vector<std::string> newPts;
            std::unordered_set<std::string> added;
            auto addPt = [&](const std::string& pt) {
                if (added.insert(pt).second) {
                    newPts.push_back(pt);
                }
            };

            // 1. Preferred H.264 PTs in ranked order
            for (const auto& [rank, idx] : h264Order) {
                (void)rank;
                addPt(origPts[idx]);
            }

            // 2. RTX PTs belonging to those H.264 PTs, followed by RED/ULPFEC/FlexFEC and other RTX PTs
            for (const auto& [rank, idx] : h264Order) {
                (void)rank;
                const auto rtxIt = aptToRtx.find(origPts[idx]);
                if (rtxIt != aptToRtx.end()) {
                    for (const auto& rtxPt : rtxIt->second) {
                        addPt(rtxPt);
                    }
                }
            }
            for (const auto& pt : origPts) {
                if (fecRtxPtSet.count(pt) > 0) {
                    addPt(pt);
                }
            }

            // 3. Remaining payload types in original order
            for (const auto& pt : origPts) {
                addPt(pt);
            }

            std::string rebuiltM = mTokens[0] + " " + mTokens[1] + " " + mTokens[2];
            for (const auto& pt : newPts) {
                rebuiltM += " " + pt;
            }
            section[0] = std::move(rebuiltM);
        }
    }

    // Remove existing b=AS and b=TIAS lines
    section.erase(
        std::remove_if(section.begin() + 1, section.end(), [](const std::string& line) {
            return startsWith(line, "b=AS:") || startsWith(line, "b=TIAS:");
        }),
        section.end());

    // Inject b=AS and b=TIAS right after c= line (or after m= line if no c= line)
    if (video.maxBitrateKbps > 0) {
        size_t insertPos = 1;
        for (size_t i = 1; i < section.size(); ++i) {
            if (startsWith(section[i], "c=")) {
                insertPos = i + 1;
                break;
            }
        }
        const uint64_t tiasBps = static_cast<uint64_t>(video.maxBitrateKbps) * 1000ULL;
        const std::vector<std::string> bwLines = {
            "b=AS:" + std::to_string(video.maxBitrateKbps),
            "b=TIAS:" + std::to_string(tiasBps),
        };
        section.insert(section.begin() + static_cast<std::ptrdiff_t>(insertPos),
                       bwLines.begin(), bwLines.end());
    }
}

void processAudioSection(std::vector<std::string>& section, const AudioSettings& audio) {
    if (section.empty()) {
        return;
    }

    // Remove existing b=AS lines
    section.erase(
        std::remove_if(section.begin() + 1, section.end(), [](const std::string& line) {
            return startsWith(line, "b=AS:");
        }),
        section.end());

    // Inject b=AS after c= line (or after m= line)
    if (audio.targetBitrateKbps > 0) {
        size_t insertPos = 1;
        for (size_t i = 1; i < section.size(); ++i) {
            if (startsWith(section[i], "c=")) {
                insertPos = i + 1;
                break;
            }
        }
        section.insert(section.begin() + static_cast<std::ptrdiff_t>(insertPos),
                       "b=AS:" + std::to_string(audio.targetBitrateKbps));
    }

    // Find Opus payload types
    std::vector<std::string> opusPts;
    for (size_t i = 1; i < section.size(); ++i) {
        const std::string& line = section[i];
        if (startsWith(line, "a=rtpmap:")) {
            const std::string rest = line.substr(9);
            const size_t sp = rest.find(' ');
            if (sp != std::string::npos) {
                const std::string pt = rest.substr(0, sp);
                const std::string codec = toLower(rest.substr(sp + 1));
                if (startsWith(codec, "opus/")) {
                    opusPts.push_back(pt);
                }
            }
        }
    }

    // Ensure stereo=1 and useinbandfec=1 on Opus fmtp
    for (const auto& pt : opusPts) {
        const std::string fmtpPrefix = "a=fmtp:" + pt + " ";
        bool foundFmtp = false;
        for (size_t i = 1; i < section.size(); ++i) {
            if (startsWith(section[i], fmtpPrefix)) {
                std::string params = section[i].substr(fmtpPrefix.size());
                params = setOrAppendFmtpParam(params, "stereo", "1");
                params = setOrAppendFmtpParam(params, "useinbandfec", "1");
                section[i] = fmtpPrefix + params;
                foundFmtp = true;
                break;
            }
        }
        if (!foundFmtp) {
            const std::string rtpmapPrefix = "a=rtpmap:" + pt + " ";
            size_t insertPos = section.size();
            for (size_t i = 1; i < section.size(); ++i) {
                if (startsWith(section[i], rtpmapPrefix)) {
                    insertPos = i + 1;
                    break;
                }
            }
            section.insert(section.begin() + static_cast<std::ptrdiff_t>(insertPos),
                           "a=fmtp:" + pt + " minptime=10;useinbandfec=1;stereo=1");
        }
    }
}

bool parseHexGroup(const std::string& s, uint16_t& outVal) {
    if (s.empty() || s.size() > 4) {
        return false;
    }
    uint32_t val = 0;
    for (char c : s) {
        val <<= 4;
        if (c >= '0' && c <= '9') {
            val |= static_cast<uint32_t>(c - '0');
        } else if (c >= 'a' && c <= 'f') {
            val |= static_cast<uint32_t>(c - 'a' + 10);
        } else if (c >= 'A' && c <= 'F') {
            val |= static_cast<uint32_t>(c - 'A' + 10);
        } else {
            return false;
        }
    }
    outVal = static_cast<uint16_t>(val);
    return true;
}

bool splitColonGroups(const std::string& part, std::vector<uint16_t>& outGroups) {
    if (part.empty()) {
        return true;
    }
    size_t pos = 0;
    while (true) {
        const size_t colon = part.find(':', pos);
        const std::string seg =
            part.substr(pos, colon == std::string::npos ? std::string::npos : colon - pos);
        uint16_t g = 0;
        if (!parseHexGroup(seg, g)) {
            return false;
        }
        outGroups.push_back(g);
        if (colon == std::string::npos) {
            break;
        }
        pos = colon + 1;
    }
    return true;
}

} // namespace

std::string SdpUtils::tuneLocalOfferSdp(const std::string& sdp,
                                        const VideoSettings& video,
                                        const AudioSettings& audio) {
    const std::vector<std::string> lines = splitSdpLines(sdp);
    if (lines.empty()) {
        return sdp;
    }

    // Partition into session-level lines + per-media sections
    std::vector<std::vector<std::string>> sections;
    sections.emplace_back(); // section 0 = session header

    for (const auto& line : lines) {
        if (startsWith(line, "m=")) {
            sections.emplace_back();
        }
        sections.back().push_back(line);
    }

    for (size_t i = 1; i < sections.size(); ++i) {
        if (startsWith(sections[i][0], "m=video ")) {
            processVideoSection(sections[i], video);
        } else if (startsWith(sections[i][0], "m=audio ")) {
            processAudioSection(sections[i], audio);
        }
    }

    std::string out;
    out.reserve(sdp.size() + 256);
    for (const auto& sec : sections) {
        for (const auto& line : sec) {
            out += line;
            out += "\r\n";
        }
    }
    return out;
}

std::optional<TeredoEndpoint> SdpUtils::decodeTeredoIpv6(const std::string& ipv6) {
    std::string addr = trim(ipv6);
    if (addr.empty()) {
        return std::nullopt;
    }

    // Strip optional brackets [ipv6] and zone ID (%eth0)
    if (addr.front() == '[' && addr.back() == ']' && addr.size() >= 2) {
        addr = addr.substr(1, addr.size() - 2);
    }
    const size_t pctPos = addr.find('%');
    if (pctPos != std::string::npos) {
        addr = addr.substr(0, pctPos);
    }

    // Must not contain embedded IPv4 dotted quad for standard RFC 4380 Teredo hex form
    std::array<uint16_t, 8> groups{};
    const size_t dblColon = addr.find("::");
    if (dblColon != std::string::npos) {
        // Ensure there is only one "::"
        if (addr.find("::", dblColon + 2) != std::string::npos) {
            return std::nullopt;
        }
        std::vector<uint16_t> leftGroups;
        std::vector<uint16_t> rightGroups;
        if (!splitColonGroups(addr.substr(0, dblColon), leftGroups)) {
            return std::nullopt;
        }
        if (!splitColonGroups(addr.substr(dblColon + 2), rightGroups)) {
            return std::nullopt;
        }
        if (leftGroups.size() + rightGroups.size() > 8) {
            return std::nullopt;
        }
        const size_t zeroCount = 8 - leftGroups.size() - rightGroups.size();
        size_t idx = 0;
        for (uint16_t g : leftGroups) {
            groups[idx++] = g;
        }
        for (size_t z = 0; z < zeroCount; ++z) {
            groups[idx++] = 0;
        }
        for (uint16_t g : rightGroups) {
            groups[idx++] = g;
        }
    } else {
        std::vector<uint16_t> parsed;
        if (!splitColonGroups(addr, parsed) || parsed.size() != 8) {
            return std::nullopt;
        }
        for (size_t i = 0; i < 8; ++i) {
            groups[i] = parsed[i];
        }
    }

    // RFC 4380 Teredo prefix is 2001:0000::/32
    if (groups[0] != 0x2001 || groups[1] != 0x0000) {
        return std::nullopt;
    }

    const uint16_t port = static_cast<uint16_t>(groups[5] ^ 0xFFFFu);
    const uint16_t ipHi = static_cast<uint16_t>(groups[6] ^ 0xFFFFu);
    const uint16_t ipLo = static_cast<uint16_t>(groups[7] ^ 0xFFFFu);

    const unsigned int a = (ipHi >> 8) & 0xFFu;
    const unsigned int b = ipHi & 0xFFu;
    const unsigned int c = (ipLo >> 8) & 0xFFu;
    const unsigned int d = ipLo & 0xFFu;

    TeredoEndpoint ep;
    ep.ipv4 = std::to_string(a) + "." + std::to_string(b) + "." +
              std::to_string(c) + "." + std::to_string(d);
    ep.port = port;
    return ep;
}

std::vector<RemoteIceCandidate> SdpUtils::expandRemoteCandidates(
    const std::vector<RemoteIceCandidate>& raw) {
    std::vector<RemoteIceCandidate> result;
    std::set<std::string> seen;

    auto pushUnique = [&](RemoteIceCandidate cand) {
        const std::string key = cand.sdpMid + "|" + cand.candidate;
        if (seen.insert(key).second) {
            result.push_back(std::move(cand));
        }
    };

    for (const auto& item : raw) {
        std::string candStr = trim(item.candidate);
        if (candStr.empty()) {
            continue;
        }

        const std::string lower = toLower(candStr);
        if (lower == "a=end-of-candidates" || lower == "end-of-candidates") {
            continue;
        }

        if (startsWith(candStr, "a=") || startsWith(candStr, "A=")) {
            candStr = candStr.substr(2);
        }

        RemoteIceCandidate normalized;
        normalized.candidate = candStr;
        normalized.sdpMid = item.sdpMid;
        normalized.sdpMLineIndex = item.sdpMLineIndex;
        pushUnique(normalized);

        // Parse candidate:<foundation> <component> <protocol> <priority> <ip> <port> typ <type> ...
        const std::vector<std::string> tokens = splitWhitespace(candStr);
        if (tokens.size() >= 8 && startsWith(toLower(tokens[0]), "candidate:")) {
            const auto teredo = decodeTeredoIpv6(tokens[4]);
            if (teredo.has_value()) {
                // Collect optional trailing attributes (skipping raddr/rport which don't belong on host)
                std::string tailAttrs;
                for (size_t i = 8; i < tokens.size(); ++i) {
                    const std::string tkLower = toLower(tokens[i]);
                    if (tkLower == "raddr" || tkLower == "rport") {
                        ++i; // skip value
                        continue;
                    }
                    tailAttrs += " " + tokens[i];
                }

                const std::string foundationBase = tokens[0].substr(10);
                const std::string& component = tokens[1];
                const std::string& protocol = tokens[2];

                auto makeSynthetic = [&](uint16_t port, const std::string& suffix, uint32_t priority) {
                    RemoteIceCandidate synth;
                    synth.sdpMid = item.sdpMid;
                    synth.sdpMLineIndex = item.sdpMLineIndex;
                    synth.candidate =
                        "candidate:" + foundationBase + suffix + " " +
                        component + " " +
                        protocol + " " +
                        std::to_string(priority) + " " +
                        teredo->ipv4 + " " +
                        std::to_string(port) + " " +
                        "typ host" + tailAttrs;
                    pushUnique(std::move(synth));
                };

                // Synthesize direct IPv4 host candidate on port 9002 and decoded Teredo port
                makeSynthetic(9002, "v4a", 2130706431u);
                if (teredo->port != 0 && teredo->port != 9002) {
                    makeSynthetic(teredo->port, "v4b", 2130706430u);
                }
            }
        }
    }

    return result;
}

} // namespace xcited
