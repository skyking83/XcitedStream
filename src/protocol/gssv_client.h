#pragma once

#include "core/types.h"
#include "core/http_client.h"
#include "auth/xbox_auth.h"
#include <string>
#include <vector>

namespace xcited {

struct SessionHandle {
    StreamMode mode = StreamMode::RemotePlay;
    std::string baseUri;
    std::string token;
    std::string sessionId;
    std::string sessionPath; // e.g. "/v5/sessions/home/<id>"
};

struct RemoteIceCandidate {
    std::string candidate;
    std::string sdpMid;
    int sdpMLineIndex = 0;
};

class GssvClient {
public:
    GssvClient() = default;

    std::string buildDeviceInfoHeader(const VideoSettings& video) const;

    bool listConsoles(const StreamingToken& xHomeToken, const VideoSettings& video,
                      std::vector<ConsoleInfo>& outConsoles, std::string& outError);

    bool listCloudTitles(const StreamingToken& xCloudToken, const VideoSettings& video,
                         std::vector<CloudTitleInfo>& outTitles, std::string& outError, int maxTitles = 200);

    bool startSession(StreamMode mode,
                      const StreamingToken& token,
                      const std::string& targetId, // serverId for home, titleId for cloud
                      const AppConfig& config,
                      SessionHandle& outSession,
                      std::string& outError);

    bool pollSessionState(const SessionHandle& session, const VideoSettings& video,
                          std::string& outState, std::string& outError);

    bool sendMsalConnect(const SessionHandle& session, const VideoSettings& video,
                         const std::string& msalLpt, std::string& outError);

    bool exchangeSdp(const SessionHandle& session, const VideoSettings& video,
                     const std::string& offerSdp, std::string& outAnswerSdp, std::string& outError);

    bool exchangeChatRenegotiationSdp(const SessionHandle& session, const VideoSettings& video,
                                      const std::string& offerSdp, std::string& outAnswerSdp, std::string& outError);

    bool exchangeIce(const SessionHandle& session, const VideoSettings& video,
                     const std::vector<RemoteIceCandidate>& localCandidates,
                     std::vector<RemoteIceCandidate>& outRemoteCandidates,
                     std::string& outError);

    bool sendKeepalive(const SessionHandle& session, const VideoSettings& video);
    bool stopSession(const SessionHandle& session, const VideoSettings& video);

private:
    std::map<std::string, std::string> makeHeaders(const std::string& token, const VideoSettings& video) const;
    HttpClient http_;
};

} // namespace xcited
