#include "protocol/gssv_client.h"
#include "core/logger.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cctype>
#include <chrono>
#include <ctime>
#include <thread>

namespace xcited {
namespace {

using json = nlohmann::json;

constexpr int kMaxExchangePollAttempts = 30;
constexpr int kExchangePollSleepMs = 400;

std::string stripTrailingSlash(std::string s) {
    while (!s.empty() && s.back() == '/') {
        s.pop_back();
    }
    return s;
}

std::string ensureLeadingSlash(std::string s) {
    if (!s.empty() && s.front() != '/') {
        s.insert(s.begin(), '/');
    }
    return s;
}

int getLocalTimezoneOffsetMinutes() {
    const std::time_t now = std::time(nullptr);
    std::tm localTm{};
    std::tm utcTm{};
#ifdef _WIN32
    localtime_s(&localTm, &now);
    gmtime_s(&utcTm, &now);
#else
    localtime_r(&now, &localTm);
    gmtime_r(&now, &utcTm);
#endif
    localTm.tm_isdst = -1;
    utcTm.tm_isdst = -1;
    const std::time_t localEpoch = std::mktime(&localTm);
    const std::time_t utcEpoch = std::mktime(&utcTm);
    return static_cast<int>(std::difftime(localEpoch, utcEpoch) / 60.0);
}

std::string safeString(const json& obj, const char* key, const std::string& fallback = "") {
    if (!obj.is_object()) {
        return fallback;
    }
    auto it = obj.find(key);
    if (it == obj.end() || !it->is_string()) {
        return fallback;
    }
    return it->get<std::string>();
}

bool safeBool(const json& obj, const char* key, bool fallback = false) {
    if (!obj.is_object()) {
        return fallback;
    }
    auto it = obj.find(key);
    if (it == obj.end() || !it->is_boolean()) {
        return fallback;
    }
    return it->get<bool>();
}

std::string extractJsonError(const std::string& body, int statusCode, const std::string& netErr) {
    if (!netErr.empty()) {
        return netErr;
    }
    std::string result = "HTTP " + std::to_string(statusCode);
    if (!body.empty()) {
        try {
            const json j = json::parse(body);
            if (j.is_object()) {
                if (j.contains("errorDetails") && j["errorDetails"].is_object()) {
                    const std::string msg = safeString(j["errorDetails"], "message");
                    const std::string code = safeString(j["errorDetails"], "code");
                    if (!msg.empty()) {
                        return result + ": " + msg + (code.empty() ? "" : (" [" + code + "]"));
                    }
                    if (!code.empty()) {
                        return result + ": " + code;
                    }
                }
                std::string msg = safeString(j, "message");
                if (msg.empty()) msg = safeString(j, "reason");
                if (msg.empty()) msg = safeString(j, "error");
                if (!msg.empty()) {
                    return result + ": " + msg;
                }
            }
        } catch (...) {}
    }
    return result;
}

std::string toLowerCopy(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) {
        return static_cast<char>(std::tolower(c));
    });
    return s;
}

