#pragma once

#include "core/types.h"
#include "protocol/gssv_client.h"
#include <string>
#include <vector>
#include <optional>

namespace xcited {

struct TeredoEndpoint {
    std::string ipv4;
    uint16_t port = 0;
};

class SdpUtils {
public:
    // Rewrites local WebRTC SDP offer:
    // - Prioritizes preferred H.264 profile-level-id (High 6400 / Main 4d / Constrained 42e)
    // - Injects b=AS:<kbps> and b=TIAS:<bps> on video & audio m-lines
    // - Forces Opus stereo=1; useinbandfec=1
    static std::string tuneLocalOfferSdp(const std::string& sdp,
                                         const VideoSettings& video,
                                         const AudioSettings& audio);

    // Extracts embedded IPv4 + port from a 2001:0000:... Teredo IPv6 address
    static std::optional<TeredoEndpoint> decodeTeredoIpv6(const std::string& ipv6);

    // Normalizes Xbox remote ICE candidates (strips a= prefix if needed, skips end-of-candidates,
    // and synthesizes direct IPv4 host candidates from Teredo IPv6 candidates)
    static std::vector<RemoteIceCandidate> expandRemoteCandidates(const std::vector<RemoteIceCandidate>& raw);
};

} // namespace xcited
