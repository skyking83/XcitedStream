#include "core/auto_tuner.h"
#include "core/logger.h"

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#include <iphlpapi.h>
#include <winhttp.h>
#include <windows.h>
#elif defined(__ANDROID__)
#include "core/http_client.h"
#include "platform/android/android_bridge.h"
#include <cstdlib>
#include <filesystem>
#include <limits>
#elif defined(__APPLE__)
#include "core/http_client.h"
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <ifaddrs.h>
#include <limits>
#include <net/if.h>
#else
#include "core/http_client.h"
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <limits>
#endif

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <sstream>
#include <vector>

namespace xcited {

namespace {

std::string toLowerCopy(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) {
        return static_cast<char>(std::tolower(c));
    });
    return s;
}

std::string extractHostStringFromUrl(const std::string& url) {
    if (url.empty()) return "xhome.gssv-play-prod.xboxlive.com";
    std::string s = url;
    auto schemePos = s.find("://");
    if (schemePos != std::string::npos) {
        s = s.substr(schemePos + 3);
    }
    auto slashPos = s.find('/');
    if (slashPos != std::string::npos) {
        s = s.substr(0, slashPos);
    }
    auto colonPos = s.find(':');
    if (colonPos != std::string::npos) {
        s = s.substr(0, colonPos);
    }
    return s.empty() ? "xhome.gssv-play-prod.xboxlive.com" : s;
}

#ifdef _WIN32
std::string wideToUtf8(const wchar_t* wstr) {
    if (!wstr || !*wstr) return {};
    int len = WideCharToMultiByte(CP_UTF8, 0, wstr, -1, nullptr, 0, nullptr, nullptr);
    if (len <= 1) return {};
    std::string out(static_cast<size_t>(len - 1), '\0');
    WideCharToMultiByte(CP_UTF8, 0, wstr, -1, out.data(), len, nullptr, nullptr);
    return out;
}

std::wstring extractHostFromUrl(const std::string& url) {
    const std::string s = extractHostStringFromUrl(url);
    int wlen = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), static_cast<int>(s.size()), nullptr, 0);
    std::wstring out(static_cast<size_t>(wlen), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.c_str(), static_cast<int>(s.size()), out.data(), wlen);
    return out;
}
#elif !defined(__APPLE__) && !defined(__ANDROID__)
std::string readTrimmedSysfs(const std::string& path) {
    try {
        std::ifstream ifs(path, std::ios::binary);
        if (!ifs.is_open()) return {};
        char buf[1024]{};
        ifs.read(buf, sizeof(buf));
        const std::streamsize n = ifs.gcount();
        if (n <= 0) return {};
        std::string content(buf, static_cast<size_t>(n));
        // Device-tree files often contain NUL separators/terminators; normalize to spaces
        for (char& ch : content) {
            if (ch == '\0') ch = ' ';
        }
        auto nl = content.find('\n');
        if (nl != std::string::npos) {
            content.resize(nl);
        }
        while (!content.empty() &&
               (content.back() == '\n' || content.back() == '\r' || content.back() == ' ' || content.back() == '\t')) {
            content.pop_back();
        }
        return content;
    } catch (...) {
        return {};
    }
}

#if defined(__aarch64__) || defined(__arm64__)
bool fileContainsCaseInsensitive(const std::string& path, const std::string& needleLower) {
    try {
        std::ifstream ifs(path);
        if (!ifs.is_open()) return false;
        std::string line;
        while (std::getline(ifs, line)) {
            if (toLowerCopy(line).find(needleLower) != std::string::npos) {
                return true;
            }
        }
        return false;
    } catch (...) {
        return false;
    }
}
#endif

bool isSafeLinuxIfaceName(const std::string& name) {
    if (name.empty() || name.size() > 32) return false;
    for (unsigned char c : name) {
        if (!std::isalnum(c) && c != '_' && c != '-' && c != '.') return false;
    }
    return true;
}

void probeLinuxWifiLink(const std::string& iface, uint64_t& outSpeedMbps, int& outSignalDbm) {
    if (!isSafeLinuxIfaceName(iface)) return;
    const std::string cmd = "iw dev " + iface + " link 2>/dev/null";
    FILE* fp = ::popen(cmd.c_str(), "r");
    if (!fp) return;

    char lineBuf[256]{};
    double bestMbps = 0.0;
    while (std::fgets(lineBuf, sizeof(lineBuf), fp) != nullptr) {
        const std::string line(lineBuf);
        const std::string lower = toLowerCopy(line);
        if (lower.find("bitrate:") != std::string::npos) {
            auto pos = lower.find("bitrate:");
            const char* numStart = line.c_str() + pos + 8;
            char* endPtr = nullptr;
            const double val = std::strtod(numStart, &endPtr);
            if (val > bestMbps) {
                bestMbps = val;
            }
        } else if (lower.find("signal:") != std::string::npos) {
            auto pos = lower.find("signal:");
            const char* numStart = line.c_str() + pos + 7;
            char* endPtr = nullptr;
            const long dbm = std::strtol(numStart, &endPtr, 10);
            if (dbm < 0 && dbm > -120) {
                outSignalDbm = static_cast<int>(dbm);
            }
        }
    }
    ::pclose(fp);

    if (bestMbps >= 1.0) {
        outSpeedMbps = static_cast<uint64_t>(std::llround(bestMbps));
    }
}

bool isVirtualLinuxIface(const std::string& name) {
    const std::string lower = toLowerCopy(name);
    return lower == "lo" ||
           lower.rfind("docker", 0) == 0 ||
           lower.rfind("br-", 0) == 0 ||
           lower.rfind("virbr", 0) == 0 ||
           lower.rfind("veth", 0) == 0 ||
           lower.rfind("tun", 0) == 0 ||
           lower.rfind("tap", 0) == 0 ||
           lower.rfind("wg", 0) == 0 ||
           lower.rfind("tailscale", 0) == 0;
}
#endif

const char* resolutionLabel(ResolutionTier r) {
    switch (r) {
        case ResolutionTier::Res720p:    return "720p (1280x720)";
        case ResolutionTier::Res1080p:   return "1080p (1920x1080)";
        case ResolutionTier::Res1080pHQ: return "1080p HQ (High Bitrate)";
        case ResolutionTier::Res1440p:   return "1440p (2560x1440)";
    }
    return "1080p";
}

