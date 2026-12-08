#include "core/http_client.h"
#include "core/logger.h"

#include <algorithm>
#include <cctype>
#include <filesystem>
#include <fstream>
#include <vector>

#ifdef _WIN32
#include <windows.h>
#include <winhttp.h>
#elif defined(__ANDROID__)
#include "platform/android/android_bridge.h"
#else
#include <curl/curl.h>
#include <mutex>
#endif

namespace xcited {

#ifdef _WIN32
namespace {

bool iequals(const std::string& a, const std::string& b) {
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); ++i) {
        if (std::tolower(static_cast<unsigned char>(a[i])) !=
            std::tolower(static_cast<unsigned char>(b[i]))) {
            return false;
        }
    }
    return true;
}

std::string extractUrlHost(const std::string& url) {
    const size_t schemeEnd = url.find("://");
    const size_t hostStart = (schemeEnd == std::string::npos) ? 0 : (schemeEnd + 3);
    const size_t hostEnd = url.find_first_of(":/?#", hostStart);
    std::string host = (hostEnd == std::string::npos)
                           ? url.substr(hostStart)
                           : url.substr(hostStart, hostEnd - hostStart);
    std::transform(host.begin(), host.end(), host.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return host;
}

bool isRedirectStatus(int code) {
    return code == 301 || code == 302 || code == 303 || code == 307 || code == 308;
}

std::wstring utf8ToWide(const std::string& s) {
    if (s.empty()) return {};
    int len = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    std::wstring out(len, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), out.data(), len);
    return out;
}

std::string wideToUtf8(const std::wstring& w) {
    if (w.empty()) return {};
    int len = WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
    std::string out(len, '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), out.data(), len, nullptr, nullptr);
    return out;
}

std::string queryWinHttpLocation(HINTERNET hRequest) {
    DWORD size = 0;
    WinHttpQueryHeaders(hRequest, WINHTTP_QUERY_LOCATION, WINHTTP_HEADER_NAME_BY_INDEX,
                        nullptr, &size, WINHTTP_NO_HEADER_INDEX);
    if (GetLastError() != ERROR_INSUFFICIENT_BUFFER || size == 0) {
        return {};
    }
    std::wstring wLoc(size / sizeof(wchar_t), L'\0');
    if (!WinHttpQueryHeaders(hRequest, WINHTTP_QUERY_LOCATION, WINHTTP_HEADER_NAME_BY_INDEX,
                             wLoc.data(), &size, WINHTTP_NO_HEADER_INDEX)) {
        return {};
    }
    while (!wLoc.empty() && wLoc.back() == L'\0') {
        wLoc.pop_back();
    }
    return wideToUtf8(wLoc);
}

uint64_t queryWinHttpContentLength(HINTERNET hRequest) {
    wchar_t buf[64]{};
    DWORD size = sizeof(buf);
    if (WinHttpQueryHeaders(hRequest, WINHTTP_QUERY_CONTENT_LENGTH, WINHTTP_HEADER_NAME_BY_INDEX,
                            buf, &size, WINHTTP_NO_HEADER_INDEX)) {
        try {
            return std::stoull(wideToUtf8(buf));
        } catch (...) {
        }
    }
    return 0;
}

std::map<std::string, std::string> stripCrossHostAuthHeaders(const std::map<std::string, std::string>& hdrs) {
    std::map<std::string, std::string> cleaned;
    for (const auto& [k, v] : hdrs) {
        if (iequals(k, "Authorization") || iequals(k, "Accept") || iequals(k, "X-GitHub-Api-Version")) {
            continue;
        }
        cleaned[k] = v;
    }
    return cleaned;
}

} // namespace

