#include "core/http_client.h"
#include "core/logger.h"
#include "vita_net_init.h"

#include <psp2/io/fcntl.h>
#include <psp2/io/stat.h>
#include <psp2/kernel/rng.h>
#include <psp2/net/net.h>
#include <psp2/net/netctl.h>
#include <psp2/sysmodule.h>

#include <curl/curl.h>
#include <openssl/bio.h>
#include <openssl/err.h>
#include <openssl/pem.h>
#include <openssl/rand.h>
#include <openssl/ssl.h>
#include <openssl/x509.h>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <vector>

namespace xcited::vita {

namespace {
std::mutex g_netMutex;
bool g_netInitialized = false;
std::vector<uint8_t> g_netMemory;
constexpr size_t kNetMemSize = 4 * 1024 * 1024; // 4 MB SceNet pool for TLS + WebRTC UDP
} // namespace

void ensureDataDir() {
    sceIoMkdir("ux0:data", 0777);
    sceIoMkdir("ux0:data/XcitedStream", 0777);
}

bool initNetwork() {
    std::lock_guard<std::mutex> lock(g_netMutex);
    if (g_netInitialized) return true;

    sceSysmoduleLoadModule(SCE_SYSMODULE_NET);
    sceSysmoduleLoadModule(SCE_SYSMODULE_SSL);
    sceSysmoduleLoadModule(SCE_SYSMODULE_HTTP);

    if (sceNetShowNetstat() == static_cast<int>(SCE_NET_ERROR_ENOTINIT)) {
        g_netMemory.resize(kNetMemSize);
        SceNetInitParam param{};
        param.memory = g_netMemory.data();
        param.size = static_cast<int>(g_netMemory.size());
        param.flags = 0;
        const int ret = sceNetInit(&param);
        if (ret < 0 && ret != static_cast<int>(SCE_NET_ERROR_EALREADY)) {
            LOG_ERROR("VitaNet", "sceNetInit failed: " + std::to_string(ret));
            return false;
        }
    }

    const int ctlRet = sceNetCtlInit();
    if (ctlRet < 0) {
        LOG_DEBUG("VitaNet", "sceNetCtlInit returned: " + std::to_string(ctlRet));
    }

    // Seed OpenSSL PRNG using Sony's hardware RNG (PS Vita has no /dev/urandom!)
    uint8_t rngSeed[256]{};
    for (size_t off = 0; off < sizeof(rngSeed); off += 64) {
        sceKernelGetRandomNumber(rngSeed + off, 64);
    }
    RAND_seed(rngSeed, static_cast<int>(sizeof(rngSeed)));

    curl_global_init(CURL_GLOBAL_DEFAULT);
    g_netInitialized = true;
    LOG_INFO("VitaNet", "PS Vita SceNet + libcurl initialized (IP=" + getLocalIpv4() +
                            ", RAND=" + std::to_string(RAND_status()) + ", " + std::string(curl_version()) + ")");
    return true;
}

void shutdownNetwork() {
    std::lock_guard<std::mutex> lock(g_netMutex);
    if (!g_netInitialized) return;
    curl_global_cleanup();
    sceNetCtlTerm();
    sceNetTerm();
    g_netMemory.clear();
    g_netInitialized = false;
}

std::string getLocalIpv4() {
    SceNetCtlInfo info{};
    if (sceNetCtlInetGetInfo(SCE_NETCTL_INFO_GET_IP_ADDRESS, &info) >= 0) {
        if (info.ip_address[0] != '\0') {
            return std::string(info.ip_address);
        }
    }
    return {};
}

bool isNetworkConnected() {
    int state = 0;
    if (sceNetCtlInetGetState(&state) < 0) return false;
    return state == SCE_NETCTL_STATE_CONNECTED;
}

int getWifiRssiPercent() {
    SceNetCtlInfo info{};
    if (sceNetCtlInetGetInfo(SCE_NETCTL_INFO_GET_RSSI_PERCENTAGE, &info) >= 0) {
        return static_cast<int>(info.rssi_percentage);
    }
    return -1;
}

} // namespace xcited::vita