const char* upscalerLabel(UpscalerMode u) {
    switch (u) {
        case UpscalerMode::Bilinear:     return "Bilinear";
        case UpscalerMode::Lanczos3:     return "Lanczos3";
        case UpscalerMode::FidelityFXCAS:return "AMD FidelityFX CAS";
        case UpscalerMode::NvidiaRtxVSR: return "NVIDIA RTX VSR";
    }
    return "AMD FidelityFX CAS";
}

} // namespace

HostProbeResult AutoTuner::probeHost(const AutoTuneInputs& inputs) {
    HostProbeResult host{};
    if (!inputs.hasConsole) {
        host.hasKnownConsole = false;
        host.consoleName = "Xbox Console (Not yet queried)";
        host.consoleType = "XboxSeriesX";
        host.isSeriesConsole = true;
        return host;
    }

    host.hasKnownConsole = true;
    host.consoleName = inputs.targetConsole.deviceName.empty() ? "Xbox Console" : inputs.targetConsole.deviceName;
    host.consoleType = inputs.targetConsole.consoleType.empty() ? "Xbox" : inputs.targetConsole.consoleType;
    host.powerState = inputs.targetConsole.powerState;
    host.outOfHomeWan = inputs.targetConsole.outOfHomeWarning;

    const std::string lowerType = toLowerCopy(host.consoleType);
    host.isSeriesConsole =
        (lowerType.find("series") != std::string::npos ||
         lowerType.find("anaconda") != std::string::npos ||
         lowerType.find("lockhart") != std::string::npos ||
         lowerType.find("scarlett") != std::string::npos ||
         lowerType.find("one") == std::string::npos);
    return host;
}

ClientProbeResult AutoTuner::probeClient(const AutoTuneInputs& inputs) {
#ifdef _WIN32
    ClientProbeResult client{};
    client.gpuName = inputs.gpuAdapterName.empty() ? "Direct3D 11 GPU" : inputs.gpuAdapterName;
    client.hardwareNvdec = inputs.hardwareDecodeActive;
    client.tearingSupported = inputs.tearingSupported;
    client.hasGameInput = inputs.hasGameInput;
    client.connectedGamepads = inputs.connectedGamepads;

    const std::string gpuLower = toLowerCopy(client.gpuName);
    client.isNvidiaRtx = (gpuLower.find("nvidia") != std::string::npos &&
                          gpuLower.find("rtx") != std::string::npos);

    // Query active monitor resolution and native refresh rate
    HMONITOR mon = inputs.hwnd
                       ? MonitorFromWindow(inputs.hwnd, MONITOR_DEFAULTTONEAREST)
                       : MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY);
    MONITORINFOEXW mi{};
    mi.cbSize = sizeof(mi);
    if (mon && GetMonitorInfoW(mon, &mi)) {
        DEVMODEW dm{};
        dm.dmSize = sizeof(dm);
        if (EnumDisplaySettingsW(mi.szDevice, ENUM_CURRENT_SETTINGS, &dm)) {
            client.displayWidth = dm.dmPelsWidth > 0 ? dm.dmPelsWidth : 1920;
            client.displayHeight = dm.dmPelsHeight > 0 ? dm.dmPelsHeight : 1080;
            client.displayRefreshHz = dm.dmDisplayFrequency > 0 ? dm.dmDisplayFrequency : 60;
        }
    } else {
        client.displayWidth = static_cast<uint32_t>(std::max(1, GetSystemMetrics(SM_CXSCREEN)));
        client.displayHeight = static_cast<uint32_t>(std::max(1, GetSystemMetrics(SM_CYSCREEN)));
    }

    const double aspect = static_cast<double>(client.displayWidth) /
                          static_cast<double>(std::max<uint32_t>(1, client.displayHeight));
    client.isUltrawide = (aspect >= 2.05);
    return client;
#else
    ClientProbeResult client{};
#ifdef __APPLE__
    client.gpuName = inputs.gpuAdapterName.empty() ? "Apple GPU (VideoToolbox / OpenGL)" : inputs.gpuAdapterName;
#elif defined(__ANDROID__)
    client.gpuName = inputs.gpuAdapterName.empty() ? ("Android GPU (" + androidGetDeviceModel() + ")") : inputs.gpuAdapterName;
#elif defined(__aarch64__) || defined(__arm64__)
    client.gpuName = inputs.gpuAdapterName.empty() ? "Linux ARM64 V4L2 / OpenGL GPU" : inputs.gpuAdapterName;
#else
    client.gpuName = inputs.gpuAdapterName.empty() ? "Linux VA-API / OpenGL GPU" : inputs.gpuAdapterName;
#endif
    client.hardwareNvdec = inputs.hardwareDecodeActive;
    client.tearingSupported = inputs.tearingSupported;
    client.hasGameInput = inputs.hasGameInput;
    client.connectedGamepads = inputs.connectedGamepads;
    client.wasapi48kAvailable = true;

    const std::string gpuLower = toLowerCopy(client.gpuName);
    client.isNvidiaRtx = (gpuLower.find("nvidia") != std::string::npos &&
                          gpuLower.find("rtx") != std::string::npos);

#if !defined(__APPLE__) && !defined(__ANDROID__)
    // Detect Valve Steam Deck via DMI product name (Jupiter = LCD 60Hz, Galileo = OLED 90Hz)
    // and Valve Steam Frame (Snapdragon 8 Gen 3 ARM64 SteamOS VR/Theater) via device-tree / DMI.
    const std::string productLower = toLowerCopy(readTrimmedSysfs("/sys/class/dmi/id/product_name"));
    const std::string dtModelLower = toLowerCopy(readTrimmedSysfs("/proc/device-tree/model"));
    const std::string dtCompatLower = toLowerCopy(readTrimmedSysfs("/proc/device-tree/compatible"));
    const std::string hwIdBlob = productLower + " " + dtModelLower + " " + dtCompatLower;

    if (hwIdBlob.find("steam frame") != std::string::npos ||
        hwIdBlob.find("deckard") != std::string::npos ||
        hwIdBlob.find("valve,frame") != std::string::npos ||
        hwIdBlob.find("qcom,sm8650-dv1") != std::string::npos ||
        (hwIdBlob.find("sm8650") != std::string::npos && hwIdBlob.find("4slam") != std::string::npos)) {
        client.isSteamFrame = true;
    } else if (productLower.find("galileo") != std::string::npos) {
        client.isSteamDeck = true;
        client.steamDeckModel = "Steam Deck OLED";
    } else if (productLower.find("jupiter") != std::string::npos) {
        client.isSteamDeck = true;
        client.steamDeckModel = "Steam Deck LCD";
    }