HttpClient::HttpClient() {
    sessionHandle_ = WinHttpOpen(
        L"XcitedStream/1.0 (Windows NT 10.0; Win64; x64)",
        WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY,
        WINHTTP_NO_PROXY_NAME,
        WINHTTP_NO_PROXY_BYPASS,
        0);
    if (sessionHandle_) {
        DWORD protocols = WINHTTP_FLAG_SECURE_PROTOCOL_TLS1_2 | WINHTTP_FLAG_SECURE_PROTOCOL_TLS1_3;
        WinHttpSetOption(sessionHandle_, WINHTTP_OPTION_SECURE_PROTOCOLS, &protocols, sizeof(protocols));
    }
}

HttpClient::~HttpClient() {
    if (sessionHandle_) {
        WinHttpCloseHandle(static_cast<HINTERNET>(sessionHandle_));
        sessionHandle_ = nullptr;
    }
}

HttpResponse HttpClient::request(
    const std::string& method,
    const std::string& url,
    const std::string& body,
    const std::map<std::string, std::string>& headers,
    uint32_t timeoutMs,
    bool followRedirects)
{
    HttpResponse resp;
    if (!sessionHandle_) {
        resp.error = "WinHTTP session not initialized";
        return resp;
    }

    std::string currentUrl = url;
    std::map<std::string, std::string> currentHeaders = defaultHeaders_;
    for (const auto& [k, v] : headers) {
        currentHeaders[k] = v;
    }

    const int maxHops = followRedirects ? 6 : 1;
    for (int hop = 0; hop < maxHops; ++hop) {
        resp = HttpResponse{};
        std::wstring wUrl = utf8ToWide(currentUrl);
        URL_COMPONENTS uc{};
        uc.dwStructSize = sizeof(uc);
        wchar_t hostBuf[512]{};
        wchar_t pathBuf[8192]{};
        uc.lpszHostName = hostBuf;
        uc.dwHostNameLength = static_cast<DWORD>(std::size(hostBuf));
        uc.lpszUrlPath = pathBuf;
        uc.dwUrlPathLength = static_cast<DWORD>(std::size(pathBuf));

        if (!WinHttpCrackUrl(wUrl.c_str(), static_cast<DWORD>(wUrl.size()), 0, &uc)) {
            resp.error = "Invalid URL: " + currentUrl;
            return resp;
        }

        const bool isHttps = (uc.nScheme == INTERNET_SCHEME_HTTPS);
        HINTERNET hConnect = WinHttpConnect(static_cast<HINTERNET>(sessionHandle_), hostBuf, uc.nPort, 0);
        if (!hConnect) {
            resp.error = "WinHttpConnect failed (" + std::to_string(GetLastError()) + ")";
            return resp;
        }

        std::wstring wMethod = utf8ToWide(method);
        DWORD flags = isHttps ? WINHTTP_FLAG_SECURE : 0;
        HINTERNET hRequest = WinHttpOpenRequest(
            hConnect,
            wMethod.c_str(),
            pathBuf[0] ? pathBuf : L"/",
            nullptr,
            WINHTTP_NO_REFERER,
            WINHTTP_DEFAULT_ACCEPT_TYPES,
            flags);

        if (!hRequest) {
            resp.error = "WinHttpOpenRequest failed (" + std::to_string(GetLastError()) + ")";
            WinHttpCloseHandle(hConnect);
            return resp;
        }

        WinHttpSetTimeouts(hRequest, static_cast<int>(timeoutMs), static_cast<int>(timeoutMs),
                           static_cast<int>(timeoutMs), static_cast<int>(timeoutMs));

        if (followRedirects) {
            // Handle redirects manually so Authorization headers are stripped on cross-host hops
            DWORD disableRedir = WINHTTP_DISABLE_REDIRECTS;
            WinHttpSetOption(hRequest, WINHTTP_OPTION_DISABLE_FEATURE, &disableRedir, sizeof(disableRedir));
        }

        for (const auto& [k, v] : currentHeaders) {
            std::wstring hdr = utf8ToWide(k + ": " + v);
            WinHttpAddRequestHeaders(hRequest, hdr.c_str(), static_cast<DWORD>(hdr.size()),
                                     WINHTTP_ADDREQ_FLAG_ADD | WINHTTP_ADDREQ_FLAG_REPLACE);
        }

        BOOL sent = WinHttpSendRequest(
            hRequest,
            WINHTTP_NO_ADDITIONAL_HEADERS,
            0,
            body.empty() ? WINHTTP_NO_REQUEST_DATA : const_cast<char*>(body.data()),
            static_cast<DWORD>(body.size()),
            static_cast<DWORD>(body.size()),
            0);

        if (!sent) {
            resp.error = "WinHttpSendRequest failed (" + std::to_string(GetLastError()) + ")";
            WinHttpCloseHandle(hRequest);
            WinHttpCloseHandle(hConnect);
            return resp;
        }

        if (!WinHttpReceiveResponse(hRequest, nullptr)) {
            resp.error = "WinHttpReceiveResponse failed (" + std::to_string(GetLastError()) + ")";
            WinHttpCloseHandle(hRequest);
            WinHttpCloseHandle(hConnect);
            return resp;
        }

        DWORD statusCode = 0;
        DWORD statusSize = sizeof(statusCode);
        WinHttpQueryHeaders(hRequest, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                            WINHTTP_HEADER_NAME_BY_INDEX, &statusCode, &statusSize, WINHTTP_NO_HEADER_INDEX);
        resp.statusCode = static_cast<int>(statusCode);

        if (followRedirects && isRedirectStatus(resp.statusCode)) {
            std::string location = queryWinHttpLocation(hRequest);
            WinHttpCloseHandle(hRequest);
            WinHttpCloseHandle(hConnect);
            if (location.empty()) {
                resp.error = "Redirect missing Location header";
                return resp;
            }
            const std::string prevHost = extractUrlHost(currentUrl);
            const std::string nextHost = extractUrlHost(location);
            if (!nextHost.empty() && nextHost != prevHost) {
                currentHeaders = stripCrossHostAuthHeaders(currentHeaders);
            }
            currentUrl = location;
            continue;
        }

        for (;;) {
            DWORD avail = 0;
            if (!WinHttpQueryDataAvailable(hRequest, &avail) || avail == 0) {
                break;
            }
            std::vector<char> chunk(avail);
            DWORD readBytes = 0;
            if (!WinHttpReadData(hRequest, chunk.data(), avail, &readBytes) || readBytes == 0) {
                break;
            }
            resp.body.append(chunk.data(), readBytes);
        }

        WinHttpCloseHandle(hRequest);
        WinHttpCloseHandle(hConnect);
        return resp;
    }

    resp.error = "Too many HTTP redirects";
    return resp;
}