// Returns: 1 = got answer SDP, 0 = not ready yet (keep polling), -1 = fatal error
int parseSdpExchangeBody(const std::string& body, std::string& outAnswerSdp, std::string& outError) {
    try {
        const json j = json::parse(body);

        if (j.contains("errorDetails") && j["errorDetails"].is_object()) {
            const std::string msg = safeString(j["errorDetails"], "message");
            const std::string code = safeString(j["errorDetails"], "code");
            if (!msg.empty() || !code.empty()) {
                outError = "SDP exchange error: " + (msg.empty() ? code : (code.empty() ? msg : (code + ": " + msg)));
                return -1;
            }
        }

        if (j.contains("exchangeResponse")) {
            const auto& ex = j["exchangeResponse"];
            if (ex.is_null()) {
                return 0; // Still processing on server; keep polling
            }
            if (ex.is_string()) {
                const std::string exStr = ex.get<std::string>();
                if (exStr.empty()) {
                    return 0;
                }
                const json inner = json::parse(exStr);
                outAnswerSdp = safeString(inner, "sdp");
                if (!outAnswerSdp.empty()) {
                    return 1;
                }
                // Check inner error if present
                const std::string innerStatus = safeString(inner, "status");
                if (!innerStatus.empty() && toLowerCopy(innerStatus) != "success") {
                    outError = "SDP exchange inner status: " + innerStatus;
                    return -1;
                }
                return 0;
            } else if (ex.is_object()) {
                outAnswerSdp = safeString(ex, "sdp");
                if (!outAnswerSdp.empty()) {
                    return 1;
                }
                return 0;
            }
        }

        const std::string topSdp = safeString(j, "sdp");
        if (!topSdp.empty()) {
            outAnswerSdp = topSdp;
            return 1;
        }

        LOG_DEBUG("GssvClient", "SDP poll body had no answer yet: " + body.substr(0, 240));
        return 0;
    } catch (const std::exception& e) {
        outError = std::string("Failed to parse SDP exchange response: ") + e.what();
        return -1;
    }
}

void parseCandidateArray(const json& arr, std::vector<RemoteIceCandidate>& outCandidates) {
    if (!arr.is_array()) {
        return;
    }
    for (const auto& item : arr) {
        if (!item.is_object()) {
            continue;
        }
        RemoteIceCandidate cand;
        if (item.contains("candidate") && item["candidate"].is_string()) {
            cand.candidate = item["candidate"].get<std::string>();
        }
        if (item.contains("sdpMid") && item["sdpMid"].is_string()) {
            cand.sdpMid = item["sdpMid"].get<std::string>();
        }
        if (item.contains("sdpMLineIndex")) {
            if (item["sdpMLineIndex"].is_number_integer()) {
                cand.sdpMLineIndex = item["sdpMLineIndex"].get<int>();
            } else if (item["sdpMLineIndex"].is_string()) {
                try {
                    cand.sdpMLineIndex = std::stoi(item["sdpMLineIndex"].get<std::string>());
                } catch (...) {
                    cand.sdpMLineIndex = 0;
                }
            }
        }
        if (!cand.candidate.empty()) {
            outCandidates.push_back(std::move(cand));
        }
    }
}

} // namespace

std::string GssvClient::buildDeviceInfoHeader(const VideoSettings& video) const {
    int width = 1920;
    int height = 1080;
    switch (video.resolution) {
        case ResolutionTier::Res1440p:
            width = 2560;
            height = 1440;
            break;
        case ResolutionTier::Res1080p:
        case ResolutionTier::Res1080pHQ:
            width = 1920;
            height = 1080;
            break;
        case ResolutionTier::Res720p:
            width = 1280;
            height = 720;
            break;
    }

    std::string clientAppId = "www.xbox.com";
    std::string clientAppType = "browser";
    std::string clientAppVersion = "21.1.98";
    std::string hwMake = "Microsoft";
    std::string hwModel = "Windows Desktop";
    std::string hwSdkType = "web";
    std::string osName = "windows";
    std::string osVer = "10.0.22631";
    std::string osPlatform = "desktop";
    std::string browserName = "edge";
    std::string browserVersion = "131.0.0.0";

    switch (video.deviceProfile) {
        case DeviceProfile::SamsungTV:
            clientAppId = "www.xbox.com";
            clientAppType = "browser";
            clientAppVersion = "21.1.98";
            hwMake = "Samsung";
            hwModel = "SmartTV";
            hwSdkType = "web";
            osName = "tizen";
            osVer = "6.5";
            osPlatform = "tv";
            browserName = "chrome";
            browserVersion = "119.0.0.0";
            break;
        case DeviceProfile::XboxAppNative:
            clientAppId = "Microsoft.GamingApp";
            clientAppType = "native";
            clientAppVersion = "2405.1001.27.0";
            hwMake = "Microsoft";
            hwModel = "Windows PC";
            hwSdkType = "native";
            osName = "windows";
            osVer = "10.0.22631";
            osPlatform = "desktop";
            browserName = "edge";
            browserVersion = "131.0.0.0";
            break;
        case DeviceProfile::WindowsDesktop:
        default:
            break;
    }

    const json deviceInfo = {
        {"appInfo", {
            {"env", {
                {"clientAppId", clientAppId},
                {"clientAppType", clientAppType},
                {"clientAppVersion", clientAppVersion},
                {"clientSdkVersion", "8.5.3"},
                {"httpEnvironment", "prod"},
                {"sdkInstallId", ""},
            }},
        }},
        {"dev", {
            {"hw", {
                {"make", hwMake},
                {"model", hwModel},
                {"sdktype", hwSdkType},
            }},
            {"os", {
                {"name", osName},
                {"ver", osVer},
                {"platform", osPlatform},
            }},
            {"displayInfo", {
                {"dimensions", {
                    {"widthInPixels", width},
                    {"heightInPixels", height},
                }},
                {"pixelDensity", {
                    {"dpiX", 1},
                    {"dpiY", 1},
                }},
            }},
            {"browser", {
                {"browserName", browserName},
                {"browserVersion", browserVersion},
            }},
        }},
    };

    return deviceInfo.dump();
}