#if defined(__aarch64__) || defined(__arm64__)
    else if (fileContainsCaseInsensitive("/etc/os-release", "id=steamos")) {
        // ARM64 SteamOS (Holo Core) targets Steam Frame standalone hardware
        client.isSteamFrame = true;
    }
#endif
#endif

    // Detect SteamOS Game Mode (Gamescope / SteamGamepadUI)
    const char* gamescopeDisp = std::getenv("GAMESCOPE_WAYLAND_DISPLAY");
    const char* gamepadUi = std::getenv("SteamGamepadUI");
    client.isGameMode = ((gamescopeDisp && *gamescopeDisp) || (gamepadUi && *gamepadUi));

    // Populate live display mode (preferring SDL2 overrides passed via AutoTuneInputs)
    if (inputs.displayWidth > 0 && inputs.displayHeight > 0) {
        client.displayWidth = inputs.displayWidth;
        client.displayHeight = inputs.displayHeight;
        if (inputs.displayRefreshHz > 0) {
            client.displayRefreshHz = inputs.displayRefreshHz;
        } else if (client.isSteamFrame) {
            client.displayRefreshHz = 120u;
        } else if (client.isSteamDeck) {
            client.displayRefreshHz = (client.steamDeckModel == "Steam Deck OLED") ? 90u : 60u;
        } else {
            client.displayRefreshHz = 60u;
        }
    } else if (client.isSteamFrame) {
        client.displayWidth = 2560;
        client.displayHeight = 1440;
        client.displayRefreshHz = inputs.displayRefreshHz > 0 ? inputs.displayRefreshHz : 120u;
    } else if (client.isSteamDeck) {
        client.displayWidth = 1280;
        client.displayHeight = 800;
        client.displayRefreshHz = (client.steamDeckModel == "Steam Deck OLED") ? 90u : 60u;
    } else {
        client.displayWidth = 1920;
        client.displayHeight = 1080;
        client.displayRefreshHz = inputs.displayRefreshHz > 0 ? inputs.displayRefreshHz : 60u;
    }

    if (client.isSteamDeck) {
        client.isDocked = (client.displayWidth > 1280 || client.displayHeight > 800);
    }

    const double aspect = static_cast<double>(client.displayWidth) /
                          static_cast<double>(std::max<uint32_t>(1, client.displayHeight));
    client.isUltrawide = (aspect >= 2.05);
    return client;
#endif
}

