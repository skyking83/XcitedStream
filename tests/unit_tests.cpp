#include "core/types.h"
#include "core/config.h"
#include "core/logger.h"
#include "core/auto_tuner.h"
#include "core/auto_updater.h"
#include "auth/dpapi_vault.h"
#include "protocol/sdp_utils.h"
#include "protocol/input_packet.h"
#include "webrtc/h264_depacketizer.h"
#include "webrtc/xbox_rtcp_session.h"
#include "ui/qr_code.h"

#ifdef _WIN32
#include "video/d3d11_renderer.h"
#include "video/mf_decoder.h"
#include "capture/media_capture.h"
#include <windows.h>
#else
#include "platform/linux/vaapi_decoder.h"
#include "platform/linux/gl_renderer.h"
#endif

#include <algorithm>
#include <chrono>
#include <iostream>
#include <filesystem>
#include <fstream>
#include <cassert>
#include <cstring>
#include <cmath>

using namespace xcited;

namespace {

int gPassed = 0;
int gFailed = 0;

#define EXPECT_TRUE(cond) do { \
    if (!(cond)) { \
        std::cerr << "[FAIL] " << __FUNCTION__ << ":" << __LINE__ << " expected true: " #cond << "\n"; \
        ++gFailed; \
        return; \
    } \
} while (0)

#define EXPECT_EQ(a, b) do { \
    auto _a = (a); auto _b = (b); \
    if (!(_a == _b)) { \
        std::cerr << "[FAIL] " << __FUNCTION__ << ":" << __LINE__ << " expected " #a " == " #b << "\n"; \
        ++gFailed; \
        return; \
    } \
} while (0)

void testDpapiVault() {
    const std::string secret = R"({"refresh_token":"super_secret_token_12345","expires":999999})";
    std::vector<uint8_t> cipher;
    EXPECT_TRUE(DpapiVault::protect(secret, cipher));
    EXPECT_TRUE(!cipher.empty());

    std::string plain;
    EXPECT_TRUE(DpapiVault::unprotect(cipher, plain));
    EXPECT_EQ(plain, secret);

    auto tmpPath = (std::filesystem::temp_directory_path() / "xcited_vault_test.bin").string();
    EXPECT_TRUE(DpapiVault::saveSecret(tmpPath, secret));
    std::string loaded;
    EXPECT_TRUE(DpapiVault::loadSecret(tmpPath, loaded));
    EXPECT_EQ(loaded, secret);
    DpapiVault::deleteSecret(tmpPath);
    EXPECT_TRUE(!std::filesystem::exists(tmpPath));
    ++gPassed;
}

void testConfigRoundTripAndCli() {
    auto tmpPath = (std::filesystem::temp_directory_path() / "xcited_cfg_test.json").string();
    AppConfig cfg;
    cfg.video.resolution = ResolutionTier::Res1440p;
    cfg.video.maxBitrateKbps = 35000;
    cfg.video.upscaler = UpscalerMode::FidelityFXCAS;
    cfg.video.casSharpness = 0.72f;
    cfg.video.vibrance = 0.14f;
    cfg.video.contrastBoost = 0.08f;
    cfg.video.theaterAmbientGlow = true;
    cfg.audio.exclusiveMode = true;
    cfg.input.pollingRateHz = 125;

    EXPECT_TRUE(ConfigManager::save(cfg, tmpPath));
    AppConfig loaded = ConfigManager::load(tmpPath);
    EXPECT_EQ(loaded.video.resolution, ResolutionTier::Res1440p);
    EXPECT_EQ(loaded.video.maxBitrateKbps, 35000u);
    EXPECT_EQ(loaded.video.upscaler, UpscalerMode::FidelityFXCAS);
    EXPECT_TRUE(std::fabs(loaded.video.casSharpness - 0.72f) < 0.001f);
    EXPECT_TRUE(std::fabs(loaded.video.vibrance - 0.14f) < 0.001f);
    EXPECT_TRUE(std::fabs(loaded.video.contrastBoost - 0.08f) < 0.001f);
    EXPECT_EQ(loaded.video.theaterAmbientGlow, true);
    EXPECT_EQ(loaded.audio.exclusiveMode, true);
    std::filesystem::remove(tmpPath);

    char a0[] = "XcitedStream";
    char a1[] = "--connect-console";
    char a2[] = "FD0012345678";
    char a3[] = "--fullscreen";
    char* argv[] = {a0, a1, a2, a3};
    CliOptions cli = ConfigManager::parseCommandLine(4, argv);
    EXPECT_EQ(cli.connectConsoleId, std::string("FD0012345678"));
    EXPECT_EQ(cli.fullscreen, true);
    ++gPassed;
}