HttpDownloadResult HttpClient::downloadToFile(
    const std::string& url,
    const std::string& destPath,
    const std::map<std::string, std::string>& headers,
    std::function<bool(uint64_t downloaded, uint64_t total)> progressCb,
    uint32_t timeoutMs)
{
    HttpDownloadResult res;
    if (!sessionHandle_) {
        res.error = "WinHTTP session not initialized";
        return res;
    }

    std::error_code ec;
    std::filesystem::path dst(destPath);
    if (dst.has_parent_path()) {
        std::filesystem::create_directories(dst.parent_path(), ec);
    }

    std::string currentUrl = url;
    std::map<std::string, std::string> currentHeaders = defaultHeaders_;
    for (const auto& [k, v] : headers) {
        currentHeaders[k] = v;
    }

    for (int hop = 0; hop < 6; ++hop) {
        std::wstring wUrl = utf8ToWide(currentUrl);
        URL_COMPONENTS uc{};
        uc.dwStructSize = sizeof(uc);
        wchar_t hostBuf[512]{};
        wchar_t pathBuf[8192]{};
        uc.lpszHostName = hostBuf;
        uc.dwHostNameLength = static_cast<DWORD>(std::size(hostBuf));
        uc.lpszUrlPath = pathBuf;
        uc.dwUrlPathLength = static_cast<DWORD>(std::size(pathBuf));

        if (!WinHttpCrackUrl(wUrl.c_str(), static_cast<DWORD>(wUrl.size()), 0, &uc)) {
            res.error = "Invalid download URL";
            return res;
        }

        const bool isHttps = (uc.nScheme == INTERNET_SCHEME_HTTPS);
        HINTERNET hConnect = WinHttpConnect(static_cast<HINTERNET>(sessionHandle_), hostBuf, uc.nPort, 0);
        if (!hConnect) {
            res.error = "WinHttpConnect failed (" + std::to_string(GetLastError()) + ")";
            return res;
        }

        HINTERNET hRequest = WinHttpOpenRequest(
            hConnect,
            L"GET",
            pathBuf[0] ? pathBuf : L"/",
            nullptr,
            WINHTTP_NO_REFERER,
            WINHTTP_DEFAULT_ACCEPT_TYPES,
            isHttps ? WINHTTP_FLAG_SECURE : 0);

        if (!hRequest) {
            res.error = "WinHttpOpenRequest failed (" + std::to_string(GetLastError()) + ")";
            WinHttpCloseHandle(hConnect);
            return res;
        }

        WinHttpSetTimeouts(hRequest, 15000, 15000, static_cast<int>(timeoutMs), static_cast<int>(timeoutMs));
        DWORD disableRedir = WINHTTP_DISABLE_REDIRECTS;
        WinHttpSetOption(hRequest, WINHTTP_OPTION_DISABLE_FEATURE, &disableRedir, sizeof(disableRedir));

        for (const auto& [k, v] : currentHeaders) {
            std::wstring hdr = utf8ToWide(k + ": " + v);
            WinHttpAddRequestHeaders(hRequest, hdr.c_str(), static_cast<DWORD>(hdr.size()),
                                     WINHTTP_ADDREQ_FLAG_ADD | WINHTTP_ADDREQ_FLAG_REPLACE);
        }

        if (!WinHttpSendRequest(hRequest, WINHTTP_NO_ADDITIONAL_HEADERS, 0, WINHTTP_NO_REQUEST_DATA, 0, 0, 0) ||
            !WinHttpReceiveResponse(hRequest, nullptr)) {
            res.error = "Download request failed (" + std::to_string(GetLastError()) + ")";
            WinHttpCloseHandle(hRequest);
            WinHttpCloseHandle(hConnect);
            return res;
        }

        DWORD statusCode = 0;
        DWORD statusSize = sizeof(statusCode);
        WinHttpQueryHeaders(hRequest, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                            WINHTTP_HEADER_NAME_BY_INDEX, &statusCode, &statusSize, WINHTTP_NO_HEADER_INDEX);
        res.statusCode = static_cast<int>(statusCode);

        if (isRedirectStatus(res.statusCode)) {
            std::string location = queryWinHttpLocation(hRequest);
            WinHttpCloseHandle(hRequest);
            WinHttpCloseHandle(hConnect);
            if (location.empty()) {
                res.error = "Redirect missing Location header";
                return res;
            }
            const std::string prevHost = extractUrlHost(currentUrl);
            const std::string nextHost = extractUrlHost(location);
            if (!nextHost.empty() && nextHost != prevHost) {
                currentHeaders = stripCrossHostAuthHeaders(currentHeaders);
            }
            currentUrl = location;
            continue;
        }

        if (res.statusCode < 200 || res.statusCode >= 300) {
            res.error = "HTTP status " + std::to_string(res.statusCode);
            WinHttpCloseHandle(hRequest);
            WinHttpCloseHandle(hConnect);
            return res;
        }

        const uint64_t totalBytes = queryWinHttpContentLength(hRequest);
        std::ofstream out(dst, std::ios::binary | std::ios::trunc);
        if (!out.is_open()) {
            res.error = "Failed to open destination file: " + destPath;
            WinHttpCloseHandle(hRequest);
            WinHttpCloseHandle(hConnect);
            return res;
        }

        std::vector<char> buf(64 * 1024);
        for (;;) {
            DWORD avail = 0;
            if (!WinHttpQueryDataAvailable(hRequest, &avail)) {
                res.error = "WinHttpQueryDataAvailable failed (" + std::to_string(GetLastError()) + ")";
                break;
            }
            if (avail == 0) {
                break;
            }
            const DWORD toRead = std::min<DWORD>(avail, static_cast<DWORD>(buf.size()));
            DWORD readBytes = 0;
            if (!WinHttpReadData(hRequest, buf.data(), toRead, &readBytes)) {
                res.error = "WinHttpReadData failed (" + std::to_string(GetLastError()) + ")";
                break;
            }
            if (readBytes == 0) {
                break;
            }
            out.write(buf.data(), static_cast<std::streamsize>(readBytes));
            if (!out.good()) {
                res.error = "Disk write failed while downloading update";
                break;
            }
            res.bytesWritten += readBytes;
            if (progressCb && !progressCb(res.bytesWritten, totalBytes)) {
                res.cancelled = true;
                break;
            }
        }

        out.close();
        WinHttpCloseHandle(hRequest);
        WinHttpCloseHandle(hConnect);

        if (!res.ok()) {
            std::filesystem::remove(dst, ec);
        }
        return res;
    }

    res.error = "Too many HTTP redirects";
    return res;
}