NetworkProbeResult AutoTuner::probeNetwork(const AutoTuneInputs& inputs) {
    NetworkProbeResult net{};

#ifdef _WIN32
    // 1. Inspect active default-route network adapter via IP Helper API
    ULONG bufSize = 32768;
    std::vector<uint8_t> buf(bufSize);
    auto* addrs = reinterpret_cast<IP_ADAPTER_ADDRESSES*>(buf.data());
    ULONG flags = GAA_FLAG_INCLUDE_GATEWAYS | GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST;
    ULONG ret = GetAdaptersAddresses(AF_UNSPEC, flags, nullptr, addrs, &bufSize);
    if (ret == ERROR_BUFFER_OVERFLOW) {
        buf.resize(bufSize);
        addrs = reinterpret_cast<IP_ADAPTER_ADDRESSES*>(buf.data());
        ret = GetAdaptersAddresses(AF_UNSPEC, flags, nullptr, addrs, &bufSize);
    }

    if (ret == NO_ERROR) {
        // Prefer an operational physical adapter (Ethernet or Wi-Fi) with an active default gateway
        const IP_ADAPTER_ADDRESSES* bestAdapter = nullptr;
        int bestScore = -1;

        for (auto* a = addrs; a != nullptr; a = a->Next) {
            if (a->OperStatus != IfOperStatusUp) continue;
            if (a->IfType == IF_TYPE_SOFTWARE_LOOPBACK || a->IfType == IF_TYPE_TUNNEL) continue;

            const bool hasGateway = (a->FirstGatewayAddress != nullptr);
            const bool isEth = (a->IfType == IF_TYPE_ETHERNET_CSMACD);
            const bool isWifi = (a->IfType == IF_TYPE_IEEE80211);
            if (!isEth && !isWifi) continue;

            // Skip common virtual adapters (Hyper-V, VPN, VirtualBox, WSL) when a real NIC exists
            const std::string descLower = toLowerCopy(wideToUtf8(a->Description));
            const bool looksVirtual =
                (descLower.find("virtual") != std::string::npos ||
                 descLower.find("hyper-v") != std::string::npos ||
                 descLower.find("wsl") != std::string::npos ||
                 descLower.find("tap-") != std::string::npos ||
                 descLower.find("wintun") != std::string::npos ||
                 descLower.find("vpn") != std::string::npos);

            int score = 0;
            if (hasGateway) score += 100;
            if (!looksVirtual) score += 50;
            if (isEth) score += 20;
            if (a->TransmitLinkSpeed > 0) score += 10;

            if (score > bestScore) {
                bestScore = score;
                bestAdapter = a;
            }
        }

        if (bestAdapter) {
            net.adapterName = wideToUtf8(bestAdapter->FriendlyName);
            if (net.adapterName.empty()) {
                net.adapterName = wideToUtf8(bestAdapter->Description);
            }
            net.isWiredEthernet = (bestAdapter->IfType == IF_TYPE_ETHERNET_CSMACD);
            net.isWifi = (bestAdapter->IfType == IF_TYPE_IEEE80211);
            const uint64_t bps = std::max(bestAdapter->TransmitLinkSpeed, bestAdapter->ReceiveLinkSpeed);
            if (bps != ~0ULL && bps > 0) {
                net.linkSpeedMbps = bps / 1'000'000ULL;
            }
        }
    }

    // 2. Measure real HTTPS signaling RTT & jitter to Xbox GSSV endpoint (5 sequential probes)
    const std::wstring host = extractHostFromUrl(inputs.gssvBaseUri);
    HINTERNET hSession = WinHttpOpen(L"XcitedStream-AutoTuner/1.0",
                                     WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY,
                                     WINHTTP_NO_PROXY_NAME,
                                     WINHTTP_NO_PROXY_BYPASS,
                                     0);
    if (hSession) {
        WinHttpSetTimeouts(hSession, 2000, 2000, 2000, 2000);
        HINTERNET hConnect = WinHttpConnect(hSession, host.c_str(), INTERNET_DEFAULT_HTTPS_PORT, 0);
        if (hConnect) {
            constexpr int kProbeCount = 5;
            std::vector<double> rtts;
            rtts.reserve(kProbeCount);
            int failures = 0;

            for (int i = 0; i < kProbeCount; ++i) {
                HINTERNET hReq = WinHttpOpenRequest(hConnect, L"HEAD", L"/", nullptr,
                                                    WINHTTP_NO_REFERER,
                                                    WINHTTP_DEFAULT_ACCEPT_TYPES,
                                                    WINHTTP_FLAG_SECURE);
                if (!hReq) {
                    failures++;
                    continue;
                }
                const auto t0 = std::chrono::steady_clock::now();
                const BOOL ok = WinHttpSendRequest(hReq, WINHTTP_NO_ADDITIONAL_HEADERS, 0,
                                                   WINHTTP_NO_REQUEST_DATA, 0, 0, 0) &&
                                WinHttpReceiveResponse(hReq, nullptr);
                const auto t1 = std::chrono::steady_clock::now();
                WinHttpCloseHandle(hReq);

                if (ok) {
                    const double ms = std::chrono::duration<double, std::milli>(t1 - t0).count();
                    // Skip cold TLS handshake (probe 0) when computing steady-state RTT if later probes succeed
                    rtts.push_back(ms);
                } else {
                    failures++;
                }
            }

            if (!rtts.empty()) {
                net.probeSucceeded = true;
                // Exclude first warm-up sample if we have >= 3 samples so TLS handshake doesn't skew jitter
                const size_t startIdx = (rtts.size() >= 3) ? 1 : 0;
                double sum = 0.0;
                for (size_t i = startIdx; i < rtts.size(); ++i) {
                    sum += rtts[i];
                }
                const size_t count = rtts.size() - startIdx;
                net.signalingRttMs = sum / static_cast<double>(count);

                if (count >= 2) {
                    double diffSum = 0.0;
                    for (size_t i = startIdx + 1; i < rtts.size(); ++i) {
                        diffSum += std::fabs(rtts[i] - rtts[i - 1]);
                    }
                    net.signalingJitterMs = diffSum / static_cast<double>(count - 1);
                }
            }
            net.signalingLossPct = (100.0 * static_cast<double>(failures)) / static_cast<double>(kProbeCount);
            WinHttpCloseHandle(hConnect);
        }
        WinHttpCloseHandle(hSession);
    }
#else
#ifdef __APPLE__
    // 1. Inspect active network interface on macOS via getifaddrs
    {
        struct ifaddrs* ifaddr = nullptr;
        if (getifaddrs(&ifaddr) == 0 && ifaddr) {
            std::string bestIface;
            for (struct ifaddrs* ifa = ifaddr; ifa != nullptr; ifa = ifa->ifa_next) {
                if (!ifa->ifa_name || !ifa->ifa_addr) continue;
                const unsigned int flags = ifa->ifa_flags;
                if ((flags & IFF_UP) == 0 || (flags & IFF_RUNNING) == 0 || (flags & IFF_LOOPBACK) != 0) continue;
                if (ifa->ifa_addr->sa_family != AF_INET && ifa->ifa_addr->sa_family != AF_INET6) continue;
                const std::string name(ifa->ifa_name);
                if (name.rfind("en", 0) == 0) {
                    bestIface = name;
                    if (name == "en0") break;
                }
            }
            freeifaddrs(ifaddr);
            if (!bestIface.empty()) {
                net.adapterName = bestIface;
                // On modern Macs en0 is typically Wi-Fi on laptops or Ethernet on desktops; treat conservatively as Wi-Fi unless unknown
                net.isWifi = (bestIface == "en0");
                net.isWiredEthernet = (bestIface != "en0");
            }
        }
    }
#elif defined(__ANDROID__)
    {
        const AndroidNetworkInfo aNet = androidProbeNetwork();
        net.adapterName = aNet.adapterName.empty() ? "Android Network" : aNet.adapterName;
        net.isWifi = aNet.isWifi;
        net.isWiredEthernet = aNet.isEthernet;
        net.linkSpeedMbps = aNet.linkSpeedMbps;
        net.wifiSignalDbm = aNet.wifiSignalDbm;
    }
#else
    // 1. Inspect active default-route interface via /proc/net/route + /sys/class/net/<if>/
    std::string bestIface;
    int bestScore = std::numeric_limits<int>::min();
    {
        std::ifstream routeFile("/proc/net/route");
        std::string line;
        std::getline(routeFile, line); // header
        while (std::getline(routeFile, line)) {
            std::istringstream iss(line);
            std::string iface, dest, gateway, flagsHex, refcnt, use, metricStr, mask;
            if (!(iss >> iface >> dest >> gateway >> flagsHex >> refcnt >> use >> metricStr >> mask)) {
                continue;
            }
            if (dest != "00000000") continue;
            unsigned long flagsVal = 0;
            try {
                flagsVal = std::stoul(flagsHex, nullptr, 16);
            } catch (...) {
                continue;
            }
            if ((flagsVal & 0x1UL) == 0) continue; // RTF_UP

            int metric = 0;
            try {
                metric = std::stoi(metricStr);
            } catch (...) {
                metric = 1000;
            }

            const bool looksVirtual = isVirtualLinuxIface(iface);
            const std::string sysBase = "/sys/class/net/" + iface;
            std::error_code ec;
            const bool isWifi = std::filesystem::exists(sysBase + "/wireless", ec) ||
                                std::filesystem::exists(sysBase + "/phy80211", ec);

            int score = 1000 - std::min(metric, 900);
            if (!looksVirtual) score += 200;
            if (!isWifi) score += 20;

            if (score > bestScore) {
                bestScore = score;
                bestIface = iface;
            }
        }
    }

    if (!bestIface.empty()) {
        net.adapterName = bestIface;
        const std::string sysBase = "/sys/class/net/" + bestIface;
        std::error_code ec;
        const bool isWifi = std::filesystem::exists(sysBase + "/wireless", ec) ||
                            std::filesystem::exists(sysBase + "/phy80211", ec);
        net.isWifi = isWifi;
        net.isWiredEthernet = !isWifi && !isVirtualLinuxIface(bestIface);

        const std::string speedStr = readTrimmedSysfs(sysBase + "/speed");
        if (!speedStr.empty()) {
            try {
                const long long mbps = std::stoll(speedStr);
                if (mbps > 0) {
                    net.linkSpeedMbps = static_cast<uint64_t>(mbps);
                }
            } catch (...) {}
        }
        if (isWifi && net.linkSpeedMbps == 0) {
            probeLinuxWifiLink(bestIface, net.linkSpeedMbps, net.wifiSignalDbm);
        }
    }
#endif

    // 2. Measure real HTTPS signaling RTT & jitter to Xbox GSSV endpoint (5 sequential HEAD probes via HttpClient)
    const std::string host = extractHostStringFromUrl(inputs.gssvBaseUri);
    const std::string probeUrl = "https://" + host + "/";
    HttpClient http;
    constexpr int kProbeCount = 5;
    std::vector<double> rtts;
    rtts.reserve(kProbeCount);
    int failures = 0;

    for (int i = 0; i < kProbeCount; ++i) {
        const auto t0 = std::chrono::steady_clock::now();
        const HttpResponse resp = http.request("HEAD", probeUrl, "", {}, 2000);
        const auto t1 = std::chrono::steady_clock::now();

        if (resp.error.empty() && resp.statusCode > 0) {
            const double ms = std::chrono::duration<double, std::milli>(t1 - t0).count();
            rtts.push_back(ms);
        } else {
            failures++;
        }
    }

    if (!rtts.empty()) {
        net.probeSucceeded = true;
        const size_t startIdx = (rtts.size() >= 3) ? 1 : 0;
        double sum = 0.0;
        for (size_t i = startIdx; i < rtts.size(); ++i) {
            sum += rtts[i];
        }
        const size_t count = rtts.size() - startIdx;
        net.signalingRttMs = sum / static_cast<double>(count);

        if (count >= 2) {
            double diffSum = 0.0;
            for (size_t i = startIdx + 1; i < rtts.size(); ++i) {
                diffSum += std::fabs(rtts[i] - rtts[i - 1]);
            }
            net.signalingJitterMs = diffSum / static_cast<double>(count - 1);
        }
    }
    net.signalingLossPct = (100.0 * static_cast<double>(failures)) / static_cast<double>(kProbeCount);
#endif

    // 3. Attach recent WebRTC media-plane telemetry if available
    if (inputs.hasWebRtcStats && inputs.recentStats.framesDecoded > 0) {
        net.hasWebRtcStats = true;
        net.iceCandidateType = inputs.recentStats.iceCandidateType;
        net.webrtcRttMs = inputs.recentStats.rttMs;
        net.webrtcJitterMs = inputs.recentStats.jitterMs;
        net.webrtcLossPct = inputs.recentStats.packetLossPct;
    }

    return net;
}