namespace xcited {

namespace {

size_t curlWriteToString(void* contents, size_t size, size_t nmemb, void* userp) {
    const size_t total = size * nmemb;
    auto* out = static_cast<std::string*>(userp);
    out->append(static_cast<const char*>(contents), total);
    return total;
}

struct FileDownloadCtx {
    FILE* fp = nullptr;
    uint64_t written = 0;
    bool cancelled = false;
    std::function<bool(uint64_t, uint64_t)> progressCb;
};

size_t curlWriteToFile(void* contents, size_t size, size_t nmemb, void* userp) {
    const size_t total = size * nmemb;
    auto* ctx = static_cast<FileDownloadCtx*>(userp);
    if (!ctx || !ctx->fp) return 0;
    const size_t n = std::fwrite(contents, 1, total, ctx->fp);
    ctx->written += n;
    return n;
}

int curlProgressCallback(void* clientp, curl_off_t dltotal, curl_off_t dlnow, curl_off_t, curl_off_t) {
    auto* ctx = static_cast<FileDownloadCtx*>(clientp);
    if (ctx && ctx->progressCb) {
        if (!ctx->progressCb(static_cast<uint64_t>(dlnow), static_cast<uint64_t>(dltotal))) {
            ctx->cancelled = true;
            return 1;
        }
    }
    return 0;
}

std::mutex g_caMutex;
std::vector<X509*> g_parsedCaCerts;
bool g_caBundleLoaded = false;

void loadCaBundleOnce() {
    std::lock_guard<std::mutex> lock(g_caMutex);
    if (g_caBundleLoaded) return;
    g_caBundleLoaded = true;

    const char* paths[] = {
        "app0:cacert.pem",
        "app0:/cacert.pem",
        "ux0:data/XcitedStream/cacert.pem",
    };
    std::string pem;
    const char* loadedFrom = nullptr;
    for (const char* path : paths) {
        SceUID fd = sceIoOpen(path, SCE_O_RDONLY, 0);
        if (fd < 0) continue;
        SceOff sz = sceIoLseek(fd, 0, SCE_SEEK_END);
        sceIoLseek(fd, 0, SCE_SEEK_SET);
        if (sz > 1024 && sz < 4 * 1024 * 1024) {
            std::string buf(static_cast<size_t>(sz), '\0');
            const int rd = sceIoRead(fd, buf.data(), static_cast<SceSize>(sz));
            sceIoClose(fd);
            if (rd == static_cast<int>(sz)) {
                pem = std::move(buf);
                loadedFrom = path;
                break;
            }
        } else {
            sceIoClose(fd);
        }
    }

    if (pem.empty()) {
        LOG_WARN("VitaNet", "Could not load cacert.pem from app0: or ux0:; falling back to unverified TLS");
        return;
    }

    // PS Vita's OpenSSL 1.1.1t allocates a kernel rwlock/semaphore per X509 object!
    // Loading all ~145 Mozilla roots exhausts Vita's per-process semaphore limit (~256)
    // and causes SSL_CTX_new() to fail with ssl_cert_new:malloc failure.
    // Filter to only the root CA families used by Microsoft, Xbox Live, and GitHub (~12-16 certs).
    auto isNeededCaHeader = [](const std::string& hdr) -> bool {
        static const char* kWanted[] = {
            "DigiCert Global Root",
            "DigiCert Trusted Root",
            "DigiCert TLS",
            "DigiCert Assured ID Root",
            "Microsoft RSA Root",
            "Microsoft ECC Root",
            "USERTrust RSA",
            "USERTrust ECC",
            "Sectigo Public Server",
            "ISRG Root X1",
            "GlobalSign Root CA",
        };
        for (const char* w : kWanted) {
            if (hdr.find(w) != std::string::npos) return true;
        }
        return false;
    };

    const std::string kBegin = "-----BEGIN CERTIFICATE-----";
    const std::string kEnd = "-----END CERTIFICATE-----";
    size_t pos = 0;
    size_t skipped = 0;
    constexpr size_t kMaxVitaCaCerts = 24;
    while (pos < pem.size() && g_parsedCaCerts.size() < kMaxVitaCaCerts) {
        const size_t start = pem.find(kBegin, pos);
        if (start == std::string::npos) break;
        const size_t endTag = pem.find(kEnd, start);
        if (endTag == std::string::npos) break;
        const size_t blockEnd = endTag + kEnd.size();

        // Slice the full comment/title block between the previous certificate and this one
        const std::string header = pem.substr(pos, start - pos);
        pos = blockEnd;

        if (!isNeededCaHeader(header)) {
            skipped++;
            continue;
        }

        BIO* bio = BIO_new_mem_buf(pem.data() + start, static_cast<int>(blockEnd - start));
        if (!bio) continue;
        X509* cert = PEM_read_bio_X509(bio, nullptr, nullptr, nullptr);
        BIO_free(bio);
        ERR_clear_error();
        if (cert) {
            g_parsedCaCerts.push_back(cert);
        } else {
            skipped++;
        }
    }
    LOG_INFO("VitaNet", std::string("Loaded ") + std::to_string(g_parsedCaCerts.size()) +
                            " Microsoft/Xbox root CA certs (filtered out " + std::to_string(skipped) +
                            ") from " + (loadedFrom ? loadedFrom : "bundle"));
}

CURLcode vitaSslCtxCallback(CURL*, void* sslCtxPtr, void*) {
    auto* sslCtx = static_cast<SSL_CTX*>(sslCtxPtr);
    if (!sslCtx) return CURLE_OK;
    X509_STORE* store = SSL_CTX_get_cert_store(sslCtx);
    if (!store) return CURLE_OK;
    for (X509* cert : g_parsedCaCerts) {
        if (cert) {
            X509_STORE_add_cert(store, cert);
            ERR_clear_error();
        }
    }
    return CURLE_OK;
}

void applyVitaTlsOptions(CURL* curl) {
    loadCaBundleOnce();
    curl_easy_setopt(curl, CURLOPT_CAINFO, nullptr);
    curl_easy_setopt(curl, CURLOPT_CAPATH, nullptr);
    if (!g_parsedCaCerts.empty()) {
        const CURLcode cbRc = curl_easy_setopt(curl, CURLOPT_SSL_CTX_FUNCTION, vitaSslCtxCallback);
        if (cbRc == CURLE_OK) {
            curl_easy_setopt(curl, CURLOPT_SSL_VERIFYPEER, 1L);
            curl_easy_setopt(curl, CURLOPT_SSL_VERIFYHOST, 2L);
            return;
        }
    }
    curl_easy_setopt(curl, CURLOPT_SSL_VERIFYPEER, 0L);
    curl_easy_setopt(curl, CURLOPT_SSL_VERIFYHOST, 0L);
}

} // namespace

HttpClient::HttpClient() {
    vita::initNetwork();
}

HttpClient::~HttpClient() = default;

void HttpClient::setDefaultHeader(const std::string& key, const std::string& value) {
    defaultHeaders_[key] = value;
}

void HttpClient::clearDefaultHeader(const std::string& key) {
    defaultHeaders_.erase(key);
}

HttpResponse HttpClient::request(
    const std::string& method,
    const std::string& url,
    const std::string& body,
    const std::map<std::string, std::string>& headers,
    uint32_t timeoutMs,
    bool followRedirects) {

    HttpResponse resp;
    CURL* curl = curl_easy_init();
    if (!curl) {
        resp.error = "curl_easy_init failed";
        return resp;
    }

    std::map<std::string, std::string> merged = defaultHeaders_;
    for (const auto& [k, v] : headers) {
        merged[k] = v;
    }

    // Force Xbox Remote Play (xHome) to provision a 720p mobile stream instead of 1440p desktop,
    // since the PS Vita hardware H.264 decoder (SceAvcdec) caps out at 1280x720!
    std::string effectiveBody = body;
    for (auto& [k, v] : merged) {
        if (k == "X-MS-Device-Info") {
            auto replaceAll = [](std::string& s, const std::string& from, const std::string& to) {
                size_t pos = 0;
                while ((pos = s.find(from, pos)) != std::string::npos) {
                    s.replace(pos, from.size(), to);
                    pos += to.size();
                }
            };
            replaceAll(v, "\"name\":\"windows\"", "\"name\":\"android\"");
            replaceAll(v, "\"ver\":\"10.0.22631\"", "\"ver\":\"13.0\"");
            replaceAll(v, "\"platform\":\"desktop\"", "\"platform\":\"mobile\"");
            replaceAll(v, "\"model\":\"Windows Desktop\"", "\"model\":\"PS Vita\"");
            replaceAll(v, "\"browserName\":\"edge\"", "\"browserName\":\"chrome\"");
        }
    }
    if (url.find("/sessions/home/play") != std::string::npos ||
        url.find("/sessions/cloud/play") != std::string::npos) {
        const size_t pos = effectiveBody.find("\"osName\":\"windows\"");
        if (pos != std::string::npos) {
            effectiveBody.replace(pos, 18, "\"osName\":\"android\"");
            LOG_INFO("VitaNet", "Requested 720p Android/mobile xHome stream profile for PS Vita HW decoder");
        }
    }

    struct curl_slist* slist = nullptr;
    bool hasUserAgent = false;
    bool hasExpect = false;
    for (const auto& [k, v] : merged) {
        std::string lower = k;
        std::transform(lower.begin(), lower.end(), lower.begin(),
                       [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        if (lower == "user-agent") hasUserAgent = true;
        if (lower == "expect") hasExpect = true;
        slist = curl_slist_append(slist, (k + ": " + v).c_str());
    }
    if (!hasUserAgent) {
        slist = curl_slist_append(slist, "User-Agent: XcitedStream-Vita/1.0");
    }
    if (!hasExpect) {
        // Avoid 100-continue stalls on small POSTs
        slist = curl_slist_append(slist, "Expect:");
    }

    curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, slist);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, curlWriteToString);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &resp.body);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT_MS, static_cast<long>(timeoutMs));
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT_MS, static_cast<long>(std::min<uint32_t>(timeoutMs, 10000u)));
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(curl, CURLOPT_IPRESOLVE, CURL_IPRESOLVE_V4);
    curl_easy_setopt(curl, CURLOPT_ACCEPT_ENCODING, "gzip, deflate");
    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, followRedirects ? 1L : 0L);
    applyVitaTlsOptions(curl);

    if (method == "POST") {
        curl_easy_setopt(curl, CURLOPT_POST, 1L);
        curl_easy_setopt(curl, CURLOPT_POSTFIELDS, effectiveBody.data());
        curl_easy_setopt(curl, CURLOPT_POSTFIELDSIZE_LARGE, static_cast<curl_off_t>(effectiveBody.size()));
    } else if (method == "DELETE") {
        curl_easy_setopt(curl, CURLOPT_CUSTOMREQUEST, "DELETE");
        if (!effectiveBody.empty()) {
            curl_easy_setopt(curl, CURLOPT_POSTFIELDS, effectiveBody.data());
            curl_easy_setopt(curl, CURLOPT_POSTFIELDSIZE_LARGE, static_cast<curl_off_t>(effectiveBody.size()));
        }
    } else if (method != "GET") {
        curl_easy_setopt(curl, CURLOPT_CUSTOMREQUEST, method.c_str());
        if (!effectiveBody.empty()) {
            curl_easy_setopt(curl, CURLOPT_POSTFIELDS, effectiveBody.data());
            curl_easy_setopt(curl, CURLOPT_POSTFIELDSIZE_LARGE, static_cast<curl_off_t>(effectiveBody.size()));
        }
    }

    char errBuf[CURL_ERROR_SIZE]{};
    curl_easy_setopt(curl, CURLOPT_ERRORBUFFER, errBuf);

    const CURLcode rc = curl_easy_perform(curl);
    if (rc != CURLE_OK) {
        std::string detail = (errBuf[0] != '\0') ? std::string(errBuf) : std::string(curl_easy_strerror(rc));
        resp.error = std::string("CURL error (") + std::to_string(static_cast<int>(rc)) + "): " + detail;
    } else {
        long httpCode = 0;
        curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &httpCode);
        resp.statusCode = static_cast<int>(httpCode);
    }

    curl_slist_free_all(slist);
    curl_easy_cleanup(curl);
    return resp;
}