std::map<std::string, std::string> GssvClient::makeHeaders(const std::string& token,
                                                           const VideoSettings& video) const {
    return {
        {"Authorization", "Bearer " + token},
        {"Content-Type", "application/json; charset=utf-8"},
        {"Accept", "application/json"},
        {"X-MS-Device-Info", buildDeviceInfoHeader(video)},
        {"x-gssv-client", "XboxComBrowser"},
    };
}

bool GssvClient::listConsoles(const StreamingToken& xHomeToken,
                              const VideoSettings& video,
                              std::vector<ConsoleInfo>& outConsoles,
                              std::string& outError) {
    outConsoles.clear();
    outError.clear();

    if (xHomeToken.gsToken.empty() || xHomeToken.baseUri.empty()) {
        outError = "Invalid xHome streaming token.";
        return false;
    }

    const std::string url = stripTrailingSlash(xHomeToken.baseUri) + "/v6/servers/home";
    const HttpResponse resp = http_.get(url, makeHeaders(xHomeToken.gsToken, video));
    if (!resp.ok()) {
        outError = "Failed to list consoles: " + extractJsonError(resp.body, resp.statusCode, resp.error);
        LOG_ERROR("GssvClient", outError);
        return false;
    }

    try {
        const json j = json::parse(resp.body);
        const json* arr = nullptr;
        if (j.is_object() && j.contains("results") && j["results"].is_array()) {
            arr = &j["results"];
        } else if (j.is_array()) {
            arr = &j;
        }

        if (arr) {
            for (const auto& item : *arr) {
                if (!item.is_object()) {
                    continue;
                }
                ConsoleInfo info;
                info.deviceName = safeString(item, "deviceName");
                info.serverId = safeString(item, "serverId");
                info.powerState = safeString(item, "powerState", "Unknown");
                info.consoleType = safeString(item, "consoleType", "Xbox");
                info.playPath = safeString(item, "playPath");
                info.outOfHomeWarning = safeBool(item, "outOfHomeWarning", false);
                info.wirelessWarning = safeBool(item, "wirelessWarning", false);
                info.isDevKit = safeBool(item, "isDevKit", false);
                if (!info.serverId.empty()) {
                    outConsoles.push_back(std::move(info));
                }
            }
        }
    } catch (const std::exception& e) {
        outError = std::string("Failed to parse consoles JSON: ") + e.what();
        LOG_ERROR("GssvClient", outError);
        return false;
    }

    LOG_INFO("GssvClient", "Discovered " + std::to_string(outConsoles.size()) + " Xbox console(s)");
    return true;
}