#elif defined(__ANDROID__)

HttpClient::HttpClient() = default;
HttpClient::~HttpClient() = default;

HttpResponse HttpClient::request(
    const std::string& method,
    const std::string& url,
    const std::string& body,
    const std::map<std::string, std::string>& headers,
    uint32_t timeoutMs,
    bool followRedirects) {
    std::map<std::string, std::string> merged = defaultHeaders_;
    for (const auto& [k, v] : headers) {
        merged[k] = v;
    }
    return androidHttpRequest(method, url, body, merged, timeoutMs, followRedirects);
}

HttpDownloadResult HttpClient::downloadToFile(
    const std::string& url,
    const std::string& destPath,
    const std::map<std::string, std::string>& headers,
    std::function<bool(uint64_t downloaded, uint64_t total)> progressCb,
    uint32_t timeoutMs) {
    std::map<std::string, std::string> merged = defaultHeaders_;
    for (const auto& [k, v] : headers) {
        merged[k] = v;
    }
    return androidHttpDownload(url, destPath, merged, std::move(progressCb), timeoutMs);
}

#else

namespace {
std::once_flag gCurlGlobalInitOnce;

void ensureCurlGlobalInit() {
    std::call_once(gCurlGlobalInitOnce, []() {
        curl_global_init(CURL_GLOBAL_DEFAULT);
    });
}

size_t curlWriteCallback(char* ptr, size_t size, size_t nmemb, void* userdata) {
    if (!ptr || !userdata) return 0;
    const size_t total = size * nmemb;
    auto* out = static_cast<std::string*>(userdata);
    out->append(ptr, total);
    return total;
}

struct CurlFileDownloadCtx {
    std::ofstream* out = nullptr;
    uint64_t bytesWritten = 0;
    bool writeFailed = false;
    bool cancelled = false;
    std::function<bool(uint64_t, uint64_t)> progressCb;
};

size_t curlWriteFileCallback(char* ptr, size_t size, size_t nmemb, void* userdata) {
    if (!ptr || !userdata) return 0;
    auto* ctx = static_cast<CurlFileDownloadCtx*>(userdata);
    const size_t total = size * nmemb;
    ctx->out->write(ptr, static_cast<std::streamsize>(total));
    if (!ctx->out->good()) {
        ctx->writeFailed = true;
        return 0;
    }
    ctx->bytesWritten += total;
    return total;
}

int curlProgressCallback(void* clientp, curl_off_t dltotal, curl_off_t dlnow,
                         curl_off_t /*ultotal*/, curl_off_t /*ulnow*/) {
    auto* ctx = static_cast<CurlFileDownloadCtx*>(clientp);
    if (!ctx || !ctx->progressCb) return 0;
    const uint64_t cur = dlnow > 0 ? static_cast<uint64_t>(dlnow) : ctx->bytesWritten;
    const uint64_t tot = dltotal > 0 ? static_cast<uint64_t>(dltotal) : 0;
    if (!ctx->progressCb(cur, tot)) {
        ctx->cancelled = true;
        return 1; // abort transfer
    }
    return 0;
}
} // namespace

