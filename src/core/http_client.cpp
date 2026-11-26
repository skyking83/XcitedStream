#include "core/http_client.h"
#include "core/logger.h"

#ifdef _WIN32
#include <windows.h>
#include <winhttp.h>
#include <vector>
#else
#include <curl/curl.h>
#include <mutex>
#endif

namespace xcited {

#ifdef _WIN32
namespace {
std::wstring utf8ToWide(const std::string& s) {
    if (s.empty()) return {};
    int len = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    std::wstring out(len, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), out.data(), len);
    return out;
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
    uint32_t timeoutMs)
{
    HttpResponse resp;
    if (!sessionHandle_) {
        resp.error = "WinHTTP session not initialized";
        return resp;
    }

    std::wstring wUrl = utf8ToWide(url);
    URL_COMPONENTS uc{};
    uc.dwStructSize = sizeof(uc);
    wchar_t hostBuf[512]{};
    wchar_t pathBuf[4096]{};
    uc.lpszHostName = hostBuf;
    uc.dwHostNameLength = static_cast<DWORD>(std::size(hostBuf));
    uc.lpszUrlPath = pathBuf;
    uc.dwUrlPathLength = static_cast<DWORD>(std::size(pathBuf));

    if (!WinHttpCrackUrl(wUrl.c_str(), static_cast<DWORD>(wUrl.size()), 0, &uc)) {
        resp.error = "Invalid URL: " + url;
        return resp;
    }

    bool isHttps = (uc.nScheme == INTERNET_SCHEME_HTTPS);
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

    std::map<std::string, std::string> merged = defaultHeaders_;
    for (const auto& [k, v] : headers) {
        merged[k] = v;
    }
    for (const auto& [k, v] : merged) {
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
    uint32_t timeoutMs)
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
    curl_easy_setopt(curl, CURLOPT_USERAGENT, "XcitedStream/1.0 (X11; Linux x86_64)");
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT_MS, static_cast<long>(timeoutMs));
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT_MS, static_cast<long>(timeoutMs));
    curl_easy_setopt(curl, CURLOPT_SSLVERSION, CURL_SSLVERSION_TLSv1_2);
    curl_easy_setopt(curl, CURLOPT_SSL_VERIFYPEER, 1L);
    curl_easy_setopt(curl, CURLOPT_SSL_VERIFYHOST, 2L);
    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 0L);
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
#endif

void HttpClient::setDefaultHeader(const std::string& key, const std::string& value) {
    defaultHeaders_[key] = value;
}

void HttpClient::clearDefaultHeader(const std::string& key) {
    defaultHeaders_.erase(key);
}

HttpResponse HttpClient::get(const std::string& url, const std::map<std::string, std::string>& headers, uint32_t timeoutMs) {
    return request("GET", url, "", headers, timeoutMs);
}

HttpResponse HttpClient::post(const std::string& url, const std::string& body, const std::map<std::string, std::string>& headers, uint32_t timeoutMs) {
    return request("POST", url, body, headers, timeoutMs);
}

HttpResponse HttpClient::del(const std::string& url, const std::map<std::string, std::string>& headers, uint32_t timeoutMs) {
    return request("DELETE", url, "", headers, timeoutMs);
}

} // namespace xcited