bool GssvClient::listCloudTitles(const StreamingToken& xCloudToken,
                                 const VideoSettings& video,
                                 std::vector<CloudTitleInfo>& outTitles,
                                 std::string& outError,
                                 int maxTitles) {
    outTitles.clear();
    outError.clear();

    if (xCloudToken.gsToken.empty() || xCloudToken.baseUri.empty()) {
        outError = "Invalid xCloud streaming token.";
        return false;
    }

    const std::string url =
        stripTrailingSlash(xCloudToken.baseUri) + "/v2/titles?mr=" + std::to_string(maxTitles);
    const HttpResponse resp = http_.get(url, makeHeaders(xCloudToken.gsToken, video));
    if (!resp.ok()) {
        outError = "Failed to list xCloud titles: " + extractJsonError(resp.body, resp.statusCode, resp.error);
        LOG_ERROR("GssvClient", outError);
        return false;
    }

    try {
        const json j = json::parse(resp.body);
        const json* arr = nullptr;
        if (j.is_object() && j.contains("results") && j["results"].is_array()) {
            arr = &j["results"];
        } else if (j.is_array()) {
            arr = &j;
        }

        if (arr) {
            for (const auto& item : *arr) {
                if (!item.is_object()) {
                    continue;
                }
                CloudTitleInfo info;
                info.titleId = safeString(item, "titleId");
                if (item.contains("details") && item["details"].is_object()) {
                    const auto& d = item["details"];
                    info.productId = safeString(d, "productId");
                    info.title = safeString(d, "title", safeString(d, "name"));
                    info.publisher = safeString(d, "publisher");
                    if (d.contains("supportedInputTypes") && d["supportedInputTypes"].is_array()) {
                        for (const auto& inputType : d["supportedInputTypes"]) {
                            if (inputType.is_string()) {
                                const std::string lower = toLowerCopy(inputType.get<std::string>());
                                if (lower.find("mkb") != std::string::npos ||
                                    lower.find("mouse") != std::string::npos ||
                                    lower.find("keyboard") != std::string::npos) {
                                    info.supportsKbm = true;
                                }
                            }
                        }
                    }
                }
                if (info.productId.empty()) {
                    info.productId = safeString(item, "productId");
                }
                if (info.title.empty()) {
                    info.title = safeString(item, "title", info.titleId);
                }
                if (!info.titleId.empty()) {
                    outTitles.push_back(std::move(info));
                }
            }
        }
    } catch (const std::exception& e) {
        outError = std::string("Failed to parse xCloud titles JSON: ") + e.what();
        LOG_ERROR("GssvClient", outError);
        return false;
    }

    LOG_INFO("GssvClient", "Loaded " + std::to_string(outTitles.size()) + " xCloud title(s)");
    return true;
}