HttpClient::HttpClient() {
    ensureCurlGlobalInit();
    sessionHandle_ = nullptr;
}

HttpClient::~HttpClient() {
    sessionHandle_ = nullptr;
}

HttpResponse HttpClient::request(
    const std::string& method,
    const std::string& url,
    const std::string& body,
    const std::map<std::string, std::string>& headers,
    uint32_t timeoutMs,
    bool followRedirects)
{
    HttpResponse resp;
    ensureCurlGlobalInit();

    // Create an independent easy handle per request for full thread safety
    CURL* curl = curl_easy_init();
    if (!curl) {
        resp.error = "curl_easy_init failed";
        return resp;
    }

    char errBuf[CURL_ERROR_SIZE]{};
    curl_easy_setopt(curl, CURLOPT_ERRORBUFFER, errBuf);
    curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
#ifdef __APPLE__
    curl_easy_setopt(curl, CURLOPT_USERAGENT, "XcitedStream/1.0 (Macintosh; Mac OS X)");
#elif defined(__aarch64__) || defined(__arm64__)
    curl_easy_setopt(curl, CURLOPT_USERAGENT, "XcitedStream/1.0 (X11; Linux aarch64)");
#else
    curl_easy_setopt(curl, CURLOPT_USERAGENT, "XcitedStream/1.0 (X11; Linux x86_64)");
#endif
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT_MS, static_cast<long>(timeoutMs));
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT_MS, static_cast<long>(timeoutMs));
    curl_easy_setopt(curl, CURLOPT_SSLVERSION, CURL_SSLVERSION_TLSv1_2);
    curl_easy_setopt(curl, CURLOPT_SSL_VERIFYPEER, 1L);
    curl_easy_setopt(curl, CURLOPT_SSL_VERIFYHOST, 2L);