void testInputPacketBinaryLayout() {
    auto metaPkt = InputPacketBuilder::buildClientMetadata(7, 1234.5, 2);
    EXPECT_EQ(metaPkt.size(), 15u);
    uint16_t rtype = 0;
    uint32_t seq = 0;
    std::memcpy(&rtype, metaPkt.data(), 2);
    std::memcpy(&seq, metaPkt.data() + 2, 4);
    EXPECT_EQ(rtype, static_cast<uint16_t>(InputReportType::ClientMetadata));
    EXPECT_EQ(seq, 7u);
    EXPECT_EQ(metaPkt[14], 2u);

    GamepadState gp{};
    gp.index = 0;
    gp.connected = true;
    gp.a = true;
    gp.nexus = true;
    gp.rightShoulder = true;
    gp.leftThumbX = 1.0f;
    gp.leftThumbY = 0.5f;
    gp.rightTrigger = 1.0f;

    auto pkt = InputPacketBuilder::buildInputReport(42, 500.0, {}, {gp}, {}, {});
    EXPECT_EQ(pkt.size(), 38u);
    std::memcpy(&rtype, pkt.data(), 2);
    EXPECT_EQ(rtype, static_cast<uint16_t>(InputReportType::Gamepad));
    EXPECT_EQ(pkt[14], 1u);
    EXPECT_EQ(pkt[15], 0u);
    uint16_t btnMask = 0;
    std::memcpy(&btnMask, pkt.data() + 16, 2);
    EXPECT_EQ(btnMask, static_cast<uint16_t>(2 | 16 | 8192));
    uint16_t rt = 0;
    std::memcpy(&rt, pkt.data() + 28, 2);
    EXPECT_EQ(rt, 65535u);

    uint8_t vibBuf[13]{};
    vibBuf[0] = 128;
    vibBuf[3] = 0;
    vibBuf[4] = 80;
    vibBuf[5] = 40;
    vibBuf[6] = 60;
    vibBuf[7] = 20;
    vibBuf[8] = 0xE8; vibBuf[9] = 0x03;
    vibBuf[10] = 0x0A; vibBuf[11] = 0x00;
    vibBuf[12] = 2;
    auto vib = InputPacketBuilder::parseVibrationReport(vibBuf, sizeof(vibBuf));
    EXPECT_TRUE(vib.has_value());
    EXPECT_EQ(vib->durationMs, 1000u);
    EXPECT_TRUE(std::fabs(vib->leftMotor - 0.8f) < 0.01f);
    EXPECT_TRUE(std::fabs(vib->leftTrigger - 0.6f) < 0.01f);
    ++gPassed;
}

void testSdpAndTeredoUtils() {
    std::string sampleSdp =
        "v=0\r\n"
        "o=- 1 2 IN IP4 127.0.0.1\r\n"
        "s=-\r\n"
        "m=video 9 UDP/TLS/RTP/SAVPF 100 98 96\r\n"
        "c=IN IP4 0.0.0.0\r\n"
        "a=rtpmap:100 H264/90000\r\n"
        "a=fmtp:100 profile-level-id=42e032;packetization-mode=1\r\n"
        "a=rtpmap:98 H264/90000\r\n"
        "a=fmtp:98 profile-level-id=4d0032;packetization-mode=1\r\n"
        "a=rtpmap:96 H264/90000\r\n"
        "a=fmtp:96 profile-level-id=640032;packetization-mode=1\r\n"
        "m=audio 9 UDP/TLS/RTP/SAVPF 111\r\n"
        "c=IN IP4 0.0.0.0\r\n"
        "a=rtpmap:111 opus/48000/2\r\n"
        "a=fmtp:111 minptime=10;useinbandfec=1\r\n";

    VideoSettings vs;
    vs.codecProfile = CodecProfilePreference::H264High;
    vs.maxBitrateKbps = 30000;
    AudioSettings as;
    as.targetBitrateKbps = 128;

    std::string tuned = SdpUtils::tuneLocalOfferSdp(sampleSdp, vs, as);
    EXPECT_TRUE(tuned.find("b=AS:30000") != std::string::npos);
    EXPECT_TRUE(tuned.find("b=AS:128") != std::string::npos);
    EXPECT_TRUE(tuned.find("stereo=1") != std::string::npos);
    auto mVid = tuned.find("m=video ");
    auto lineEnd = tuned.find("\r\n", mVid);
    std::string mVidLine = tuned.substr(mVid, lineEnd - mVid);
    EXPECT_TRUE(mVidLine.find("SAVPF 96 ") != std::string::npos);

    auto teredo = SdpUtils::decodeTeredoIpv6("2001:0000:4136:e378:8000:63bf:3fff:fdd2");
    EXPECT_TRUE(teredo.has_value());
    EXPECT_EQ(teredo->ipv4, std::string("192.0.2.45"));
    EXPECT_EQ(teredo->port, 40000u);
    ++gPassed;
}