bool GssvClient::startSession(StreamMode mode,
                              const StreamingToken& token,
                              const std::string& targetId,
                              const AppConfig& config,
                              SessionHandle& outSession,
                              std::string& outError) {
    outSession = SessionHandle{};
    outError.clear();

    if (token.gsToken.empty() || token.baseUri.empty()) {
        outError = "Invalid streaming token.";
        return false;
    }
    if (targetId.empty()) {
        outError = "Missing target console/title ID.";
        return false;
    }

    const std::string baseUri = stripTrailingSlash(token.baseUri);
    const std::string endpoint =
        (mode == StreamMode::RemotePlay) ? "/v5/sessions/home/play" : "/v5/sessions/cloud/play";
    const std::string osName =
        (config.video.deviceProfile == DeviceProfile::SamsungTV) ? "tizen" : "windows";
    const std::string locale = config.locale.empty() ? "en-US" : config.locale;

    json payload = {
        {"titleId", (mode == StreamMode::CloudGaming) ? targetId : ""},
        {"systemUpdateGroup", ""},
        {"clientSessionId", ""},
        {"fallbackRegionNames", json::array()},
        {"settings", {
            {"nanoVersion", "V3;WebrtcTransport.dll"},
            {"enableTextToSpeech", false},
            {"highContrast", 0},
            {"locale", locale},
            {"useIceConnection", false},
            {"timezoneOffsetMinutes", getLocalTimezoneOffsetMinutes()},
            {"sdkType", "web"},
            {"osName", osName},
        }},
    };

    if (mode == StreamMode::RemotePlay) {
        payload["serverId"] = targetId;
    }

    const HttpResponse resp =
        http_.post(baseUri + endpoint, payload.dump(), makeHeaders(token.gsToken, config.video));
    if (!resp.ok()) {
        outError = "Failed to start session: " + extractJsonError(resp.body, resp.statusCode, resp.error);
        LOG_ERROR("GssvClient", outError);
        return false;
    }

    try {
        const json j = json::parse(resp.body);
        std::string sessionPath = safeString(j, "sessionPath");
        if (sessionPath.empty()) {
            outError = "Start session response missing sessionPath.";
            LOG_ERROR("GssvClient", outError);
            return false;
        }
        sessionPath = ensureLeadingSlash(sessionPath);

        std::string sessionId = safeString(j, "sessionId");
        if (sessionId.empty()) {
            const size_t slashPos = sessionPath.find_last_of('/');
            if (slashPos != std::string::npos && slashPos + 1 < sessionPath.size()) {
                sessionId = sessionPath.substr(slashPos + 1);
            }
        }

        outSession.mode = mode;
        outSession.baseUri = baseUri;
        outSession.token = token.gsToken;
        outSession.sessionId = std::move(sessionId);
        outSession.sessionPath = std::move(sessionPath);
    } catch (const std::exception& e) {
        outError = std::string("Failed to parse start session JSON: ") + e.what();
        LOG_ERROR("GssvClient", outError);
        return false;
    }

    LOG_INFO("GssvClient", "Started GSSV session: " + outSession.sessionPath);
    return true;
}

bool GssvClient::pollSessionState(const SessionHandle& session,
                                  const VideoSettings& video,
                                  std::string& outState,
                                  std::string& outError) {
    outState.clear();
    outError.clear();

    const std::string url =
        stripTrailingSlash(session.baseUri) + ensureLeadingSlash(session.sessionPath) + "/state";
    const HttpResponse resp = http_.get(url, makeHeaders(session.token, video));
    if (!resp.ok()) {
        outError = "Session state poll failed: " + extractJsonError(resp.body, resp.statusCode, resp.error);
        LOG_ERROR("GssvClient", outError);
        return false;
    }

    try {
        const json j = json::parse(resp.body);
        outState = safeString(j, "state");
        if (outState == "Failed" && j.contains("errorDetails") && j["errorDetails"].is_object()) {
            const std::string msg = safeString(j["errorDetails"], "message");
            const std::string code = safeString(j["errorDetails"], "code");
            outError = msg.empty() ? code : (code.empty() ? msg : (code + ": " + msg));
        }
        return true;
    } catch (const std::exception& e) {
        outError = std::string("Failed to parse session state JSON: ") + e.what();
        LOG_ERROR("GssvClient", outError);
        return false;
    }
}

bool GssvClient::sendMsalConnect(const SessionHandle& session,
                                 const VideoSettings& video,
                                 const std::string& msalLpt,
                                 std::string& outError) {
    outError.clear();
    if (msalLpt.empty()) {
        outError = "MSAL transfer token is empty.";
        return false;
    }

    const std::string url =
        stripTrailingSlash(session.baseUri) + ensureLeadingSlash(session.sessionPath) + "/connect";
    const json payload = {
        {"userToken", msalLpt},
    };

    const HttpResponse resp = http_.post(url, payload.dump(), makeHeaders(session.token, video));
    if (!resp.ok()) {
        outError = "MSAL /connect failed: " + extractJsonError(resp.body, resp.statusCode, resp.error);
        LOG_ERROR("GssvClient", outError);
        return false;
    }

    LOG_INFO("GssvClient", "Sent MSAL userToken to /connect");
    return true;
}

