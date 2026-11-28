#include "auth/xbox_auth.h"
#include "auth/dpapi_vault.h"
#include "core/logger.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <sstream>
#include <string>

namespace xcited {
namespace {

using json = nlohmann::json;

constexpr const char* kClientId = "1f907974-e22b-4810-a9de-d9647380c97e";
constexpr const char* kOAuthScope = "xboxlive.signin openid profile offline_access";
constexpr const char* kMsalTransferScope =
    "service::http://Passport.NET/purpose::PURPOSE_XBOX_CLOUD_CONSOLE_TRANSFER_TOKEN";

constexpr const char* kDeviceCodeUrl =
    "https://login.microsoftonline.com/consumers/oauth2/v2.0/devicecode";
constexpr const char* kTokenUrl =
    "https://login.microsoftonline.com/consumers/oauth2/v2.0/token";
constexpr const char* kLiveTokenUrl =
    "https://login.live.com/oauth20_token.srf";
constexpr const char* kXblUserAuthUrl =
    "https://user.auth.xboxlive.com/user/authenticate";
constexpr const char* kXstsAuthorizeUrl =
    "https://xsts.auth.xboxlive.com/xsts/authorize";

int64_t nowEpochSec() {
    const auto now = std::chrono::system_clock::now();
    return std::chrono::duration_cast<std::chrono::seconds>(now.time_since_epoch()).count();
}

std::string urlEncode(const std::string& input) {
    std::string out;
    out.reserve(input.size() * 3);
    static constexpr char kHex[] = "0123456789ABCDEF";
    for (unsigned char c : input) {
        if ((c >= 'A' && c <= 'Z') ||
            (c >= 'a' && c <= 'z') ||
            (c >= '0' && c <= '9') ||
            c == '-' || c == '_' || c == '.' || c == '~') {
            out.push_back(static_cast<char>(c));
        } else {
            out.push_back('%');
            out.push_back(kHex[(c >> 4) & 0x0F]);
            out.push_back(kHex[c & 0x0F]);
        }
    }
    return out;
}

bool equalsIgnoreCase(const std::string& a, const std::string& b) {
    if (a.size() != b.size()) {
        return false;
    }
    for (size_t i = 0; i < a.size(); ++i) {
        if (std::tolower(static_cast<unsigned char>(a[i])) !=
            std::tolower(static_cast<unsigned char>(b[i]))) {
            return false;
        }
    }
    return true;
}

std::string stripTrailingSlash(std::string uri) {
    while (!uri.empty() && uri.back() == '/') {
        uri.pop_back();
    }
    return uri;
}

std::string selectRegionBaseUri(const std::vector<GssvRegion>& regions,
                                const std::string& preferredRegion,
                                const std::string& fallbackUri) {
    if (!preferredRegion.empty()) {
        for (const auto& r : regions) {
            if (equalsIgnoreCase(r.name, preferredRegion) && !r.baseUri.empty()) {
                return stripTrailingSlash(r.baseUri);
            }
        }
    }
    for (const auto& r : regions) {
        if (r.isDefault && !r.baseUri.empty()) {
            return stripTrailingSlash(r.baseUri);
        }
    }
    for (const auto& r : regions) {
        if (!r.baseUri.empty()) {
            return stripTrailingSlash(r.baseUri);
        }
    }
    return stripTrailingSlash(fallbackUri);
}

std::string describeXstsError(uint64_t xerr) {
    switch (xerr) {
        case 2148916233ULL:
            return "This Microsoft account does not have an Xbox profile.";
        case 2148916235ULL:
            return "Xbox Live is not available in this account's region.";
        case 2148916236ULL:
        case 2148916237ULL:
            return "Adult verification is required for this Xbox account.";
        case 2148916238ULL:
            return "This is a child account and must be added to a Microsoft Family.";
        default:
            return "XSTS error code " + std::to_string(xerr);
    }
}

std::filesystem::path pathFromUtf8(const std::string& utf8Path) {
    return std::filesystem::path(
        std::u8string(reinterpret_cast<const char8_t*>(utf8Path.data()), utf8Path.size()));
}

} // namespace

bool StreamingToken::valid() const {
    return !gsToken.empty() && !baseUri.empty() && expiresAtEpochSec > (nowEpochSec() + 60);
}

XboxAuth::XboxAuth(const std::string& vaultPath)
    : vaultPath_(vaultPath) {}

void XboxAuth::setRegionIpOverride(const std::string& ip) {
    if (ip.empty()) {
        http_.clearDefaultHeader("X-Forwarded-For");
    } else {
        http_.setDefaultHeader("X-Forwarded-For", ip);
    }
}

void XboxAuth::setPreferredRegion(const std::string& regionName) {
    preferredRegion_ = regionName;
    if (!state_.xHomeToken.regions.empty()) {
        state_.xHomeToken.baseUri = selectRegionBaseUri(
            state_.xHomeToken.regions, preferredRegion_, state_.xHomeToken.baseUri);
    }
    if (!state_.xCloudToken.regions.empty()) {
        state_.xCloudToken.baseUri = selectRegionBaseUri(
            state_.xCloudToken.regions, preferredRegion_, state_.xCloudToken.baseUri);
    }
}

bool XboxAuth::hasSavedCredentials() const {
    if (vaultPath_.empty()) {
        return false;
    }
    std::error_code ec;
    const auto p = pathFromUtf8(vaultPath_);
    return std::filesystem::is_regular_file(p, ec) && !ec &&
           std::filesystem::file_size(p, ec) > 0 && !ec;
}

bool XboxAuth::restoreCachedSession() {
    if (!loadOAuthTokens()) {
        return false;
    }
    if (state_.xHomeToken.valid()) {
        state_.signedIn = true;
        state_.hasXHome = true;
        state_.lastError.clear();
        LOG_INFO("XboxAuth", "Restored valid cached session for " +
                                 (state_.gamertag.empty() ? "Xbox user" : state_.gamertag) +
                                 " (instant startup, 0 network calls).");
        return true;
    }
    if (!oauthRefreshToken_.empty()) {
        // User has valid saved credentials; enter dashboard immediately while refreshing streaming token in background
        state_.signedIn = true;
        state_.hasXHome = false;
        state_.lastError.clear();
        return true;
    }
    return false;
}

bool XboxAuth::trySilentSignIn(std::string& outError) {
    outError.clear();
    if (!loadOAuthTokens()) {
        outError = "No saved credentials found.";
        state_.lastError = outError;
        return false;
    }

    // Fast path: cached xHome streaming token is still valid (with >5 min margin) -> zero network calls!
    const int64_t now = nowEpochSec();
    if (!state_.xHomeToken.gsToken.empty() && !state_.xHomeToken.baseUri.empty() &&
        state_.xHomeToken.expiresAtEpochSec > (now + 300)) {
        state_.signedIn = true;
        state_.hasXHome = true;
        state_.lastError.clear();
        return true;
    }

    bool refreshedOAuth = false;
    if (oauthAccessToken_.empty() || now >= (oauthExpiresAt_ - 120)) {
        if (!refreshOAuthAccessToken(outError)) {
            state_.lastError = outError;
            return false;
        }
        refreshedOAuth = true;
    }

    if (!refreshStreamingTokens(outError)) {
        // Retry once after forcing an OAuth access token refresh in case the cached token was revoked
        if (!refreshedOAuth && !oauthRefreshToken_.empty()) {
            std::string refreshErr;
            if (refreshOAuthAccessToken(refreshErr)) {
                outError.clear();
                if (refreshStreamingTokens(outError)) {
                    state_.signedIn = true;
                    state_.lastError.clear();
                    return true;
                }
            }
        }
        state_.signedIn = false;
        state_.lastError = outError;
        return false;
    }

    state_.signedIn = true;
    state_.lastError.clear();
    // Persist gamertag + 4-hour xHomeToken in encrypted vault for instant (<5ms) subsequent launches
    saveOAuthTokens();
    return true;
}

bool XboxAuth::startDeviceCodeFlow(DeviceCodeInfo& outInfo, std::string& outError) {
    outInfo = DeviceCodeInfo{};
    outError.clear();

    const std::string body =
        "client_id=" + urlEncode(kClientId) +
        "&scope=" + urlEncode(kOAuthScope);

    const std::map<std::string, std::string> headers = {
        {"Content-Type", "application/x-www-form-urlencoded"},
        {"Accept", "application/json"},
    };

    const HttpResponse resp = http_.post(kDeviceCodeUrl, body, headers);
    if (!resp.error.empty()) {
        outError = "Device code request failed: " + resp.error;
        LOG_ERROR("XboxAuth", outError);
        return false;
    }

    json j;
    try {
        j = json::parse(resp.body);
    } catch (const std::exception& e) {
        outError = std::string("Invalid device code JSON response (HTTP ") +
                   std::to_string(resp.statusCode) + "): " + e.what();
        LOG_ERROR("XboxAuth", outError);
        return false;
    }

    if (!resp.ok()) {
        outError = j.value("error_description",
                           j.value("error", "Device code HTTP " + std::to_string(resp.statusCode)));
        LOG_ERROR("XboxAuth", outError);
        return false;
    }

    outInfo.userCode = j.value("user_code", "");
    outInfo.deviceCode = j.value("device_code", "");
    outInfo.verificationUri = j.value("verification_uri", j.value("verification_url", ""));
    outInfo.message = j.value("message", "");
    outInfo.expiresIn = j.value("expires_in", 900);
    outInfo.intervalSec = j.value("interval", 5);

    if (outInfo.userCode.empty() || outInfo.deviceCode.empty()) {
        outError = "Device code response missing user_code or device_code.";
        LOG_ERROR("XboxAuth", outError);
        return false;
    }

    LOG_INFO("XboxAuth", "Started Microsoft OAuth device code flow (code: " + outInfo.userCode + ")");
    return true;
}

int XboxAuth::pollDeviceCodeOnce(const std::string& deviceCode, std::string& outError) {
    outError.clear();
    if (deviceCode.empty()) {
        outError = "Empty device code.";
        return -1;
    }

    const std::string body =
        "grant_type=" + urlEncode("urn:ietf:params:oauth:grant-type:device_code") +
        "&client_id=" + urlEncode(kClientId) +
        "&device_code=" + urlEncode(deviceCode);

    const std::map<std::string, std::string> headers = {
        {"Content-Type", "application/x-www-form-urlencoded"},
        {"Accept", "application/json"},
    };

    const HttpResponse resp = http_.post(kTokenUrl, body, headers);
    if (!resp.error.empty()) {
        outError = "Token poll network error: " + resp.error;
        LOG_WARN("XboxAuth", outError);
        return 0; // Transient network hiccup; caller may keep polling
    }

    json j;
    try {
        j = json::parse(resp.body);
    } catch (const std::exception& e) {
        outError = std::string("Invalid token poll JSON (HTTP ") +
                   std::to_string(resp.statusCode) + "): " + e.what();
        LOG_ERROR("XboxAuth", outError);
        return -1;
    }

    if (!resp.ok()) {
        const std::string errCode = j.value("error", "");
        if (errCode == "authorization_pending" || errCode == "slow_down") {
            return 0;
        }
        outError = j.value("error_description",
                           errCode.empty() ? ("HTTP " + std::to_string(resp.statusCode)) : errCode);
        state_.lastError = outError;
        LOG_ERROR("XboxAuth", "Device code poll failed: " + outError);
        return -1;
    }

    oauthAccessToken_ = j.value("access_token", "");
    oauthRefreshToken_ = j.value("refresh_token", "");
    const int64_t expiresIn = j.value("expires_in", 3600);
    oauthExpiresAt_ = nowEpochSec() + expiresIn;

    if (oauthAccessToken_.empty()) {
        outError = "OAuth token response missing access_token.";
        state_.lastError = outError;
        return -1;
    }

    if (!saveOAuthTokens()) {
        LOG_WARN("XboxAuth", "Failed to persist OAuth tokens to DPAPI vault.");
    }

    if (!refreshStreamingTokens(outError)) {
        state_.signedIn = false;
        state_.lastError = outError;
        return -1;
    }

    state_.signedIn = true;
    state_.lastError.clear();
    LOG_INFO("XboxAuth", "Signed in as " + (state_.gamertag.empty() ? state_.userHash : state_.gamertag));
    return 1;
}

bool XboxAuth::refreshStreamingTokens(std::string& outError) {
    outError.clear();

    if (oauthAccessToken_.empty() || nowEpochSec() >= (oauthExpiresAt_ - 120)) {
        if (oauthRefreshToken_.empty()) {
            outError = "No OAuth credentials available.";
            state_.lastError = outError;
            return false;
        }
        if (!refreshOAuthAccessToken(outError)) {
            state_.lastError = outError;
            return false;
        }
    }

    std::string gssvXsts;
    if (!exchangeXblAndXsts(gssvXsts, outError)) {
        state_.lastError = outError;
        return false;
    }

    // 1. xHome (Remote Play) - required
    std::string xHomeErr;
    StreamingToken newXHome;
    if (!fetchOfferingToken(gssvXsts, "xhome", newXHome, xHomeErr)) {
        state_.hasXHome = false;
        outError = "xHome offering login failed: " + xHomeErr;
        state_.lastError = outError;
        LOG_ERROR("XboxAuth", outError);
        return false;
    }
    state_.xHomeToken = std::move(newXHome);
    state_.hasXHome = true;
    state_.xCloudToken = StreamingToken{};
    state_.hasXCloud = false;

    state_.signedIn = true;
    state_.lastError.clear();
    // Persist gamertag + 4-hour xHomeToken in encrypted vault for instant (<5ms) subsequent launches
    saveOAuthTokens();
    return true;
}

bool XboxAuth::acquireMsalTransferToken(std::string& outLpt, std::string& outError) {
    outLpt.clear();
    outError.clear();

    if (oauthRefreshToken_.empty()) {
        loadOAuthTokens();
    }
    if (oauthRefreshToken_.empty()) {
        outError = "Missing OAuth refresh token for MSAL console transfer token.";
        LOG_ERROR("XboxAuth", outError);
        return false;
    }

    const std::string body =
        "client_id=" + urlEncode(kClientId) +
        "&scope=" + urlEncode(kMsalTransferScope) +
        "&grant_type=refresh_token" +
        "&refresh_token=" + urlEncode(oauthRefreshToken_);

    const std::map<std::string, std::string> headers = {
        {"Content-Type", "application/x-www-form-urlencoded"},
        {"Accept", "application/json"},
    };

    const HttpResponse resp = http_.post(kLiveTokenUrl, body, headers);
    if (!resp.error.empty()) {
        outError = "MSAL transfer token request failed: " + resp.error;
        LOG_ERROR("XboxAuth", outError);
        return false;
    }

    json j;
    try {
        j = json::parse(resp.body);
    } catch (const std::exception& e) {
        outError = std::string("Invalid MSAL transfer token JSON (HTTP ") +
                   std::to_string(resp.statusCode) + "): " + e.what();
        LOG_ERROR("XboxAuth", outError);
        return false;
    }

    if (!resp.ok()) {
        outError = j.value("error_description",
                           j.value("error", "MSAL transfer token HTTP " + std::to_string(resp.statusCode)));
        LOG_ERROR("XboxAuth", outError);
        return false;
    }

    outLpt = j.value("access_token", "");
    if (outLpt.empty()) {
        outError = "MSAL transfer token response missing access_token.";
        LOG_ERROR("XboxAuth", outError);
        return false;
    }

    LOG_INFO("XboxAuth", "Acquired MSAL console transfer token (LPT)");
    return true;
}

void XboxAuth::signOut() {
    oauthAccessToken_.clear();
    oauthRefreshToken_.clear();
    oauthExpiresAt_ = 0;
    state_ = AuthState{};
    DpapiVault::deleteSecret(vaultPath_);
    LOG_INFO("XboxAuth", "Signed out and deleted saved credentials.");
}

bool XboxAuth::saveOAuthTokens() {
    if (vaultPath_.empty()) {
        return false;
    }
    json j = {
        {"access_token", oauthAccessToken_},
        {"refresh_token", oauthRefreshToken_},
        {"expires_at", oauthExpiresAt_},
        {"gamertag", state_.gamertag},
        {"user_hash", state_.userHash},
    };
    if (!state_.xHomeToken.gsToken.empty() && !state_.xHomeToken.baseUri.empty()) {
        json regionsArr = json::array();
        for (const auto& r : state_.xHomeToken.regions) {
            regionsArr.push_back({
                {"name", r.name},
                {"baseUri", r.baseUri},
                {"isDefault", r.isDefault},
            });
        }
        j["xhome_token"] = {
            {"gsToken", state_.xHomeToken.gsToken},
            {"market", state_.xHomeToken.market},
            {"baseUri", state_.xHomeToken.baseUri},
            {"expiresAt", state_.xHomeToken.expiresAtEpochSec},
            {"regions", regionsArr},
        };
    }
    return DpapiVault::saveSecret(vaultPath_, j.dump());
}

bool XboxAuth::loadOAuthTokens() {
    if (vaultPath_.empty()) {
        return false;
    }
    std::string plaintext;
    if (!DpapiVault::loadSecret(vaultPath_, plaintext)) {
        return false;
    }
    try {
        const json j = json::parse(plaintext);
        oauthAccessToken_ = j.value("access_token", "");
        oauthRefreshToken_ = j.value("refresh_token", "");
        oauthExpiresAt_ = j.value("expires_at", static_cast<int64_t>(0));

        const std::string savedGtg = j.value("gamertag", "");
        if (!savedGtg.empty()) {
            state_.gamertag = savedGtg;
        }
        const std::string savedUhs = j.value("user_hash", "");
        if (!savedUhs.empty()) {
            state_.userHash = savedUhs;
        }
        if (j.contains("xhome_token") && j["xhome_token"].is_object()) {
            const auto& xh = j["xhome_token"];
            StreamingToken cached;
            cached.gsToken = xh.value("gsToken", "");
            cached.market = xh.value("market", "");
            cached.baseUri = xh.value("baseUri", "");
            cached.expiresAtEpochSec = xh.value("expiresAt", static_cast<int64_t>(0));
            if (xh.contains("regions") && xh["regions"].is_array()) {
                for (const auto& r : xh["regions"]) {
                    if (!r.is_object()) continue;
                    GssvRegion reg;
                    reg.name = r.value("name", "");
                    reg.baseUri = r.value("baseUri", "");
                    reg.isDefault = r.value("isDefault", false);
                    if (!reg.baseUri.empty()) {
                        cached.regions.push_back(std::move(reg));
                    }
                }
            }
            if (!cached.regions.empty()) {
                cached.baseUri = selectRegionBaseUri(cached.regions, preferredRegion_, cached.baseUri);
            }
            if (cached.valid()) {
                state_.xHomeToken = std::move(cached);
                state_.hasXHome = true;
            }
        }
        return !oauthRefreshToken_.empty() || !oauthAccessToken_.empty();
    } catch (const std::exception& e) {
        LOG_ERROR("XboxAuth", std::string("Failed to parse vaulted OAuth JSON: ") + e.what());
        return false;
    }
}

bool XboxAuth::refreshOAuthAccessToken(std::string& outError) {
    outError.clear();
    if (oauthRefreshToken_.empty()) {
        outError = "No refresh token available.";
        return false;
    }

    const std::string body =
        "grant_type=refresh_token"
        "&client_id=" + urlEncode(kClientId) +
        "&scope=" + urlEncode(kOAuthScope) +
        "&refresh_token=" + urlEncode(oauthRefreshToken_);

    const std::map<std::string, std::string> headers = {
        {"Content-Type", "application/x-www-form-urlencoded"},
        {"Accept", "application/json"},
    };

    const HttpResponse resp = http_.post(kTokenUrl, body, headers);
    if (!resp.error.empty()) {
        outError = "OAuth refresh failed: " + resp.error;
        LOG_ERROR("XboxAuth", outError);
        return false;
    }

    json j;
    try {
        j = json::parse(resp.body);
    } catch (const std::exception& e) {
        outError = std::string("Invalid OAuth refresh JSON (HTTP ") +
                   std::to_string(resp.statusCode) + "): " + e.what();
        LOG_ERROR("XboxAuth", outError);
        return false;
    }

    if (!resp.ok()) {
        outError = j.value("error_description",
                           j.value("error", "OAuth refresh HTTP " + std::to_string(resp.statusCode)));
        LOG_ERROR("XboxAuth", outError);
        return false;
    }

    const std::string newAccess = j.value("access_token", "");
    if (newAccess.empty()) {
        outError = "OAuth refresh response missing access_token.";
        return false;
    }

    oauthAccessToken_ = newAccess;
    const std::string newRefresh = j.value("refresh_token", "");
    if (!newRefresh.empty()) {
        oauthRefreshToken_ = newRefresh;
    }
    const int64_t expiresIn = j.value("expires_in", 3600);
    oauthExpiresAt_ = nowEpochSec() + expiresIn;

    saveOAuthTokens();
    LOG_INFO("XboxAuth", "Refreshed Microsoft OAuth access token.");
    return true;
}

bool XboxAuth::exchangeXblAndXsts(std::string& outGssvXsts, std::string& outError) {
    outGssvXsts.clear();
    outError.clear();

    const std::map<std::string, std::string> xblHeaders = {
        {"Content-Type", "application/json"},
        {"Accept", "application/json"},
        {"x-xbl-contract-version", "1"},
    };

    // Step 1: XBL User Authenticate
    const json userAuthReq = {
        {"Properties", {
            {"AuthMethod", "RPS"},
            {"RpsTicket", "d=" + oauthAccessToken_},
            {"SiteName", "user.auth.xboxlive.com"},
        }},
        {"RelyingParty", "http://auth.xboxlive.com"},
        {"TokenType", "JWT"},
    };

    const HttpResponse xblResp = http_.post(kXblUserAuthUrl, userAuthReq.dump(), xblHeaders);
    if (!xblResp.ok()) {
        outError = "XBL user authentication failed (HTTP " + std::to_string(xblResp.statusCode) +
                   (xblResp.error.empty() ? "" : (": " + xblResp.error)) + ")";
        LOG_ERROR("XboxAuth", outError);
        return false;
    }

    std::string xblToken;
    try {
        const json j = json::parse(xblResp.body);
        xblToken = j.value("Token", "");
        if (j.contains("DisplayClaims") && j["DisplayClaims"].contains("xui") &&
            j["DisplayClaims"]["xui"].is_array() && !j["DisplayClaims"]["xui"].empty()) {
            state_.userHash = j["DisplayClaims"]["xui"][0].value("uhs", "");
        }
    } catch (const std::exception& e) {
        outError = std::string("Failed to parse XBL user auth response: ") + e.what();
        LOG_ERROR("XboxAuth", outError);
        return false;
    }

    if (xblToken.empty()) {
        outError = "XBL user auth response missing Token.";
        LOG_ERROR("XboxAuth", outError);
        return false;
    }

    // Step 2 (optional, non-fatal): Fetch Xbox Live XSTS to retrieve Gamertag (skip if already cached!)
    if (state_.gamertag.empty()) {
        const json profileReq = {
            {"Properties", {
                {"SandboxId", "RETAIL"},
                {"UserTokens", json::array({xblToken})},
            }},
            {"RelyingParty", "http://xboxlive.com"},
            {"TokenType", "JWT"},
        };

        const HttpResponse profileResp = http_.post(kXstsAuthorizeUrl, profileReq.dump(), xblHeaders);
        if (profileResp.ok()) {
            try {
                const json pj = json::parse(profileResp.body);
                if (pj.contains("DisplayClaims") && pj["DisplayClaims"].contains("xui") &&
                    pj["DisplayClaims"]["xui"].is_array() && !pj["DisplayClaims"]["xui"].empty()) {
                    const auto& xui = pj["DisplayClaims"]["xui"][0];
                    const std::string gtg = xui.value("gtg", "");
                    if (!gtg.empty()) {
                        state_.gamertag = gtg;
                    }
                    const std::string uhs = xui.value("uhs", "");
                    if (!uhs.empty()) {
                        state_.userHash = uhs;
                    }
                }
            } catch (...) {
                // Non-fatal; gamertag is purely informational
            }
        }
    }

    // Step 3: Fetch GSSV XSTS Token
    const json gssvReq = {
        {"Properties", {
            {"SandboxId", "RETAIL"},
            {"UserTokens", json::array({xblToken})},
        }},
        {"RelyingParty", "http://gssv.xboxlive.com/"},
        {"TokenType", "JWT"},
    };

    const HttpResponse xstsResp = http_.post(kXstsAuthorizeUrl, gssvReq.dump(), xblHeaders);
    if (!xstsResp.ok()) {
        std::string detail;
        try {
            const json errJ = json::parse(xstsResp.body);
            if (errJ.contains("XErr") && errJ["XErr"].is_number_unsigned()) {
                detail = ": " + describeXstsError(errJ["XErr"].get<uint64_t>());
            } else if (errJ.contains("Message") && errJ["Message"].is_string()) {
                detail = ": " + errJ["Message"].get<std::string>();
            }
        } catch (...) {}

        outError = "GSSV XSTS authorization failed (HTTP " + std::to_string(xstsResp.statusCode) + ")" +
                   (xstsResp.error.empty() ? detail : (": " + xstsResp.error));
        LOG_ERROR("XboxAuth", outError);
        return false;
    }

    try {
        const json j = json::parse(xstsResp.body);
        outGssvXsts = j.value("Token", "");
    } catch (const std::exception& e) {
        outError = std::string("Failed to parse GSSV XSTS response: ") + e.what();
        LOG_ERROR("XboxAuth", outError);
        return false;
    }

    if (outGssvXsts.empty()) {
        outError = "GSSV XSTS response missing Token.";
        LOG_ERROR("XboxAuth", outError);
        return false;
    }

    return true;
}

bool XboxAuth::fetchOfferingToken(const std::string& gssvXsts,
                                  const std::string& offering,
                                  StreamingToken& outToken,
                                  std::string& outError) {
    outToken = StreamingToken{};
    outError.clear();

    const std::string defaultHost = "https://" + offering + ".gssv-play-prod.xboxlive.com";
    const std::string url = defaultHost + "/v2/login/user";

    const json reqBody = {
        {"token", gssvXsts},
        {"offeringId", offering},
    };

    const std::map<std::string, std::string> headers = {
        {"Content-Type", "application/json"},
        {"Accept", "application/json"},
        {"x-gssv-client", "XboxComBrowser"},
    };

    const HttpResponse resp = http_.post(url, reqBody.dump(), headers);
    if (!resp.ok()) {
        outError = "HTTP " + std::to_string(resp.statusCode) +
                   (resp.error.empty() ? "" : (": " + resp.error));
        if (!resp.body.empty()) {
            try {
                const json errJ = json::parse(resp.body);
                const std::string msg = errJ.value("message", errJ.value("reason", ""));
                if (!msg.empty()) {
                    outError += " (" + msg + ")";
                }
            } catch (...) {}
        }
        return false;
    }

    try {
        const json j = json::parse(resp.body);
        outToken.gsToken = j.value("gsToken", "");
        if (outToken.gsToken.empty()) {
            outError = "Offering login response missing gsToken.";
            return false;
        }

        const int64_t durationSec = j.value("durationInSeconds", static_cast<int64_t>(14400));
        outToken.expiresAtEpochSec = nowEpochSec() + durationSec;

        if (j.contains("market") && j["market"].is_string()) {
            outToken.market = j["market"].get<std::string>();
        } else if (j.contains("marketDetails") && j["marketDetails"].is_object()) {
            outToken.market = j["marketDetails"].value("market", "");
        }

        if (j.contains("offeringSettings") && j["offeringSettings"].is_object()) {
            const auto& settings = j["offeringSettings"];
            if (outToken.market.empty() && settings.contains("market") && settings["market"].is_string()) {
                outToken.market = settings["market"].get<std::string>();
            }
            if (settings.contains("regions") && settings["regions"].is_array()) {
                for (const auto& reg : settings["regions"]) {
                    if (!reg.is_object()) {
                        continue;
                    }
                    GssvRegion r;
                    r.name = reg.value("name", "");
                    r.baseUri = stripTrailingSlash(reg.value("baseUri", ""));
                    r.isDefault = reg.value("isDefault", false);
                    if (!r.baseUri.empty()) {
                        outToken.regions.push_back(std::move(r));
                    }
                }
            }
        }

        outToken.baseUri = selectRegionBaseUri(outToken.regions, preferredRegion_, defaultHost);
    } catch (const std::exception& e) {
        outError = std::string("Failed to parse offering login JSON: ") + e.what();
        return false;
    }

    return true;
}

} // namespace xcited