void testH264RtpDepacketizer() {
    H264RtpDepacketizer dep;
    dep.setLowLatencyMode(true, 1);

    std::vector<AssembledVideoFrame> emitted;
    dep.setFrameCallback([&](AssembledVideoFrame&& f) {
        emitted.push_back(std::move(f));
    });

    auto makeRtp = [](uint16_t seq, uint32_t ts, bool marker, const std::vector<uint8_t>& payload) {
        std::vector<uint8_t> p(12 + payload.size());
        p[0] = 0x80;
        p[1] = static_cast<uint8_t>((marker ? 0x80 : 0x00) | 96);
        p[2] = static_cast<uint8_t>((seq >> 8) & 0xFF);
        p[3] = static_cast<uint8_t>(seq & 0xFF);
        p[4] = static_cast<uint8_t>((ts >> 24) & 0xFF);
        p[5] = static_cast<uint8_t>((ts >> 16) & 0xFF);
        p[6] = static_cast<uint8_t>((ts >> 8) & 0xFF);
        p[7] = static_cast<uint8_t>(ts & 0xFF);
        std::memcpy(p.data() + 12, payload.data(), payload.size());
        return p;
    };

    std::vector<uint8_t> stapA = {
        24,
        0x00, 0x04,
        0x67, 0x64, 0x00, 0x28,
        0x00, 0x03,
        0x68, 0xEE, 0x3C
    };
    auto p1 = makeRtp(1, 90000, false, stapA);
    dep.pushRtpPacket(p1.data(), p1.size());

    std::vector<uint8_t> fuaStart = { 0x7C, 0x85, 0xAA, 0xBB };
    std::vector<uint8_t> fuaEnd   = { 0x7C, 0x45, 0xCC, 0xDD };
    auto p2 = makeRtp(2, 90000, false, fuaStart);
    auto p3 = makeRtp(3, 90000, true, fuaEnd);
    dep.pushRtpPacket(p2.data(), p2.size());
    dep.pushRtpPacket(p3.data(), p3.size());

    EXPECT_EQ(emitted.size(), 1u);
    EXPECT_TRUE(emitted[0].isKeyframe);
    EXPECT_TRUE(emitted[0].annexBData.size() >= 20u);
    EXPECT_EQ(emitted[0].annexBData[0], 0x00);
    EXPECT_EQ(emitted[0].annexBData[1], 0x00);
    EXPECT_EQ(emitted[0].annexBData[2], 0x00);
    EXPECT_EQ(emitted[0].annexBData[3], 0x01);

    // Test out-of-order FU-A reassembly (seq 10, 12(M), 11 -> must assemble cleanly in seq order 10, 11, 12)
    // Wait: marker on 12 arrives before 11, so push 10, 11 out-of-order (11 then 10 then 12(M))
    std::vector<uint8_t> oooStart = { 0x7C, 0x81, 0x11, 0x22 }; // non-IDR slice (type 1), Start
    std::vector<uint8_t> oooMid   = { 0x7C, 0x01, 0x33, 0x44 }; // Middle
    std::vector<uint8_t> oooEnd   = { 0x7C, 0x41, 0x55, 0x66 }; // End
    auto o1 = makeRtp(10, 91500, false, oooStart);
    auto o2 = makeRtp(11, 91500, false, oooMid);
    auto o3 = makeRtp(12, 91500, true,  oooEnd);
    dep.pushRtpPacket(o2.data(), o2.size()); // arrive 11 first
    dep.pushRtpPacket(o1.data(), o1.size()); // then 10
    dep.pushRtpPacket(o3.data(), o3.size()); // then 12 with marker

    EXPECT_EQ(emitted.size(), 2u);
    EXPECT_TRUE(!emitted[1].isKeyframe);
    const std::vector<uint8_t> expectedOoo = { 0x00, 0x00, 0x00, 0x01, 0x61, 0x11, 0x22, 0x33, 0x44, 0x55, 0x66 };
    EXPECT_EQ(emitted[1].annexBData.size(), expectedOoo.size());
    if (emitted[1].annexBData.size() == expectedOoo.size()) {
        EXPECT_TRUE(std::memcmp(emitted[1].annexBData.data(), expectedOoo.data(), expectedOoo.size()) == 0);
    }

    // High-throughput arena pool stress test: 300 frames x 40 packets (12,000 RTP packets, ~14 MB)
    uint64_t benchFrames = 0;
    size_t benchBytes = 0;
    H264RtpDepacketizer benchDep;
    benchDep.setLowLatencyMode(true, 1);
    benchDep.setFrameCallback([&](AssembledVideoFrame&& f) {
        ++benchFrames;
        benchBytes += f.annexBData.size();
    });
    std::vector<uint8_t> idrStart(1200, 0x5A);
    idrStart[0] = 0x7C; idrStart[1] = 0x85;
    std::vector<uint8_t> idrMid(1200, 0xA5);
    idrMid[0] = 0x7C; idrMid[1] = 0x05;
    std::vector<uint8_t> idrEnd(1200, 0x3C);
    idrEnd[0] = 0x7C; idrEnd[1] = 0x45;

    std::vector<uint8_t> pktStart(1200, 0x5A);
    pktStart[0] = 0x7C; pktStart[1] = 0x81;
    std::vector<uint8_t> pktMid(1200, 0xA5);
    pktMid[0] = 0x7C; pktMid[1] = 0x01;
    std::vector<uint8_t> pktEnd(1200, 0x3C);
    pktEnd[0] = 0x7C; pktEnd[1] = 0x41;

    uint16_t seq = 100;
    uint32_t ts = 180000;
    const auto t0 = std::chrono::steady_clock::now();
    for (int f = 0; f < 300; ++f) {
        for (int k = 0; k < 40; ++k) {
            const auto& pl = (f == 0)
                                 ? ((k == 0) ? idrStart : ((k == 39) ? idrEnd : idrMid))
                                 : ((k == 0) ? pktStart : ((k == 39) ? pktEnd : pktMid));
            auto rtp = makeRtp(seq++, ts, k == 39, pl);
            benchDep.pushRtpPacket(rtp.data(), rtp.size());
        }
        ts += 1500;
    }
    const double benchMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    const auto m = benchDep.getMetrics();
    EXPECT_EQ(benchFrames, 300u);
    EXPECT_EQ(m.packetsReceived, 12000u);
    EXPECT_EQ(m.packetsLost, 0u);
    EXPECT_TRUE(benchBytes > 14'000'000u);
    std::cout << "[BENCH] H264RtpDepacketizer arena pool: 12,000 RTP pkts (300 frames) in "
              << benchMs << " ms (" << (12000.0 / std::max(benchMs, 0.001)) << " kpps)\n";
    ++gPassed;
}