bool GssvClient::exchangeSdp(const SessionHandle& session,
                             const VideoSettings& video,
                             const std::string& offerSdp,
                             std::string& outAnswerSdp,
                             std::string& outError) {
    outAnswerSdp.clear();
    outError.clear();

    const std::string url =
        stripTrailingSlash(session.baseUri) + ensureLeadingSlash(session.sessionPath) + "/sdp";
    const auto headers = makeHeaders(session.token, video);

    const json payload = {
        {"messageType", "offer"},
        {"requestId", "1"},
        {"sdp", offerSdp},
        {"configuration", {
            {"chatConfiguration", {
                {"bytesPerSample", 2},
                {"expectedClipDurationMs", 20},
                {"format", {
                    {"codec", "opus"},
                    {"container", "webm"},
                }},
                {"numChannels", 1},
                {"sampleFrequencyHz", 24000},
            }},
            {"chat", {{"minVersion", 1}, {"maxVersion", 1}}},
            {"control", {{"minVersion", 1}, {"maxVersion", 3}}},
            {"input", {{"minVersion", 1}, {"maxVersion", 9}}},
            {"message", {{"minVersion", 1}, {"maxVersion", 1}}},
            {"reliableinput", {{"minVersion", 9}, {"maxVersion", 9}}},
            {"unreliableinput", {{"minVersion", 9}, {"maxVersion", 9}}},
        }},
    };

    const HttpResponse postResp = http_.post(url, payload.dump(), headers);
    if (!postResp.ok()) {
        outError = "SDP offer POST failed: " + extractJsonError(postResp.body, postResp.statusCode, postResp.error);
        LOG_ERROR("GssvClient", outError);
        return false;
    }

    for (int attempt = 0; attempt < kMaxExchangePollAttempts; ++attempt) {
        const HttpResponse pollResp = http_.get(url, headers);
        if (!pollResp.error.empty()) {
            outError = "SDP poll network error: " + pollResp.error;
            LOG_ERROR("GssvClient", outError);
            return false;
        }
        if (pollResp.statusCode == 204 || (pollResp.ok() && pollResp.body.empty())) {
            std::this_thread::sleep_for(std::chrono::milliseconds(kExchangePollSleepMs));
            continue;
        }
        if (!pollResp.ok()) {
            outError = "SDP poll failed: " + extractJsonError(pollResp.body, pollResp.statusCode, pollResp.error);
            LOG_ERROR("GssvClient", outError);
            return false;
        }
        const int parsed = parseSdpExchangeBody(pollResp.body, outAnswerSdp, outError);
        if (parsed == 1) {
            return true;
        }
        if (parsed < 0) {
            LOG_ERROR("GssvClient", outError);
            return false;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(kExchangePollSleepMs));
    }

    outError = "Timed out waiting for remote SDP answer.";
    LOG_ERROR("GssvClient", outError);
    return false;
}