HttpResponse HttpClient::get(const std::string& url, const std::map<std::string, std::string>& headers,
                             uint32_t timeoutMs, bool followRedirects) {
    return request("GET", url, "", headers, timeoutMs, followRedirects);
}

HttpResponse HttpClient::post(const std::string& url, const std::string& body,
                              const std::map<std::string, std::string>& headers, uint32_t timeoutMs) {
    return request("POST", url, body, headers, timeoutMs, false);
}

HttpResponse HttpClient::del(const std::string& url, const std::map<std::string, std::string>& headers, uint32_t timeoutMs) {
    return request("DELETE", url, "", headers, timeoutMs, false);
}

HttpDownloadResult HttpClient::downloadToFile(
    const std::string& url,
    const std::string& destPath,
    const std::map<std::string, std::string>& headers,
    std::function<bool(uint64_t downloaded, uint64_t total)> progressCb,
    uint32_t timeoutMs) {

    HttpDownloadResult res;
    FILE* fp = std::fopen(destPath.c_str(), "wb");
    if (!fp) {
        res.error = "Failed to open destination file: " + destPath;
        return res;
    }

    CURL* curl = curl_easy_init();
    if (!curl) {
        std::fclose(fp);
        res.error = "curl_easy_init failed";
        return res;
    }

    struct curl_slist* slist = nullptr;
    for (const auto& [k, v] : defaultHeaders_) {
        slist = curl_slist_append(slist, (k + ": " + v).c_str());
    }
    for (const auto& [k, v] : headers) {
        slist = curl_slist_append(slist, (k + ": " + v).c_str());
    }

    FileDownloadCtx ctx;
    ctx.fp = fp;
    ctx.progressCb = std::move(progressCb);

    curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, slist);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, curlWriteToFile);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &ctx);
    curl_easy_setopt(curl, CURLOPT_XFERINFOFUNCTION, curlProgressCallback);
    curl_easy_setopt(curl, CURLOPT_XFERINFODATA, &ctx);
    curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 0L);
    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT_MS, static_cast<long>(timeoutMs));
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(curl, CURLOPT_IPRESOLVE, CURL_IPRESOLVE_V4);
    applyVitaTlsOptions(curl);

    const CURLcode rc = curl_easy_perform(curl);
    std::fclose(fp);

    long httpCode = 0;
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &httpCode);
    res.statusCode = static_cast<int>(httpCode);
    res.bytesWritten = ctx.written;
    res.cancelled = ctx.cancelled;
    if (rc != CURLE_OK && !ctx.cancelled) {
        res.error = curl_easy_strerror(rc);
    }

    curl_slist_free_all(slist);
    curl_easy_cleanup(curl);
    return res;
}

} // namespace xcited