void testXboxRtcpNackFciPacking() {
    auto fcis1 = XboxRtcpSession::packNackFcis({100, 101, 103, 120});
    EXPECT_EQ(fcis1.size(), 2u);
    EXPECT_EQ(fcis1[0].first, 100u);
    EXPECT_EQ(fcis1[0].second, 0x0005u);
    EXPECT_EQ(fcis1[1].first, 120u);
    EXPECT_EQ(fcis1[1].second, 0x0000u);

    auto fcisWrap = XboxRtcpSession::packNackFcis({2, 65535, 0, 65534});
    EXPECT_EQ(fcisWrap.size(), 1u);
    EXPECT_EQ(fcisWrap[0].first, 65534u);
    EXPECT_EQ(fcisWrap[0].second, static_cast<uint16_t>((1u << 0) | (1u << 1) | (1u << 3)));

    XboxRtcpSession sess(35'000'000u, true);
    auto m = sess.getMetrics();
    EXPECT_EQ(m.targetBitrateBps, 35'000'000u);
    EXPECT_EQ(m.nacksSent, 0u);
    ++gPassed;
}

void testQrCodeEncoder() {
    QrMatrix qr = QrCode::encode("https://www.microsoft.com/link");
    EXPECT_TRUE(qr.valid());
    EXPECT_EQ(qr.size, 25); // Version 2 (30 bytes fits in V2-L 32 bytes capacity)
    // Verify top-left 7x7 finder pattern border & center
    EXPECT_TRUE(qr.get(0, 0));
    EXPECT_TRUE(qr.get(6, 0));
    EXPECT_TRUE(qr.get(3, 3));
    EXPECT_TRUE(!qr.get(1, 1));
    // Verify top-right & bottom-left finder centers
    EXPECT_TRUE(qr.get(qr.size - 4, 3));
    EXPECT_TRUE(qr.get(3, qr.size - 4));
    ++gPassed;
}