bool GssvClient::exchangeChatRenegotiationSdp(const SessionHandle& session,
                                              const VideoSettings& video,
                                              const std::string& offerSdp,
                                              std::string& outAnswerSdp,
                                              std::string& outError) {
    outAnswerSdp.clear();
    outError.clear();

    const std::string url =
        stripTrailingSlash(session.baseUri) + ensureLeadingSlash(session.sessionPath) + "/sdp";
    const auto headers = makeHeaders(session.token, video);

    const json payload = {
        {"messageType", "offer"},
        {"requestId", 2},
        {"sdp", offerSdp},
        {"configuration", {
            {"isMediaStreamsChatRenegotiation", true},
        }},
    };

    const HttpResponse postResp = http_.post(url, payload.dump(), headers);
    if (!postResp.ok()) {
        outError = "Chat renegotiation SDP POST failed: " +
                   extractJsonError(postResp.body, postResp.statusCode, postResp.error);
        LOG_ERROR("GssvClient", outError);
        return false;
    }

    for (int attempt = 0; attempt < kMaxExchangePollAttempts; ++attempt) {
        const HttpResponse pollResp = http_.get(url, headers);
        if (!pollResp.error.empty()) {
            outError = "Chat renegotiation SDP poll network error: " + pollResp.error;
            LOG_ERROR("GssvClient", outError);
            return false;
        }
        if (pollResp.statusCode == 204 || (pollResp.ok() && pollResp.body.empty())) {
            std::this_thread::sleep_for(std::chrono::milliseconds(kExchangePollSleepMs));
            continue;
        }
        if (!pollResp.ok()) {
            outError = "Chat renegotiation SDP poll failed: " +
                       extractJsonError(pollResp.body, pollResp.statusCode, pollResp.error);
            LOG_ERROR("GssvClient", outError);
            return false;
        }
        const int parsed = parseSdpExchangeBody(pollResp.body, outAnswerSdp, outError);
        if (parsed == 1) {
            return true;
        }
        if (parsed < 0) {
            LOG_ERROR("GssvClient", outError);
            return false;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(kExchangePollSleepMs));
    }

    outError = "Timed out waiting for chat renegotiation SDP answer.";
    LOG_ERROR("GssvClient", outError);
    return false;
}

