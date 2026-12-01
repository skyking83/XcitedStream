#include "vita_telemetry.h"
#include "core/logger.h"

#include <psp2/io/fcntl.h>
#include <psp2/kernel/threadmgr.h>
#include <psp2/net/net.h>

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <sstream>
#include <vector>

#ifndef XCITED_VITA_GIT_SHA
#define XCITED_VITA_GIT_SHA "dev"
#endif

namespace xcited::vita {

namespace {

constexpr size_t kMaxHistorySeconds = 60;

double round2(double v) {
    return std::round(v * 100.0) / 100.0;
}

nlohmann::json sampleToJson(const VitaTelemetrySample& s) {
    return {
        {"buildSha", XCITED_VITA_GIT_SHA},
        {"uptimeSec", round2(s.uptimeSec)},
        {"inStream", s.inStream},
        {"console", s.consoleName},
        {"state", s.sessionState},
        {"wifiRssi", s.wifiRssi},
        {"video", {
            {"width", s.width},
            {"height", s.height},
            {"decodeFps", round2(s.decodeFps)},
            {"renderFps", round2(s.renderFps)},
            {"renderMaxGapMs", round2(s.renderMaxGapMs)},
            {"decLastMs", round2(s.decLastMs)},
            {"decAvgMs", round2(s.decAvgMs)},
            {"decMaxMs", round2(s.decMaxMs)},
            {"frameArrivalMaxGapMs", round2(s.frameArrivalMaxGapMs)},
            {"queueDepth", s.queueDepth},
            {"queueDrops", s.queueDrops},
            {"framesDecoded", s.framesDecoded},
            {"framesPublished", s.framesPublished},
            {"framesAssembled", s.framesAssembled},
            {"framesDropped", s.framesDropped},
            {"gapDrops", s.gapDrops},
            {"awaitingIdrDrops", s.awaitingIdrDrops},
            {"awaitingKeyframe", s.awaitingKeyframe},
        }},
        {"network", {
            {"bitrateMbps", round2(s.bitrateMbps)},
            {"targetKbps", s.targetKbps},
            {"rembMbps", s.rembMbps},
            {"packetsRx", s.packetsRx},
            {"packetsLost", s.packetsLost},
            {"loss1sPct", round2(s.loss1sPct)},
            {"jitterMs", round2(s.jitterMs)},
            {"nacksSent", s.nacksSent},
            {"nacksRecovered", s.nacksRecovered},
            {"idrRequests", s.idrRequests},
            {"maxUdpGapMs", round2(s.maxUdpGapMs)},
            {"maxUdpBurst", s.maxUdpBurst},
            {"iceType", s.iceType},
        }},
        {"audio", {
            {"bufMs", round2(s.audioBufMs)},
            {"underruns", s.audioUnderruns},
            {"packets", s.audioPackets},
        }},
    };
}

std::string readSmallTextFile(const char* path, size_t maxBytes = 8192) {
    SceUID fd = sceIoOpen(path, SCE_O_RDONLY, 0);
    if (fd < 0) return {};
    std::string out(maxBytes, '\0');
    const int n = sceIoRead(fd, out.data(), static_cast<SceSize>(maxBytes));
    sceIoClose(fd);
    if (n <= 0) return {};
    out.resize(static_cast<size_t>(n));
    return out;
}

std::string wrapHttp(const char* contentType, const std::string& body) {
    std::ostringstream oss;
    oss << "HTTP/1.0 200 OK\r\n"
        << "Content-Type: " << contentType << "\r\n"
        << "Access-Control-Allow-Origin: *\r\n"
        << "Cache-Control: no-store\r\n"
        << "Content-Length: " << body.size() << "\r\n"
        << "Connection: close\r\n\r\n"
        << body;
    return oss.str();
}

} // namespace

VitaTelemetryServer::~VitaTelemetryServer() {
    stop();
}

bool VitaTelemetryServer::start(uint16_t port) {
    if (running_.load()) return true;
    port_ = port;

    listenSock_ = sceNetSocket("XcitedTelem", SCE_NET_AF_INET, SCE_NET_SOCK_STREAM, SCE_NET_IPPROTO_TCP);
    if (listenSock_ < 0) {
        LOG_WARN("VitaTelem", "Failed to create telemetry TCP socket: " + std::to_string(listenSock_));
        return false;
    }

    int opt = 1;
    sceNetSetsockopt(listenSock_, SCE_NET_SOL_SOCKET, SCE_NET_SO_REUSEADDR, &opt, sizeof(opt));
    sceNetSetsockopt(listenSock_, SCE_NET_SOL_SOCKET, SCE_NET_SO_NBIO, &opt, sizeof(opt));

    SceNetSockaddrIn sa{};
    sa.sin_len = sizeof(sa);
    sa.sin_family = SCE_NET_AF_INET;
    sa.sin_addr.s_addr = SCE_NET_INADDR_ANY;
    sa.sin_port = sceNetHtons(port_);

    if (sceNetBind(listenSock_, reinterpret_cast<SceNetSockaddr*>(&sa), sizeof(sa)) < 0 ||
        sceNetListen(listenSock_, 4) < 0) {
        LOG_WARN("VitaTelem", "Failed to bind/listen telemetry server on port " + std::to_string(port_));
        sceNetSocketClose(listenSock_);
        listenSock_ = -1;
        return false;
    }

    running_.store(true);
    // Pin to Core 0 at low priority (0x88) so live telemetry NEVER interferes with WebRTC (Core 1) or Decode/Audio (Core 2)
    thread_.start("XcitedTelem", [this]() { serverLoop(); }, 128 * 1024, 0x88, SCE_KERNEL_CPU_MASK_USER_0);
    LOG_INFO("VitaTelem", "Live LAN telemetry server listening on port " + std::to_string(port_) + " (/stats, /history, /log)");
    return true;
}

void VitaTelemetryServer::stop() {
    running_.store(false);
    if (listenSock_ >= 0) {
        sceNetSocketClose(listenSock_);
        listenSock_ = -1;
    }
    thread_.join();
}

void VitaTelemetryServer::recordSample(const VitaTelemetrySample& sample) {
    std::lock_guard<std::mutex> lock(mutex_);
    latest_ = sample;
    history_.push_back(sample);
    if (history_.size() > kMaxHistorySeconds) {
        history_.pop_front();
    }
}

std::string VitaTelemetryServer::buildHttpResponse(const std::string& path) const {
    if (path == "/stats" || path.rfind("/stats?", 0) == 0) {
        VitaTelemetrySample snap;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            snap = latest_;
        }
        return wrapHttp("application/json", sampleToJson(snap).dump(2) + "\n");
    }