void testAutoTunerScenarios() {
    AppConfig base;

    // Scenario 1: Reference Workstation (Series X + Wired 1Gbps + RTX 4070 SUPER + 3440x1440@165Hz VRR + NVDEC)
    {
        HostProbeResult host{};
        host.consoleName = "Series X";
        host.consoleType = "XboxSeriesX";
        host.isSeriesConsole = true;
        host.outOfHomeWan = false;

        ClientProbeResult client{};
        client.gpuName = "NVIDIA GeForce RTX 4070 SUPER";
        client.isNvidiaRtx = true;
        client.hardwareNvdec = true;
        client.tearingSupported = true;
        client.displayWidth = 3440;
        client.displayHeight = 1440;
        client.displayRefreshHz = 165;
        client.isUltrawide = true;
        client.hasGameInput = true;

        NetworkProbeResult net{};
        net.isWiredEthernet = true;
        net.linkSpeedMbps = 1000;
        net.signalingRttMs = 12.0;
        net.signalingJitterMs = 0.8;
        net.probeSucceeded = true;

        auto rep = AutoTuner::computeRecommendations(host, client, net, base);
        EXPECT_TRUE(rep.completed);
        EXPECT_TRUE(rep.overallScore >= 95);
        EXPECT_EQ(rep.recommendedConfig.video.resolution, ResolutionTier::Res1440p);
        EXPECT_EQ(rep.recommendedConfig.video.maxBitrateKbps, 40000u);
        EXPECT_EQ(rep.recommendedConfig.video.upscaler, UpscalerMode::FidelityFXCAS);
        EXPECT_EQ(rep.recommendedConfig.video.allowTearing, true);
        EXPECT_EQ(rep.recommendedConfig.video.vsync, false);
        EXPECT_EQ(rep.recommendedConfig.video.enableRtcpNack, true);
        EXPECT_EQ(rep.recommendedConfig.input.unorderedInput, true);
    }

    // Scenario 2: Steam Deck OLED Handheld (1280x800@90Hz + Wi-Fi 6E + VA-API)
    {
        HostProbeResult host{};
        host.consoleName = "Series X";
        host.consoleType = "XboxSeriesX";
        host.isSeriesConsole = true;
        host.outOfHomeWan = false;

        ClientProbeResult client{};
        client.gpuName = "AMD Custom GPU 0932 (Van Gogh)";
        client.hardwareNvdec = true;
        client.isSteamDeck = true;
        client.steamDeckModel = "Steam Deck OLED";
        client.isDocked = false;
        client.isGameMode = true;
        client.displayWidth = 1280;
        client.displayHeight = 800;
        client.displayRefreshHz = 90;

        NetworkProbeResult net{};
        net.isWifi = true;
        net.linkSpeedMbps = 866;
        net.signalingRttMs = 14.0;
        net.signalingJitterMs = 1.2;
        net.probeSucceeded = true;

        auto rep = AutoTuner::computeRecommendations(host, client, net, base);
        EXPECT_EQ(rep.recommendedConfig.video.resolution, ResolutionTier::Res1080pHQ);
        EXPECT_EQ(rep.recommendedConfig.video.maxBitrateKbps, 30000u);
        EXPECT_EQ(rep.recommendedConfig.video.upscaler, UpscalerMode::FidelityFXCAS);
        EXPECT_EQ(rep.recommendedConfig.video.vsync, false);
    }

    // Scenario 3: Xbox One + RTX GPU upscaling 1080p -> 4K + High-Jitter WAN
    {
        HostProbeResult host{};
        host.consoleName = "LivingRoomOne";
        host.consoleType = "XboxOneX";
        host.isSeriesConsole = false;
        host.outOfHomeWan = true;

        ClientProbeResult client{};
        client.gpuName = "NVIDIA GeForce RTX 4070 SUPER";
        client.isNvidiaRtx = true;
        client.hardwareNvdec = true;
        client.tearingSupported = false;
        client.displayWidth = 3840;
        client.displayHeight = 2160;
        client.displayRefreshHz = 60;

        NetworkProbeResult net{};
        net.isWifi = true;
        net.linkSpeedMbps = 300;
        net.signalingRttMs = 45.0;
        net.signalingJitterMs = 12.0;
        net.probeSucceeded = true;

        auto rep = AutoTuner::computeRecommendations(host, client, net, base);
        EXPECT_EQ(rep.recommendedConfig.video.resolution, ResolutionTier::Res1080pHQ);
        EXPECT_EQ(rep.recommendedConfig.video.maxBitrateKbps, 15000u);
        EXPECT_EQ(rep.recommendedConfig.video.forceLowLatencyJitter, false);
        EXPECT_EQ(rep.recommendedConfig.video.jitterBufferMaxFrames, 3);
        EXPECT_EQ(rep.recommendedConfig.video.upscaler, UpscalerMode::NvidiaRtxVSR);
        EXPECT_EQ(rep.recommendedConfig.video.vsync, true);
    }

    // Scenario 4: Valve Steam Frame (Snapdragon 8 Gen 3 ARM64 + V4L2 M2M HW + Wi-Fi 7 + VR Theater)
    {
        HostProbeResult host{};
        host.consoleName = "Series X";
        host.consoleType = "XboxSeriesX";
        host.isSeriesConsole = true;
        host.outOfHomeWan = false;

        ClientProbeResult client{};
        client.gpuName = "zink Vulkan 1.3 (Turnip Adreno 750)";
        client.hardwareNvdec = true;
        client.isSteamFrame = true;
        client.isGameMode = true;
        client.displayWidth = 2560;
        client.displayHeight = 1440;
        client.displayRefreshHz = 120;

        NetworkProbeResult net{};
        net.isWifi = true;
        net.linkSpeedMbps = 1081;
        net.wifiSignalDbm = -33;
        net.signalingRttMs = 18.0;
        net.signalingJitterMs = 12.5; // Normal internet HTTPS signaling jitter must NOT downgrade local home LAN
        net.probeSucceeded = true;

        auto rep = AutoTuner::computeRecommendations(host, client, net, base);
        EXPECT_TRUE(rep.completed);
        EXPECT_TRUE(rep.overallScore >= 90);
        EXPECT_EQ(rep.recommendedConfig.video.resolution, ResolutionTier::Res1440p);
        EXPECT_EQ(rep.recommendedConfig.video.maxBitrateKbps, 35000u);
        EXPECT_EQ(rep.recommendedConfig.video.upscaler, UpscalerMode::FidelityFXCAS);
        EXPECT_EQ(rep.recommendedConfig.video.theaterAmbientGlow, true);
        EXPECT_TRUE(rep.recommendedConfig.video.vibrance > 0.10f);
        EXPECT_EQ(rep.recommendedConfig.video.allowTearing, true);
        EXPECT_EQ(rep.recommendedConfig.video.vsync, false);
        EXPECT_EQ(rep.summaryTier, std::string("Steam Frame Theater 1440p60"));
    }

    // Scenario 5: Valve Steam Frame (Software decode fallback -> 1080p HQ @ 30 Mbps)
    {
        HostProbeResult host{};
        host.consoleName = "Series X";
        host.consoleType = "XboxSeriesX";
        host.isSeriesConsole = true;
        host.outOfHomeWan = false;

        ClientProbeResult client{};
        client.gpuName = "zink Vulkan 1.3 (Turnip Adreno 750)";
        client.hardwareNvdec = false;
        client.isSteamFrame = true;
        client.isGameMode = true;
        client.displayWidth = 2560;
        client.displayHeight = 1440;
        client.displayRefreshHz = 120;

        NetworkProbeResult net{};
        net.isWifi = true;
        net.linkSpeedMbps = 1200;
        net.signalingRttMs = 12.0;
        net.signalingJitterMs = 1.0;
        net.probeSucceeded = true;

        auto rep = AutoTuner::computeRecommendations(host, client, net, base);
        EXPECT_EQ(rep.recommendedConfig.video.resolution, ResolutionTier::Res1080pHQ);
        EXPECT_EQ(rep.recommendedConfig.video.maxBitrateKbps, 30000u);
        EXPECT_EQ(rep.summaryTier, std::string("Steam Frame Theater 1080p HQ"));
    }

    ++gPassed;
}