bool GssvClient::exchangeIce(const SessionHandle& session,
                             const VideoSettings& video,
                             const std::vector<RemoteIceCandidate>& localCandidates,
                             std::vector<RemoteIceCandidate>& outRemoteCandidates,
                             std::string& outError) {
    outRemoteCandidates.clear();
    outError.clear();

    const std::string url =
        stripTrailingSlash(session.baseUri) + ensureLeadingSlash(session.sessionPath) + "/ice";
    const auto headers = makeHeaders(session.token, video);

    json candidatesJson = json::array();
    for (const auto& c : localCandidates) {
        candidatesJson.push_back({
            {"candidate", c.candidate},
            {"sdpMid", c.sdpMid},
            {"sdpMLineIndex", c.sdpMLineIndex},
        });
    }

    // Greenlight / Xbox GSSV v5 /ice format
    json payload = {
        {"messageType", "iceCandidate"},
        {"candidate", candidatesJson},
    };

    HttpResponse postResp = http_.post(url, payload.dump(), headers);
    if (!postResp.ok() && postResp.statusCode == 400) {
        // Fallback 1: xbox-xcloud-player object array format
        json objPayload = { {"candidates", candidatesJson} };
        postResp = http_.post(url, objPayload.dump(), headers);
    }
    if (!postResp.ok() && postResp.statusCode == 400) {
        // Fallback 2: stringified candidates array format
        json strCandidates = json::array();
        for (const auto& c : localCandidates) {
            json item = {
                {"candidate", c.candidate},
                {"sdpMid", c.sdpMid},
                {"sdpMLineIndex", c.sdpMLineIndex},
            };
            strCandidates.push_back(item.dump());
        }
        json altPayload = { {"candidates", strCandidates} };
        postResp = http_.post(url, altPayload.dump(), headers);
    }
    if (!postResp.ok()) {
        outError = "ICE POST failed: " + extractJsonError(postResp.body, postResp.statusCode, postResp.error);
        LOG_ERROR("GssvClient", outError);
        return false;
    }

    for (int attempt = 0; attempt < kMaxExchangePollAttempts; ++attempt) {
        const HttpResponse pollResp = http_.get(url, headers);
        if (!pollResp.error.empty()) {
            outError = "ICE poll network error: " + pollResp.error;
            LOG_ERROR("GssvClient", outError);
            return false;
        }
        if (pollResp.statusCode == 204 || (pollResp.ok() && pollResp.body.empty())) {
            std::this_thread::sleep_for(std::chrono::milliseconds(kExchangePollSleepMs));
            continue;
        }
        if (!pollResp.ok()) {
            outError = "ICE poll failed: " + extractJsonError(pollResp.body, pollResp.statusCode, pollResp.error);
            LOG_ERROR("GssvClient", outError);
            return false;
        }

        try {
            const json j = json::parse(pollResp.body);
            if (j.contains("errorDetails") && j["errorDetails"].is_object()) {
                const std::string msg = safeString(j["errorDetails"], "message");
                const std::string code = safeString(j["errorDetails"], "code");
                if (!msg.empty() || !code.empty()) {
                    outError = "ICE exchange error: " + (msg.empty() ? code : msg);
                    LOG_ERROR("GssvClient", outError);
                    return false;
                }
            }
            if (j.contains("exchangeResponse")) {
                const auto& ex = j["exchangeResponse"];
                if (ex.is_null()) {
                    std::this_thread::sleep_for(std::chrono::milliseconds(kExchangePollSleepMs));
                    continue;
                }
                if (ex.is_string()) {
                    const std::string exStr = ex.get<std::string>();
                    if (exStr.empty()) {
                        std::this_thread::sleep_for(std::chrono::milliseconds(kExchangePollSleepMs));
                        continue;
                    }
                    const json inner = json::parse(exStr);
                    if (inner.is_array()) {
                        parseCandidateArray(inner, outRemoteCandidates);
                    } else if (inner.is_object() && inner.contains("candidates")) {
                        parseCandidateArray(inner["candidates"], outRemoteCandidates);
                    }
                } else if (ex.is_array()) {
                    parseCandidateArray(ex, outRemoteCandidates);
                } else if (ex.is_object() && ex.contains("candidates")) {
                    parseCandidateArray(ex["candidates"], outRemoteCandidates);
                }
            } else if (j.is_array()) {
                parseCandidateArray(j, outRemoteCandidates);
            } else if (j.is_object() && j.contains("candidates")) {
                parseCandidateArray(j["candidates"], outRemoteCandidates);
            }
            return true;
        } catch (const std::exception& e) {
            outError = std::string("Failed to parse ICE exchange response: ") + e.what();
            LOG_ERROR("GssvClient", outError);
            return false;
        }
    }

    outError = "Timed out waiting for remote ICE candidates.";
    LOG_ERROR("GssvClient", outError);
    return false;
}

bool GssvClient::sendKeepalive(const SessionHandle& session, const VideoSettings& video) {
    if (session.baseUri.empty() || session.sessionPath.empty() || session.token.empty()) {
        return false;
    }
    const std::string url =
        stripTrailingSlash(session.baseUri) + ensureLeadingSlash(session.sessionPath) + "/keepalive";
    const HttpResponse resp = http_.post(url, "", makeHeaders(session.token, video));
    if (!resp.ok()) {
        LOG_WARN("GssvClient", "Keepalive failed: " + extractJsonError(resp.body, resp.statusCode, resp.error));
        return false;
    }
    return true;
}

bool GssvClient::stopSession(const SessionHandle& session, const VideoSettings& video) {
    if (session.baseUri.empty() || session.sessionPath.empty() || session.token.empty()) {
        return false;
    }
    const std::string url =
        stripTrailingSlash(session.baseUri) + ensureLeadingSlash(session.sessionPath);
    const HttpResponse resp = http_.del(url, makeHeaders(session.token, video));
    if (!resp.ok()) {
        LOG_WARN("GssvClient", "Stop session failed: " + extractJsonError(resp.body, resp.statusCode, resp.error));
        return false;
    }
    LOG_INFO("GssvClient", "Stopped GSSV session: " + session.sessionPath);
    return true;
}

} // namespace xcited