    if (path == "/history" || path.rfind("/history?", 0) == 0) {
        std::vector<VitaTelemetrySample> hist;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            hist.assign(history_.begin(), history_.end());
        }
        nlohmann::json arr = nlohmann::json::array();
        for (const auto& s : hist) {
            arr.push_back(sampleToJson(s));
        }
        return wrapHttp("application/json", arr.dump() + "\n");
    }

    if (path == "/log" || path.rfind("/log?", 0) == 0) {
        std::ostringstream oss;
        oss << "=== XcitedStream PS Vita Live Log (build " << XCITED_VITA_GIT_SHA << ") ===\n";
        const auto entries = Logger::instance().getRecentEntries(250);
        for (const auto& e : entries) {
            oss << "[" << e.timestamp << "] [" << e.category << "] " << e.message << "\n";
        }
        const std::string helperLog = readSmallTextFile("ux0:data/XcitedStream/updater_helper.log");
        if (!helperLog.empty()) {
            oss << "\n=== updater_helper.log ===\n" << helperLog;
        }
        return wrapHttp("text/plain; charset=utf-8", oss.str());
    }

    const std::string index =
        "XcitedStream PS Vita Live Telemetry (build " + std::string(XCITED_VITA_GIT_SHA) + ")\n"
        "Endpoints:\n"
        "  GET /stats    - Live JSON snapshot (video, network, audio, Wi-Fi RSSI)\n"
        "  GET /history  - Last 60 seconds of 1 Hz JSON telemetry snapshots\n"
        "  GET /log      - Live tail of xcited_vita.log + updater_helper.log\n";
    return wrapHttp("text/plain; charset=utf-8", index);
}

void VitaTelemetryServer::serverLoop() {
    while (running_.load()) {
        SceNetSockaddrIn cliAddr{};
        unsigned int cliLen = sizeof(cliAddr);
        const int cli = sceNetAccept(listenSock_, reinterpret_cast<SceNetSockaddr*>(&cliAddr), &cliLen);
        if (cli < 0) {
            sceKernelDelayThread(25 * 1000); // 25 ms idle sleep (<0.01% CPU!)
            continue;
        }

        // Wait briefly for HTTP request line
        int nonBlock = 1;
        sceNetSetsockopt(cli, SCE_NET_SOL_SOCKET, SCE_NET_SO_NBIO, &nonBlock, sizeof(nonBlock));

        char reqBuf[512]{};
        int got = 0;
        for (int wait = 0; wait < 20 && running_.load(); ++wait) {
            const int n = sceNetRecv(cli, reqBuf + got, static_cast<unsigned int>(sizeof(reqBuf) - 1 - got), 0);
            if (n > 0) {
                got += n;
                if (std::strstr(reqBuf, "\r\n") != nullptr || got >= static_cast<int>(sizeof(reqBuf) - 1)) {
                    break;
                }
            }
            sceKernelDelayThread(5 * 1000);
        }

        std::string path = "/";
        if (got > 4 && std::strncmp(reqBuf, "GET ", 4) == 0) {
            const char* pStart = reqBuf + 4;
            const char* pEnd = std::strchr(pStart, ' ');
            if (pEnd && pEnd > pStart) {
                path.assign(pStart, static_cast<size_t>(pEnd - pStart));
            }
        }

        const std::string resp = buildHttpResponse(path);
        size_t sent = 0;
        int retries = 0;
        while (sent < resp.size() && running_.load() && retries < 200) {
            const int w = sceNetSend(cli, resp.data() + sent,
                                     static_cast<unsigned int>(std::min<size_t>(resp.size() - sent, 16384)), 0);
            if (w > 0) {
                sent += static_cast<size_t>(w);
                retries = 0;
            } else {
                retries++;
                sceKernelDelayThread(2 * 1000);
            }
        }
        sceNetSocketClose(cli);
    }
}

} // namespace xcited::vita