void testPlatformVideoAndPngSmoke() {
#ifdef _WIN32
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);

    D3D11Renderer renderer;
    EXPECT_TRUE(renderer.init(nullptr, 1280, 720, true));
    EXPECT_TRUE(renderer.device() != nullptr);
    std::cout << "[INFO] D3D11 Adapter: " << renderer.adapterName()
              << " | TearingSupported: " << (renderer.tearingSupported() ? "yes" : "no") << "\n";

    MfH264Decoder dec;
    EXPECT_TRUE(dec.init(renderer.device(), 1920, 1080));
    std::cout << "[INFO] Media Foundation H.264 Hardware DXVA/NVDEC: "
              << (dec.isHardwareAccelerated() ? "ENABLED" : "software fallback") << "\n";
    dec.shutdown();
    renderer.shutdown();

    std::vector<uint8_t> bgra(16 * 16 * 4, 255);
    auto pngPath = (std::filesystem::temp_directory_path() / "xcited_smoke.png").string();
    EXPECT_TRUE(MediaCapture::savePngFromBGRA(pngPath, bgra.data(), 16, 16));
    EXPECT_TRUE(std::filesystem::exists(pngPath));
    EXPECT_TRUE(std::filesystem::file_size(pngPath) > 64);
    std::filesystem::remove(pngPath);

    CoUninitialize();
#else
    VaapiH264Decoder dec;
    EXPECT_TRUE(dec.init(1920, 1080));
    std::cout << "[INFO] Linux FFmpeg H.264 Decoder (" << dec.decoderDescription() << "): "
              << (dec.isHardwareAccelerated() ? "ENABLED" : "software fallback (headless)") << "\n";
    dec.shutdown();

    std::vector<uint8_t> rgba(16 * 16 * 4, 255);
    auto pngPath = (std::filesystem::temp_directory_path() / "xcited_smoke_linux.png").string();
    EXPECT_TRUE(GlRenderer::saveRgbaPng(pngPath, rgba.data(), 16, 16));
    EXPECT_TRUE(std::filesystem::exists(pngPath));
    EXPECT_TRUE(std::filesystem::file_size(pngPath) > 64);
    std::filesystem::remove(pngPath);