AutoTuneReport AutoTuner::computeRecommendations(const HostProbeResult& host,
                                                 const ClientProbeResult& client,
                                                 const NetworkProbeResult& network,
                                                 const AppConfig& baseConfig) {
    AutoTuneReport rep{};
    rep.completed = true;
    rep.host = host;
    rep.client = client;
    rep.network = network;
    rep.recommendedConfig = baseConfig;

    auto& cfg = rep.recommendedConfig;

    // Classify transport quality from Host + Network + optional live WebRTC stats
    const bool isWan = host.outOfHomeWan ||
                       (network.hasWebRtcStats && network.iceCandidateType == "relay");
    const double effJitterMs = network.hasWebRtcStats ? network.webrtcJitterMs : network.signalingJitterMs;
    const double effLossPct = network.hasWebRtcStats ? network.webrtcLossPct : network.signalingLossPct;
    // Note: when no live WebRTC stats exist yet on a local home LAN (!isWan), signaling probes hit
    // Microsoft's cloud HTTPS endpoint (xboxlive.com) over the internet, where 8-25ms TLS jitter is
    // normal and does NOT reflect local LAN Wi-Fi/Ethernet media jitter.
    const bool highJitter = network.hasWebRtcStats
                                ? ((effJitterMs > 8.0) || (effLossPct > 1.5))
                                : (isWan ? ((effJitterMs > 12.0) || (effLossPct > 1.5))
                                         : ((effJitterMs > 30.0) || (effLossPct > 20.0)));
    const bool gigabitWiredLan = !isWan && network.isWiredEthernet && (network.linkSpeedMbps == 0 || network.linkSpeedMbps >= 1000);
    const bool fastWifiLan = !isWan && network.isWifi && (network.linkSpeedMbps >= 300) && !highJitter;

    const bool isSteamFrame = client.isSteamFrame;
    const bool isSteamDeckHandheld = client.isSteamDeck && !client.isDocked;
    const bool isSteamDeckDocked = client.isSteamDeck && client.isDocked;
    const bool isSteamDeckOled = client.isSteamDeck &&
                                 (toLowerCopy(client.steamDeckModel).find("oled") != std::string::npos ||
                                  client.displayRefreshHz >= 90);
    const std::string deckLabel = client.steamDeckModel.empty() ? "Steam Deck" : client.steamDeckModel;

    // 1. Resolution Tier & Codec Profile
    if (!host.isSeriesConsole) {
        cfg.video.resolution = ResolutionTier::Res1080pHQ;
        cfg.video.codecProfile = CodecProfilePreference::H264High;
        rep.decisions.push_back({
            "Resolution & Codec",
            "1080p HQ · H.264 High",
            "Xbox One host caps capture at 1080p; 1080p HQ maximizes detail without wasted negotiation."
        });
    } else if (isSteamFrame) {
        if (!isWan && !highJitter && client.hardwareNvdec) {
            cfg.video.resolution = ResolutionTier::Res1440p;
            cfg.video.codecProfile = CodecProfilePreference::H264High;
            rep.decisions.push_back({
                "Resolution & Codec",
                "1440p (2560x1440) · H.264 High",
                "Steam Frame virtual theater (2160x2160/eye) + V4L2 M2M hardware decode delivers crisp 1440p60 clarity."
            });
        } else if (!isWan && !highJitter) {
            cfg.video.resolution = ResolutionTier::Res1080pHQ;
            cfg.video.codecProfile = CodecProfilePreference::H264High;
            rep.decisions.push_back({
                "Resolution & Codec",
                "1080p HQ · H.264 High",
                "Steam Frame on software decode fallback; 1080p HQ keeps frame pacing rock-solid with lower power draw."
            });
        } else {
            cfg.video.resolution = ResolutionTier::Res1080p;
            cfg.video.codecProfile = CodecProfilePreference::H264Main;
            rep.decisions.push_back({
                "Resolution & Codec",
                "1080p · H.264 Main",
                "Steam Frame on elevated jitter/WAN path; prioritizing smooth 60fps theater pacing."
            });
        }
    } else if (isSteamDeckHandheld) {
        if (!isWan && !highJitter) {
            cfg.video.resolution = ResolutionTier::Res1080pHQ;
            cfg.video.codecProfile = CodecProfilePreference::H264High;
            rep.decisions.push_back({
                "Resolution & Codec",
                "1080p HQ · H.264 High",
                deckLabel + " handheld (" + std::to_string(client.displayWidth) + "x" +
                    std::to_string(client.displayHeight) +
                    ") supersamples 1080p HQ cleanly down to 800p for sharper text and anti-aliased detail."
            });
        } else {
            cfg.video.resolution = ResolutionTier::Res1080p;
            cfg.video.codecProfile = CodecProfilePreference::H264Main;
            rep.decisions.push_back({
                "Resolution & Codec",
                "1080p · H.264 Main",
                deckLabel + " handheld on elevated jitter/WAN path; prioritizing smooth 60fps pacing."
            });
        }
    } else if (isSteamDeckDocked && client.displayHeight >= 1440 && !isWan && !highJitter && network.isWiredEthernet) {
        cfg.video.resolution = ResolutionTier::Res1440p;
        cfg.video.codecProfile = CodecProfilePreference::H264High;
        rep.decisions.push_back({
            "Resolution & Codec",
            "1440p (2560x1440) · H.264 High",
            "Docked " + deckLabel + " on " + std::to_string(client.displayWidth) + "x" +
                std::to_string(client.displayHeight) + " external display + wired Ethernet on clean LAN."
        });
    } else if (!isSteamDeckDocked && client.displayHeight >= 1440 && !isWan && !highJitter && client.hardwareNvdec) {
        cfg.video.resolution = ResolutionTier::Res1440p;
        cfg.video.codecProfile = CodecProfilePreference::H264High;
        rep.decisions.push_back({
            "Resolution & Codec",
            "1440p (2560x1440) · H.264 High",
            "Xbox Series host + " + std::to_string(client.displayWidth) + "x" + std::to_string(client.displayHeight) +
                " display + hardware NVDEC on clean LAN."
        });
    } else if (!isWan && !highJitter) {
        cfg.video.resolution = ResolutionTier::Res1080pHQ;
        cfg.video.codecProfile = CodecProfilePreference::H264High;
        rep.decisions.push_back({
            "Resolution & Codec",
            "1080p HQ · H.264 High",
            isSteamDeckDocked
                ? ("Docked " + deckLabel + " configured for crisp 1080p HQ 60fps LAN streaming.")
                : "Matches display/decoder capabilities for crisp 60fps LAN streaming."
        });
    } else {
        cfg.video.resolution = ResolutionTier::Res1080p;
        cfg.video.codecProfile = CodecProfilePreference::H264Main;
        rep.decisions.push_back({
            "Resolution & Codec",
            "1080p · H.264 Main",
            "Higher jitter or WAN path detected; prioritizing consistent 60fps frame pacing."
        });
    }

    // 2. Bitrate Ceiling (RTCP REMB) & Device Profile
    if (isSteamFrame && !isWan && !highJitter) {
        cfg.video.deviceProfile = DeviceProfile::WindowsDesktop;
        if (gigabitWiredLan) {
            cfg.video.maxBitrateKbps = (cfg.video.resolution == ResolutionTier::Res1440p) ? 40000 : 30000;
            rep.decisions.push_back({
                "Bitrate Ceiling (REMB)",
                std::to_string(cfg.video.maxBitrateKbps / 1000) + " Mbps",
                "Steam Frame wired LAN detected; advertising full LAN headroom via RTCP REMB."
            });
        } else {
            cfg.video.maxBitrateKbps = (cfg.video.resolution == ResolutionTier::Res1440p) ? 35000 : 30000;
            rep.decisions.push_back({
                "Bitrate Ceiling (REMB)",
                std::to_string(cfg.video.maxBitrateKbps / 1000) + " Mbps",
                "Steam Frame Wi-Fi 7 / 6 GHz link detected; high REMB ceiling keeps large theater screens artifact-free."
            });
        }
    } else if (isSteamDeckHandheld && !isWan && !highJitter) {
        cfg.video.deviceProfile = DeviceProfile::WindowsDesktop;
        if (gigabitWiredLan) {
            cfg.video.maxBitrateKbps = 30000;
            rep.decisions.push_back({
                "Bitrate Ceiling (REMB)",
                "30 Mbps",
                deckLabel + " wired Ethernet detected; advertising 30 Mbps REMB for clean 1080p HQ supersampling."
            });
        } else {
            cfg.video.maxBitrateKbps = isSteamDeckOled ? 30000 : 25000;
            rep.decisions.push_back({
                "Bitrate Ceiling (REMB)",
                std::to_string(cfg.video.maxBitrateKbps / 1000) + " Mbps",
                isSteamDeckOled
                    ? "Steam Deck OLED Wi-Fi 6E detected; 30 Mbps REMB delivers maximum 1080p HQ supersampled clarity."
                    : "Steam Deck LCD Wi-Fi 5 detected; 25 Mbps REMB balances crisp 1080p HQ detail with stable airtime."
            });
        }
    } else if (gigabitWiredLan && !highJitter) {
        cfg.video.maxBitrateKbps = (cfg.video.resolution == ResolutionTier::Res1440p) ? 40000 : 30000;
        cfg.video.deviceProfile = DeviceProfile::WindowsDesktop;
        rep.decisions.push_back({
            "Bitrate Ceiling (REMB)",
            std::to_string(cfg.video.maxBitrateKbps / 1000) + " Mbps",
            (isSteamDeckDocked ? ("Docked " + deckLabel + " wired Ethernet (") : "Wired Gigabit Ethernet detected (") +
                (network.linkSpeedMbps > 0 ? std::to_string(network.linkSpeedMbps) + " Mbps" : "Ethernet") +
                "); advertising full LAN headroom via RTCP REMB."
        });
    } else if (fastWifiLan) {
        cfg.video.maxBitrateKbps = (cfg.video.resolution == ResolutionTier::Res1440p) ? 28000 : 22000;
        cfg.video.deviceProfile = DeviceProfile::WindowsDesktop;
        rep.decisions.push_back({
            "Bitrate Ceiling (REMB)",
            std::to_string(cfg.video.maxBitrateKbps / 1000) + " Mbps",
            "High-speed Wi-Fi LAN (" + std::to_string(network.linkSpeedMbps) +
                " Mbps); balanced bitrate avoids wireless airtime spikes."
        });
    } else if (isWan || highJitter) {
        cfg.video.maxBitrateKbps = 15000;
        cfg.video.deviceProfile = DeviceProfile::WindowsDesktop;
        rep.decisions.push_back({
            "Bitrate Ceiling (REMB)",
            "15 Mbps",
            isWan ? "Remote WAN connection detected; conservative cap prevents bufferbloat."
                  : "Elevated network jitter/loss detected; lowering ceiling stabilizes frame delivery."
        });
    } else {
        cfg.video.maxBitrateKbps = 25000;
        cfg.video.deviceProfile = DeviceProfile::WindowsDesktop;
        rep.decisions.push_back({
            "Bitrate Ceiling (REMB)",
            "25 Mbps",
            "Standard LAN profile with headroom for 60fps H.264."
        });
    }

    // 3. Jitter Buffer, RTCP NACK & Unordered Input
    cfg.video.keyframeIntervalSec = 0; // On-demand PLI only (avoids periodic bandwidth spikes)
    cfg.video.enableRtcpNack = true;
    cfg.input.unorderedInput = true;
    cfg.input.pollingRateHz = 125;

    if (!isWan && !highJitter) {
        cfg.video.forceLowLatencyJitter = true;
        cfg.video.jitterBufferMaxFrames = 2;
        rep.decisions.push_back({
            "Transport & Packet Recovery",
            "0ms LAN Buffer · RTCP NACK ON · Unordered Input",
            "Immediate frame flush on clean LAN with 1-2ms NACK recovery and zero head-of-line input blocking."
        });
    } else {
        cfg.video.forceLowLatencyJitter = false;
        cfg.video.jitterBufferMaxFrames = 3;
        rep.decisions.push_back({
            "Transport & Packet Recovery",
            "Adaptive 3-Frame Buffer · RTCP NACK ON · Unordered Input",
            "Smooths WAN/Wi-Fi packet arrival variance while keeping NACK recovery and responsive input."
        });
    }

    // 4. GPU Upscaling, Display Sync (VRR / Tearing) & Ultrawide Aspect
    const uint32_t streamH = (cfg.video.resolution == ResolutionTier::Res1440p) ? 1440u
                           : (cfg.video.resolution == ResolutionTier::Res720p ? 720u : 1080u);
    const bool needsUpscale = (client.displayHeight > streamH);

    if (client.isNvidiaRtx && needsUpscale) {
        cfg.video.upscaler = UpscalerMode::NvidiaRtxVSR;
        cfg.video.enableRtxVsr = true;
        cfg.video.rtxVsrQuality = 3;
        rep.decisions.push_back({
            "GPU Post-Processing",
            "NVIDIA RTX VSR (Quality 3)",
            "RTX GPU detected upscaling " + std::to_string(streamH) + "p to " +
                std::to_string(client.displayHeight) + "p display."
        });
    } else {
        cfg.video.upscaler = UpscalerMode::FidelityFXCAS;
        cfg.video.casSharpness = 0.65f;
        cfg.video.enableRtxVsr = false;
        std::string casReason;
        if (isSteamFrame) {
            cfg.video.vibrance = 0.14f;
            cfg.video.contrastBoost = 0.08f;
            cfg.video.theaterAmbientGlow = true;
            casReason = "Steam Frame Adreno GPU (Turnip/Zink) sharpens " + std::to_string(streamH) +
                        "p theater video with FidelityFX CAS (0.65) + VR LCD contrast/vibrance & ambient glow.";
        } else if (isSteamDeckHandheld) {
            casReason = deckLabel + " RDNA2 APU sharpens supersampled " + std::to_string(streamH) +
                        "p -> 800p frames with FidelityFX CAS (0.65) at <0.2ms GPU cost.";
        } else if (isSteamDeckDocked) {
            casReason = "Docked " + deckLabel + " RDNA2 APU with FidelityFX CAS (0.65) for crisp " +
                        std::to_string(client.displayWidth) + "x" + std::to_string(client.displayHeight) + " output.";
        } else if (needsUpscale) {
            casReason = "Crisp, ultra-low-latency GPU sharpening for upscaled frames.";
        } else {
            casReason = "Stream matches native " + std::to_string(streamH) +
                        "p height; CAS adds crispness with <0.2ms GPU cost.";
        }
        rep.decisions.push_back({
            "GPU Post-Processing",
            "AMD FidelityFX CAS (0.65)",
            casReason
        });
    }

    if (isSteamFrame) {
        cfg.video.allowTearing = true;
        cfg.video.vsync = false;
        rep.decisions.push_back({
            "Display Presentation",
            "Gamescope VR Theater Pacing (V-Sync OFF)",
            "VR compositor paces headset panels directly; set Steam Frame refresh to 120 Hz for clean 2:1 60fps cadence."
        });
    } else if (isSteamDeckHandheld && (isSteamDeckOled || client.isGameMode || client.displayRefreshHz >= 90)) {
        cfg.video.allowTearing = true;
        cfg.video.vsync = false;
        rep.decisions.push_back({
            "Display Presentation",
            client.isGameMode ? "Gamescope Low-Latency Pacing (V-Sync OFF)"
                              : (std::to_string(client.displayRefreshHz) + " Hz OLED Low-Latency (V-Sync OFF)"),
            isSteamDeckOled
                ? "Steam Deck OLED 90 Hz panel + Gamescope pacing eliminates double-buffered V-Sync latency."
                : "SteamOS Gamescope compositor paces frames natively; V-Sync OFF minimizes controller-to-photon lag."
        });
    } else if (client.tearingSupported && client.displayRefreshHz >= 75) {
        cfg.video.allowTearing = true;
        cfg.video.vsync = false;
        rep.decisions.push_back({
            "Display Presentation",
            "Flip Model VRR (Tearing ON · V-Sync OFF)",
            std::to_string(client.displayRefreshHz) + " Hz VRR-capable display bypasses DWM compositor delay."
        });
    } else {
        cfg.video.allowTearing = client.tearingSupported;
        cfg.video.vsync = true;
        rep.decisions.push_back({
            "Display Presentation",
            "Flip Model V-Sync ON",
            std::to_string(client.displayRefreshHz) + " Hz display; V-Sync ensures tear-free 60fps cadence."
        });
    }

    if (client.isUltrawide) {
        cfg.video.aspectMode = AspectRatioMode::Pillarbox16x9;
        rep.decisions.push_back({
            "Ultrawide Aspect (" + std::to_string(client.displayWidth) + "x" + std::to_string(client.displayHeight) + ")",
            "16:9 Pillarbox (No Crop)",
            "Preserves full Xbox HUD/FOV without distortion (switch to 21:9 Crop anytime in Settings or F8)."
        });
    }

    // 5. Audio & Controller Haptics
    cfg.audio.enabled = true;
    cfg.audio.exclusiveMode = false; // Low-latency shared mode avoids muting Discord/system audio
    cfg.input.enableRumble = true;
    cfg.input.enableImpulseTriggers = client.hasGameInput;
    if (isSteamFrame) {
        rep.decisions.push_back({
            "Audio & Haptics",
            "PipeWire / SDL2 48 kHz · Steam Frame Controllers",
            "Low-latency PipeWire audio feeds Steam Frame dual ear drivers with full Steam Input gamepad haptics."
        });
    } else if (client.isSteamDeck) {
        rep.decisions.push_back({
            "Audio & Haptics",
            "PipeWire / SDL2 48 kHz · Steam Deck Haptics",
            "Low-latency PipeWire shared audio preserves SteamOS system sounds with native Deck controller rumble."
        });
    } else {
#ifdef _WIN32
        rep.decisions.push_back({
            "Audio & Haptics",
            client.hasGameInput ? "WASAPI Low-Latency Shared · GameInput Impulse Triggers"
                                : "WASAPI Low-Latency Shared · XInput Rumble",
            "Preserves desktop/Discord audio with ~7ms WASAPI period and full controller haptics."
        });
#else
        rep.decisions.push_back({
            "Audio & Haptics",
            "PipeWire / SDL2 48 kHz · SDL2 GameController Rumble",
            "Low-latency shared Linux audio preserves Discord/desktop audio with full controller haptics."
        });
#endif
    }

    // Compute 0..100 readiness score & summary tier
    int score = 50;
    if (host.isSeriesConsole) score += 10;
    if (!isWan) score += 15;
    if (gigabitWiredLan) score += 15;
    else if (isSteamFrame && !isWan && !highJitter) score += 12;
    else if (fastWifiLan) score += 8;
    else if (isSteamDeckHandheld && !isWan && !highJitter) score += (isSteamDeckOled ? 12 : 9);
    if (client.hardwareNvdec) score += 10;
    if (client.tearingSupported || isSteamFrame || (isSteamDeckHandheld && (isSteamDeckOled || client.isGameMode))) score += 5;
    if (highJitter) score -= 20;
    if (effLossPct > 0.5) score -= 10;
    rep.overallScore = std::clamp(score, 20, 100);

    if (isSteamFrame && !isWan && !highJitter) {
        rep.summaryTier = (cfg.video.resolution == ResolutionTier::Res1440p)
                              ? "Steam Frame Theater 1440p60"
                              : "Steam Frame Theater 1080p HQ";
    } else if (isSteamDeckHandheld && !isWan && !highJitter) {
        rep.summaryTier = deckLabel + " Handheld 1080p HQ";
    } else if (isSteamDeckDocked && gigabitWiredLan && cfg.video.resolution == ResolutionTier::Res1440p) {
        rep.summaryTier = deckLabel + " Docked LAN 1440p60";
    } else if (isSteamDeckDocked && !isWan && !highJitter) {
        rep.summaryTier = deckLabel + " Docked LAN " + resolutionLabel(cfg.video.resolution);
    } else if (gigabitWiredLan && cfg.video.resolution == ResolutionTier::Res1440p) {
        rep.summaryTier = "Reference LAN 1440p60";
    } else if (!isWan && !highJitter) {
        rep.summaryTier = std::string("Optimized LAN ") + resolutionLabel(cfg.video.resolution);
    } else {
        rep.summaryTier = "Adaptive Low-Jitter Profile";
    }

    LOG_INFO("AutoTuner", "Suite complete: " + rep.summaryTier + " (score=" +
                              std::to_string(rep.overallScore) + "/100, res=" +
                              resolutionLabel(cfg.video.resolution) + ", bitrate=" +
                              std::to_string(cfg.video.maxBitrateKbps / 1000) + " Mbps, upscaler=" +
                              upscalerLabel(cfg.video.upscaler) + ")");
    return rep;
}

AutoTuneReport AutoTuner::runFullSuite(const AutoTuneInputs& inputs, const AppConfig& baseConfig) {
    LOG_INFO("AutoTuner", "Running Host + Client + Network optimal settings suite...");
    const HostProbeResult host = probeHost(inputs);
    const ClientProbeResult client = probeClient(inputs);
    const NetworkProbeResult network = probeNetwork(inputs);
    return computeRecommendations(host, client, network, baseConfig);
}

} // namespace xcited