#if !defined(_WIN32) && !defined(__APPLE__)
    static const std::string sCaBundlePath = []() -> std::string {
        if (const char* envCa = std::getenv("SSL_CERT_FILE"); envCa && *envCa) {
            std::error_code ec;
            if (std::filesystem::exists(envCa, ec)) return envCa;
        }
        static constexpr const char* kCaCandidates[] = {
            "/etc/ssl/certs/ca-certificates.crt",                  // Debian, Ubuntu, Arch, SteamOS, Flatpak
            "/etc/pki/tls/certs/ca-bundle.crt",                    // Fedora, Bazzite, Nobara, RHEL
            "/etc/pki/ca-trust/extracted/pem/tls-ca-bundle.pem",   // Fedora/Bazzite canonical
            "/etc/ssl/ca-bundle.pem",                              // openSUSE, SLES
            "/etc/ssl/cert.pem",                                   // Alpine, FreeBSD, fallback
        };
        for (const char* p : kCaCandidates) {
            std::error_code ec;
            if (std::filesystem::exists(p, ec)) return p;
        }
        return {};
    }();
    if (!sCaBundlePath.empty()) {
        curl_easy_setopt(curl, CURLOPT_CAINFO, sCaBundlePath.c_str());
    }
#endif
    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, followRedirects ? 1L : 0L);
    curl_easy_setopt(curl, CURLOPT_MAXREDIRS, 6L);
    curl_easy_setopt(curl, CURLOPT_UNRESTRICTED_AUTH, 0L);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, curlWriteCallback);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &resp.body);

    if (method == "HEAD") {
        curl_easy_setopt(curl, CURLOPT_NOBODY, 1L);
    } else if (method == "GET" && body.empty()) {
        curl_easy_setopt(curl, CURLOPT_HTTPGET, 1L);
    } else if (method == "POST") {
        curl_easy_setopt(curl, CURLOPT_POST, 1L);
        curl_easy_setopt(curl, CURLOPT_POSTFIELDS, body.empty() ? "" : body.data());
        curl_easy_setopt(curl, CURLOPT_POSTFIELDSIZE_LARGE, static_cast<curl_off_t>(body.size()));
    } else {
        curl_easy_setopt(curl, CURLOPT_CUSTOMREQUEST, method.c_str());
        if (!body.empty()) {
            curl_easy_setopt(curl, CURLOPT_POSTFIELDS, body.data());
            curl_easy_setopt(curl, CURLOPT_POSTFIELDSIZE_LARGE, static_cast<curl_off_t>(body.size()));
        }
    }

    std::map<std::string, std::string> merged = defaultHeaders_;
    for (const auto& [k, v] : headers) {
        merged[k] = v;
    }

    struct curl_slist* headerList = nullptr;
    // Disable Expect: 100-continue stalls on POST payloads
    headerList = curl_slist_append(headerList, "Expect:");
    for (const auto& [k, v] : merged) {
        std::string line = v.empty() ? (k + ";") : (k + ": " + v);
        headerList = curl_slist_append(headerList, line.c_str());
    }
    if (headerList) {
        curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headerList);
    }

    const CURLcode rc = curl_easy_perform(curl);
    if (rc != CURLE_OK) {
        resp.error = errBuf[0] ? std::string(errBuf) : std::string(curl_easy_strerror(rc));
    } else {
        long httpCode = 0;
        curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &httpCode);
        resp.statusCode = static_cast<int>(httpCode);
    }

    if (headerList) {
        curl_slist_free_all(headerList);
    }
    curl_easy_cleanup(curl);
    return resp;
}