#endif
    ++gPassed;
}

void testAutoUpdaterManifestAndSha256() {
    const std::string manifest = R"({
      "version": "1.0.0",
      "tag": "latest",
      "commit": "abcdef1234567890abcdef1234567890abcdef12",
      "shortCommit": "abcdef1",
      "publishedAt": "2026-11-26T23:30:00Z",
      "windowsAsset": "XcitedStream-windows-x64.exe",
      "windowsSha256": "1111222233334444555566667777888899990000aaaabbbbccccddddeeeeffff",
      "linuxAsset": "XcitedStream-linux-x86_64.tar.gz",
      "linuxSha256": "ffffeeeeddddccccbbbbaaaa0000999988887777666655554444333322221111",
      "linuxAppImageAsset": "XcitedStream-linux-x86_64.AppImage",
      "linuxAppImageSha256": "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa",
      "linuxArm64Asset": "XcitedStream-linux-aarch64.tar.gz",
      "linuxArm64Sha256": "dddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddd",
      "linuxArm64AppImageAsset": "XcitedStream-linux-aarch64.AppImage",
      "linuxArm64AppImageSha256": "eeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeee",
      "macosArm64Asset": "XcitedStream-macos-arm64.tar.gz",
      "macosArm64Sha256": "bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb",
      "macosX64Asset": "XcitedStream-macos-x86_64.tar.gz",
      "macosX64Sha256": "cccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccc",
      "androidArm64Asset": "XcitedStream-android-arm64.apk",
      "androidArm64Sha256": "9999999999999999999999999999999999999999999999999999999999999999"
    })";

    UpdateInfo winInfo;
    EXPECT_TRUE(AutoUpdater::parseManifestJson(manifest, UpdateTarget::WindowsX64, winInfo));
    EXPECT_EQ(winInfo.shortCommit, std::string("abcdef1"));
    EXPECT_EQ(winInfo.assetName, std::string("XcitedStream-windows-x64.exe"));
    EXPECT_EQ(winInfo.expectedSha256, std::string("1111222233334444555566667777888899990000aaaabbbbccccddddeeeeffff"));

    UpdateInfo linInfo;
    EXPECT_TRUE(AutoUpdater::parseManifestJson(manifest, UpdateTarget::LinuxTarGz, linInfo));
    EXPECT_EQ(linInfo.assetName, std::string("XcitedStream-linux-x86_64.tar.gz"));
    EXPECT_EQ(linInfo.expectedSha256, std::string("ffffeeeeddddccccbbbbaaaa0000999988887777666655554444333322221111"));

    UpdateInfo appImgInfo;
    EXPECT_TRUE(AutoUpdater::parseManifestJson(manifest, UpdateTarget::LinuxAppImage, appImgInfo));
    EXPECT_EQ(appImgInfo.assetName, std::string("XcitedStream-linux-x86_64.AppImage"));
    EXPECT_EQ(appImgInfo.expectedSha256, std::string("aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa"));

    UpdateInfo linArmInfo;
    EXPECT_TRUE(AutoUpdater::parseManifestJson(manifest, UpdateTarget::LinuxArm64TarGz, linArmInfo));
    EXPECT_EQ(linArmInfo.assetName, std::string("XcitedStream-linux-aarch64.tar.gz"));
    EXPECT_EQ(linArmInfo.expectedSha256, std::string("dddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddd"));

    UpdateInfo appImgArmInfo;
    EXPECT_TRUE(AutoUpdater::parseManifestJson(manifest, UpdateTarget::LinuxArm64AppImage, appImgArmInfo));
    EXPECT_EQ(appImgArmInfo.assetName, std::string("XcitedStream-linux-aarch64.AppImage"));
    EXPECT_EQ(appImgArmInfo.expectedSha256, std::string("eeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeee"));

    UpdateInfo macArmInfo;
    EXPECT_TRUE(AutoUpdater::parseManifestJson(manifest, UpdateTarget::MacOsArm64, macArmInfo));
    EXPECT_EQ(macArmInfo.assetName, std::string("XcitedStream-macos-arm64.tar.gz"));
    EXPECT_EQ(macArmInfo.expectedSha256, std::string("bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb"));

    UpdateInfo macX64Info;
    EXPECT_TRUE(AutoUpdater::parseManifestJson(manifest, UpdateTarget::MacOsX64, macX64Info));
    EXPECT_EQ(macX64Info.assetName, std::string("XcitedStream-macos-x86_64.tar.gz"));
    EXPECT_EQ(macX64Info.expectedSha256, std::string("cccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccc"));

    UpdateInfo androidInfo;
    EXPECT_TRUE(AutoUpdater::parseManifestJson(manifest, UpdateTarget::AndroidArm64Apk, androidInfo));
    EXPECT_EQ(androidInfo.assetName, std::string("XcitedStream-android-arm64.apk"));
    EXPECT_EQ(androidInfo.expectedSha256, std::string("9999999999999999999999999999999999999999999999999999999999999999"));

    EXPECT_TRUE(!AutoUpdater::isDifferentCommit("abcdef1", "ABCDEF1234567890"));
    EXPECT_TRUE(AutoUpdater::isDifferentCommit("58b0a81", "abcdef1234567890"));
    EXPECT_TRUE(!AutoUpdater::isDifferentCommit("abcdef1", "latest"));
    EXPECT_TRUE(!AutoUpdater::isDifferentCommit("abcdef1", "main"));

    // Verify MbedTLS SHA-256 on known test vector ("abc")
    auto tmpFile = (std::filesystem::temp_directory_path() / "xcited_sha256_test.bin").string();
    {
        std::ofstream f(tmpFile, std::ios::binary | std::ios::trunc);
        f.write("abc", 3);
    }
    const std::string digest = AutoUpdater::computeFileSha256Hex(tmpFile);
    std::filesystem::remove(tmpFile);
    EXPECT_EQ(digest, std::string("ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad"));

    // Verify top-tier default flags & foldable/touch config round-trip in config.json
    auto tmpCfg = (std::filesystem::temp_directory_path() / "xcited_upd_cfg.json").string();
    AppConfig defaults;
    EXPECT_EQ(defaults.updates.autoCheck, true);
    EXPECT_EQ(defaults.updates.autoInstall, true);
    EXPECT_EQ(defaults.autoTuneOnStartup, true);
    EXPECT_EQ(defaults.enableFoldableTabletop, true);
    EXPECT_EQ(defaults.tabletopPreferCompanionWithGamepad, true);
    EXPECT_EQ(defaults.video.enableRtcpNack, true);
    EXPECT_EQ(defaults.video.forceLowLatencyJitter, true);
    EXPECT_EQ(defaults.input.unorderedInput, true);
    EXPECT_EQ(defaults.input.touchControlsMode, TouchControlsMode::Auto);
    EXPECT_EQ(defaults.input.touchControlsHaptics, true);

    AppConfig cfg;
    cfg.updates.autoCheck = true;
    cfg.updates.autoInstall = false;
    cfg.updates.repo = "skyking83/XcitedStream";
    cfg.autoTuneOnStartup = false;
    cfg.autoTuneHasRun = true;
    cfg.enableFoldableTabletop = false;
    cfg.input.touchControlsMode = TouchControlsMode::AlwaysOn;
    cfg.input.touchControlsOpacity = 0.75f;
    cfg.uiScaleMultiplier = 1.15f;
    EXPECT_TRUE(ConfigManager::save(cfg, tmpCfg));
    AppConfig loaded = ConfigManager::load(tmpCfg);
    std::filesystem::remove(tmpCfg);
    EXPECT_EQ(loaded.updates.autoCheck, true);
    EXPECT_EQ(loaded.updates.autoInstall, false);
    EXPECT_EQ(loaded.updates.repo, std::string("skyking83/XcitedStream"));
    EXPECT_EQ(loaded.autoTuneOnStartup, false);
    EXPECT_EQ(loaded.autoTuneHasRun, true);
    EXPECT_EQ(loaded.enableFoldableTabletop, false);
    EXPECT_EQ(loaded.input.touchControlsMode, TouchControlsMode::AlwaysOn);
    EXPECT_TRUE(std::fabs(loaded.input.touchControlsOpacity - 0.75f) < 0.001f);
    EXPECT_TRUE(std::fabs(loaded.uiScaleMultiplier - 1.15f) < 0.001f);

    ++gPassed;
}

} // namespace

int main() {
    Logger::instance().init((std::filesystem::temp_directory_path() / "xcited_tests.log").string());

    testDpapiVault();
    testConfigRoundTripAndCli();
    testInputPacketBinaryLayout();
    testSdpAndTeredoUtils();
    testH264RtpDepacketizer();
    testXboxRtcpNackFciPacking();
    testQrCodeEncoder();
    testAutoTunerScenarios();
    testAutoUpdaterManifestAndSha256();
    testPlatformVideoAndPngSmoke();

    std::cout << "========================================\n";
    std::cout << "XcitedStream Tests: " << gPassed << " passed, " << gFailed << " failed.\n";
    std::cout << "========================================\n";
    return gFailed == 0 ? 0 : 1;
}
