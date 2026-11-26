#pragma once

#include <string>
#include <map>
#include <cstdint>
#include <functional>

namespace xcited {

struct HttpResponse {
    int statusCode = 0;
    std::string body;
    std::string error;

    bool ok() const { return error.empty() && statusCode >= 200 && statusCode < 300; }
};

struct HttpDownloadResult {
    int statusCode = 0;
    uint64_t bytesWritten = 0;
    bool cancelled = false;
    std::string error;

    bool ok() const { return !cancelled && error.empty() && statusCode >= 200 && statusCode < 300; }
};

class HttpClient {
public:
    HttpClient();
    ~HttpClient();

    HttpClient(const HttpClient&) = delete;
    HttpClient& operator=(const HttpClient&) = delete;

    void setDefaultHeader(const std::string& key, const std::string& value);
    void clearDefaultHeader(const std::string& key);

    HttpResponse request(
        const std::string& method,
        const std::string& url,
        const std::string& body = "",
        const std::map<std::string, std::string>& headers = {},
        uint32_t timeoutMs = 15000,
        bool followRedirects = false);

    HttpResponse get(const std::string& url, const std::map<std::string, std::string>& headers = {},
                     uint32_t timeoutMs = 15000, bool followRedirects = false);
    HttpResponse post(const std::string& url, const std::string& body, const std::map<std::string, std::string>& headers = {}, uint32_t timeoutMs = 15000);
    HttpResponse del(const std::string& url, const std::map<std::string, std::string>& headers = {}, uint32_t timeoutMs = 15000);

    // Streams an HTTP/HTTPS resource directly to disk, safely following cross-host redirects
    // (dropping Authorization on cross-host hops for GitHub Releases CDN compatibility).
    // Returning false from progressCb cancels the download.
    HttpDownloadResult downloadToFile(
        const std::string& url,
        const std::string& destPath,
        const std::map<std::string, std::string>& headers = {},
        std::function<bool(uint64_t downloaded, uint64_t total)> progressCb = nullptr,
        uint32_t timeoutMs = 120000);

private:
    void* sessionHandle_ = nullptr;
    std::map<std::string, std::string> defaultHeaders_;
};

} // namespace xcited
