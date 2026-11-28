#pragma once

#include "core/http_client.h"
#include <string>
#include <vector>
#include <cstdint>
#include <atomic>

namespace xcited {

struct DeviceCodeInfo {
    std::string userCode;
    std::string deviceCode;
    std::string verificationUri;
    std::string message;
    int expiresIn = 900;
    int intervalSec = 5;
};

struct GssvRegion {
    std::string name;
    std::string baseUri;
    bool isDefault = false;
};

struct StreamingToken {
    std::string gsToken;
    std::string market;
    std::string baseUri;
    std::vector<GssvRegion> regions;
    int64_t expiresAtEpochSec = 0;

    bool valid() const;
};

struct AuthState {
    bool signedIn = false;
    bool hasXHome = false;
    bool hasXCloud = false;
    std::string gamertag;
    std::string userHash;
    StreamingToken xHomeToken;
    StreamingToken xCloudToken;
    std::string lastError;
};

class XboxAuth {
public:
    explicit XboxAuth(const std::string& vaultPath);

    void setRegionIpOverride(const std::string& ip);
    void setPreferredRegion(const std::string& regionName);

    bool hasSavedCredentials() const;
    // Instant (<2ms, zero network) local restore of encrypted vault session so UI can open directly to dashboard.
    bool restoreCachedSession();
    bool trySilentSignIn(std::string& outError);

    bool startDeviceCodeFlow(DeviceCodeInfo& outInfo, std::string& outError);
    // Polls once; returns 1 on success, 0 on authorization_pending, -1 on fatal error
    int pollDeviceCodeOnce(const std::string& deviceCode, std::string& outError);

    bool refreshStreamingTokens(std::string& outError);
    bool acquireMsalTransferToken(std::string& outLpt, std::string& outError);

    void signOut();
    const AuthState& state() const { return state_; }

private:
    bool saveOAuthTokens();
    bool loadOAuthTokens();
    bool refreshOAuthAccessToken(std::string& outError);
    bool exchangeXblAndXsts(std::string& outGssvXsts, std::string& outError);
    bool fetchOfferingToken(const std::string& gssvXsts, const std::string& offering, StreamingToken& outToken, std::string& outError);

    std::string vaultPath_;
    std::string preferredRegion_;
    HttpClient http_;

    std::string oauthAccessToken_;
    std::string oauthRefreshToken_;
    int64_t oauthExpiresAt_ = 0;

    AuthState state_;
};

} // namespace xcited
