#pragma once

#include "core/http_client.h"

#include <cstdint>
#include <functional>
#include <map>
#include <string>

#ifdef __ANDROID__
#include <android/native_window.h>
#include <jni.h>
#endif

namespace xcited {

struct AndroidNetworkInfo {
    std::string adapterName;
    bool isWifi = false;
    bool isEthernet = false;
    uint64_t linkSpeedMbps = 0;
    int wifiSignalDbm = 0;
};

#ifdef __ANDROID__
// Called once from Kotlin NativeBridge during Activity.onCreate()
void androidBridgeInit(JNIEnv* env,
                       jobject bridgeObj,
                       const std::string& filesDir,
                       const std::string& cacheDir,
                       const std::string& deviceSeed,
                       const std::string& deviceModel,
                       uint32_t displayRefreshHz,
                       float displayDensity);
void androidBridgeShutdown();
JavaVM* androidGetJavaVm();
#endif

std::string androidGetFilesDir();
std::string androidGetCacheDir();
std::string androidGetDeviceSeed();
std::string androidGetDeviceModel();
uint32_t androidGetDisplayRefreshHz();
float androidGetDisplayDensity();

HttpResponse androidHttpRequest(
    const std::string& method,
    const std::string& url,
    const std::string& body,
    const std::map<std::string, std::string>& headers,
    uint32_t timeoutMs,
    bool followRedirects);

HttpDownloadResult androidHttpDownload(
    const std::string& url,
    const std::string& destPath,
    const std::map<std::string, std::string>& headers,
    std::function<bool(uint64_t downloaded, uint64_t total)> progressCb,
    uint32_t timeoutMs);

void androidOpenUrl(const std::string& url);
void androidSetClipboardText(const std::string& text);
AndroidNetworkInfo androidProbeNetwork();

// Triggers haptic rumble on active physical controller (or phone vibrator fallback if enabled)
void androidTriggerRumble(float leftMotor, float rightMotor, float leftTrigger, float rightTrigger);
// Subtle phone haptic tick for virtual touch gamepad presses
void androidTriggerHapticTick(bool heavy);
// Launches Android's native PackageInstaller for a SHA-256-verified staged APK
bool androidInstallApk(const std::string& apkPath);
// Acquires/releases Android WIFI_MODE_FULL_LOW_LATENCY lock while actively streaming
void androidSetStreamingPerfMode(bool active);

#ifdef __ANDROID__
// Zero-copy SurfaceTexture <-> AMediaCodec bridge:
// Creates a Java SurfaceTexture bound to GL_TEXTURE_EXTERNAL_OES `oesTexId` and returns an ANativeWindow*
// owned by the caller (release with ANativeWindow_release + androidDestroyVideoSurface).
ANativeWindow* androidCreateVideoSurface(uint32_t oesTexId);
// Calls SurfaceTexture.updateTexImage() & fills 4x4 column-major transform matrix. Returns true if updated.
bool androidUpdateVideoTexImage(float outTransformMatrix[16]);
void androidDestroyVideoSurface();
#endif

} // namespace xcited