HttpDownloadResult HttpClient::downloadToFile(
    const std::string& url,
    const std::string& destPath,
    const std::map<std::string, std::string>& headers,
    std::function<bool(uint64_t downloaded, uint64_t total)> progressCb,
    uint32_t timeoutMs)
{
    HttpDownloadResult res;
    ensureCurlGlobalInit();

    std::error_code ec;
    std::filesystem::path dst(destPath);
    if (dst.has_parent_path()) {
        std::filesystem::create_directories(dst.parent_path(), ec);
    }

    std::ofstream out(dst, std::ios::binary | std::ios::trunc);
    if (!out.is_open()) {
        res.error = "Failed to open destination file: " + destPath;
        return res;
    }

    CURL* curl = curl_easy_init();
    if (!curl) {
        out.close();
        std::filesystem::remove(dst, ec);
        res.error = "curl_easy_init failed";
        return res;
    }

    CurlFileDownloadCtx ctx;
    ctx.out = &out;
    ctx.progressCb = std::move(progressCb);

    char errBuf[CURL_ERROR_SIZE]{};
    curl_easy_setopt(curl, CURLOPT_ERRORBUFFER, errBuf);
    curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
#ifdef __APPLE__
    curl_easy_setopt(curl, CURLOPT_USERAGENT, "XcitedStream/1.0 (Macintosh; Mac OS X)");
#elif defined(__aarch64__) || defined(__arm64__)
    curl_easy_setopt(curl, CURLOPT_USERAGENT, "XcitedStream/1.0 (X11; Linux aarch64)");
#else
    curl_easy_setopt(curl, CURLOPT_USERAGENT, "XcitedStream/1.0 (X11; Linux x86_64)");
#endif
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT_MS, 15000L);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT_MS, static_cast<long>(timeoutMs));
    curl_easy_setopt(curl, CURLOPT_SSLVERSION, CURL_SSLVERSION_TLSv1_2);
    curl_easy_setopt(curl, CURLOPT_SSL_VERIFYPEER, 1L);
    curl_easy_setopt(curl, CURLOPT_SSL_VERIFYHOST, 2L);
