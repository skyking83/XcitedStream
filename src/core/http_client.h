#pragma once

#include <string>
#include <map>
#include <cstdint>

namespace xcited {

struct HttpResponse {
    int statusCode = 0;
    std::string body;
    std::string error;

    bool ok() const { return error.empty() && statusCode >= 200 && statusCode < 300; }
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
        uint32_t timeoutMs = 15000);

    HttpResponse get(const std::string& url, const std::map<std::string, std::string>& headers = {}, uint32_t timeoutMs = 15000);
    HttpResponse post(const std::string& url, const std::string& body, const std::map<std::string, std::string>& headers = {}, uint32_t timeoutMs = 15000);
    HttpResponse del(const std::string& url, const std::map<std::string, std::string>& headers = {}, uint32_t timeoutMs = 15000);

private:
    void* sessionHandle_ = nullptr;
    std::map<std::string, std::string> defaultHeaders_;
};

} // namespace xcited