#if !defined(_WIN32) && !defined(__APPLE__)
    static const std::string sDlCaBundlePath = []() -> std::string {
        if (const char* envCa = std::getenv("SSL_CERT_FILE"); envCa && *envCa) {
            std::error_code ec;
            if (std::filesystem::exists(envCa, ec)) return envCa;
        }
        static constexpr const char* kCaCandidates[] = {
            "/etc/ssl/certs/ca-certificates.crt",
            "/etc/pki/tls/certs/ca-bundle.crt",
            "/etc/pki/ca-trust/extracted/pem/tls-ca-bundle.pem",
            "/etc/ssl/ca-bundle.pem",
            "/etc/ssl/cert.pem",
        };
        for (const char* p : kCaCandidates) {
            std::error_code ec;
            if (std::filesystem::exists(p, ec)) return p;
        }
        return {};
    }();
    if (!sDlCaBundlePath.empty()) {
        curl_easy_setopt(curl, CURLOPT_CAINFO, sDlCaBundlePath.c_str());
    }
#endif
    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(curl, CURLOPT_MAXREDIRS, 6L);
    curl_easy_setopt(curl, CURLOPT_UNRESTRICTED_AUTH, 0L);
    curl_easy_setopt(curl, CURLOPT_FAILONERROR, 0L);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, curlWriteFileCallback);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &ctx);
    curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 0L);
    curl_easy_setopt(curl, CURLOPT_XFERINFOFUNCTION, curlProgressCallback);
    curl_easy_setopt(curl, CURLOPT_XFERINFODATA, &ctx);

    std::map<std::string, std::string> merged = defaultHeaders_;
    for (const auto& [k, v] : headers) {
        merged[k] = v;
    }

    struct curl_slist* headerList = nullptr;
    for (const auto& [k, v] : merged) {
        std::string line = v.empty() ? (k + ";") : (k + ": " + v);
        headerList = curl_slist_append(headerList, line.c_str());
    }
    if (headerList) {
        curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headerList);
    }

    const CURLcode rc = curl_easy_perform(curl);
    long httpCode = 0;
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &httpCode);
    res.statusCode = static_cast<int>(httpCode);
    res.bytesWritten = ctx.bytesWritten;
    res.cancelled = ctx.cancelled;

    if (headerList) {
        curl_slist_free_all(headerList);
    }
    curl_easy_cleanup(curl);
    out.close();

    if (ctx.cancelled) {
        res.error = "Download cancelled";
    } else if (ctx.writeFailed) {
        res.error = "Disk write failed while downloading update";
    } else if (rc != CURLE_OK) {
        res.error = errBuf[0] ? std::string(errBuf) : std::string(curl_easy_strerror(rc));
    } else if (res.statusCode < 200 || res.statusCode >= 300) {
        res.error = "HTTP status " + std::to_string(res.statusCode);
    }

    if (!res.ok()) {
        std::filesystem::remove(dst, ec);
    }
    return res;
}
#endif

void HttpClient::setDefaultHeader(const std::string& key, const std::string& value) {
    defaultHeaders_[key] = value;
}

void HttpClient::clearDefaultHeader(const std::string& key) {
    defaultHeaders_.erase(key);
}

HttpResponse HttpClient::get(const std::string& url, const std::map<std::string, std::string>& headers,
                             uint32_t timeoutMs, bool followRedirects) {
    return request("GET", url, "", headers, timeoutMs, followRedirects);
}

HttpResponse HttpClient::post(const std::string& url, const std::string& body, const std::map<std::string, std::string>& headers, uint32_t timeoutMs) {
    return request("POST", url, body, headers, timeoutMs, false);
}

HttpResponse HttpClient::del(const std::string& url, const std::map<std::string, std::string>& headers, uint32_t timeoutMs) {
    return request("DELETE", url, "", headers, timeoutMs, false);
}

} // namespace xcited
