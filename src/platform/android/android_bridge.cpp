#include "platform/android/android_bridge.h"
#include "core/logger.h"

#ifdef __ANDROID__

#include <android/native_window_jni.h>

#include <cstring>
#include <filesystem>
#include <mutex>
#include <vector>

namespace xcited {

namespace {

std::mutex g_bridgeMutex;
JavaVM* g_javaVm = nullptr;
jobject g_bridgeObj = nullptr;
jclass g_bridgeClass = nullptr;

jmethodID g_midHttpRequest = nullptr;
jmethodID g_midHttpDownload = nullptr;
jmethodID g_midOpenUrl = nullptr;
jmethodID g_midSetClipboard = nullptr;
jmethodID g_midProbeNetwork = nullptr;
jmethodID g_midTriggerRumble = nullptr;
jmethodID g_midTriggerHapticTick = nullptr;
jmethodID g_midInstallApk = nullptr;
jmethodID g_midSetStreamingPerfMode = nullptr;
jmethodID g_midCreateVideoSurface = nullptr;
jmethodID g_midUpdateVideoTexImage = nullptr;
jmethodID g_midDestroyVideoSurface = nullptr;

std::string g_filesDir = ".";
std::string g_cacheDir = ".";
std::string g_deviceSeed = "android-device";
std::string g_deviceModel = "Android";
uint32_t g_refreshHz = 60;
float g_density = 2.5f;

class ScopedJniEnv {
public:
    ScopedJniEnv() {
        JavaVM* vm = g_javaVm;
        if (!vm) return;
        const jint rc = vm->GetEnv(reinterpret_cast<void**>(&env_), JNI_VERSION_1_6);
        if (rc == JNI_EDETACHED) {
            if (vm->AttachCurrentThread(&env_, nullptr) == JNI_OK) {
                attached_ = true;
            } else {
                env_ = nullptr;
            }
        } else if (rc != JNI_OK) {
            env_ = nullptr;
        }
    }

    ~ScopedJniEnv() {
        if (attached_ && g_javaVm) {
            g_javaVm->DetachCurrentThread();
        }
    }

    JNIEnv* get() const { return env_; }
    explicit operator bool() const { return env_ != nullptr; }

private:
    JNIEnv* env_ = nullptr;
    bool attached_ = false;
};

std::string jstringToStdString(JNIEnv* env, jstring js) {
    if (!env || !js) return {};
    const char* utf = env->GetStringUTFChars(js, nullptr);
    if (!utf) return {};
    std::string out(utf);
    env->ReleaseStringUTFChars(js, utf);
    return out;
}

jobjectArray makeHeaderPairsArray(JNIEnv* env, const std::map<std::string, std::string>& headers) {
    jclass strCls = env->FindClass("java/lang/String");
    const jsize count = static_cast<jsize>(headers.size() * 2);
    jobjectArray arr = env->NewObjectArray(count, strCls, nullptr);
    jsize idx = 0;
    for (const auto& [k, v] : headers) {
        jstring jk = env->NewStringUTF(k.c_str());
        jstring jv = env->NewStringUTF(v.c_str());
        env->SetObjectArrayElement(arr, idx++, jk);
        env->SetObjectArrayElement(arr, idx++, jv);
        env->DeleteLocalRef(jk);
        env->DeleteLocalRef(jv);
    }
    env->DeleteLocalRef(strCls);
    return arr;
}

void clearExceptionIfAny(JNIEnv* env, const char* context) {
    if (env && env->ExceptionCheck()) {
        env->ExceptionDescribe();
        env->ExceptionClear();
        LOG_WARN("AndroidBridge", std::string("JNI exception cleared in ") + context);
    }
}

} // namespace

void androidBridgeInit(JNIEnv* env,
                       jobject bridgeObj,
                       const std::string& filesDir,
                       const std::string& cacheDir,
                       const std::string& deviceSeed,
                       const std::string& deviceModel,
                       uint32_t displayRefreshHz,
                       float displayDensity) {
    std::lock_guard<std::mutex> lock(g_bridgeMutex);
    if (!env || !bridgeObj) return;

    env->GetJavaVM(&g_javaVm);
    if (g_bridgeObj) {
        env->DeleteGlobalRef(g_bridgeObj);
        g_bridgeObj = nullptr;
    }
    if (g_bridgeClass) {
        env->DeleteGlobalRef(g_bridgeClass);
        g_bridgeClass = nullptr;
    }

    g_bridgeObj = env->NewGlobalRef(bridgeObj);
    jclass localCls = env->GetObjectClass(bridgeObj);
    g_bridgeClass = static_cast<jclass>(env->NewGlobalRef(localCls));
    env->DeleteLocalRef(localCls);

    g_midHttpRequest = env->GetMethodID(
        g_bridgeClass,
        "httpRequest",
        "(Ljava/lang/String;Ljava/lang/String;[B[Ljava/lang/String;IZ)[Ljava/lang/Object;");
    g_midHttpDownload = env->GetMethodID(
        g_bridgeClass,
        "httpDownloadToFile",
        "(Ljava/lang/String;Ljava/lang/String;[Ljava/lang/String;I)[Ljava/lang/Object;");
    g_midOpenUrl = env->GetMethodID(g_bridgeClass, "openUrl", "(Ljava/lang/String;)V");
    g_midSetClipboard = env->GetMethodID(g_bridgeClass, "setClipboardText", "(Ljava/lang/String;)V");
    g_midProbeNetwork = env->GetMethodID(g_bridgeClass, "probeNetwork", "()[Ljava/lang/Object;");
    g_midTriggerRumble = env->GetMethodID(g_bridgeClass, "triggerRumble", "(FFFF)V");
    g_midTriggerHapticTick = env->GetMethodID(g_bridgeClass, "triggerHapticTick", "(Z)V");
    g_midInstallApk = env->GetMethodID(g_bridgeClass, "installApk", "(Ljava/lang/String;)Z");
    g_midSetStreamingPerfMode = env->GetMethodID(g_bridgeClass, "setStreamingPerfMode", "(Z)V");
    g_midCreateVideoSurface = env->GetMethodID(g_bridgeClass, "createVideoSurface", "(I)Landroid/view/Surface;");
    g_midUpdateVideoTexImage = env->GetMethodID(g_bridgeClass, "updateVideoTexImage", "([F)Z");
    g_midDestroyVideoSurface = env->GetMethodID(g_bridgeClass, "destroyVideoSurface", "()V");
    clearExceptionIfAny(env, "androidBridgeInit");

    if (!filesDir.empty()) g_filesDir = filesDir;
    if (!cacheDir.empty()) g_cacheDir = cacheDir;
    if (!deviceSeed.empty()) g_deviceSeed = deviceSeed;
    if (!deviceModel.empty()) g_deviceModel = deviceModel;
    if (displayRefreshHz > 0) g_refreshHz = displayRefreshHz;
    if (displayDensity > 0.1f) g_density = displayDensity;
}

void androidBridgeShutdown() {
    std::lock_guard<std::mutex> lock(g_bridgeMutex);
    ScopedJniEnv jni;
    if (jni) {
        if (g_bridgeObj) {
            jni.get()->DeleteGlobalRef(g_bridgeObj);
            g_bridgeObj = nullptr;
        }
        if (g_bridgeClass) {
            jni.get()->DeleteGlobalRef(g_bridgeClass);
            g_bridgeClass = nullptr;
        }
    }
}

JavaVM* androidGetJavaVm() {
    return g_javaVm;
}

std::string androidGetFilesDir() {
    std::lock_guard<std::mutex> lock(g_bridgeMutex);
    return g_filesDir;
}

std::string androidGetCacheDir() {
    std::lock_guard<std::mutex> lock(g_bridgeMutex);
    return g_cacheDir;
}

std::string androidGetDeviceSeed() {
    std::lock_guard<std::mutex> lock(g_bridgeMutex);
    return g_deviceSeed;
}

std::string androidGetDeviceModel() {
    std::lock_guard<std::mutex> lock(g_bridgeMutex);
    return g_deviceModel;
}

uint32_t androidGetDisplayRefreshHz() {
    std::lock_guard<std::mutex> lock(g_bridgeMutex);
    return g_refreshHz;
}

float androidGetDisplayDensity() {
    std::lock_guard<std::mutex> lock(g_bridgeMutex);
    return g_density;
}

HttpResponse androidHttpRequest(
    const std::string& method,
    const std::string& url,
    const std::string& body,
    const std::map<std::string, std::string>& headers,
    uint32_t timeoutMs,
    bool followRedirects) {
    HttpResponse resp;
    ScopedJniEnv jni;
    if (!jni || !g_bridgeObj || !g_midHttpRequest) {
        resp.error = "Android HTTP bridge not initialized";
        return resp;
    }

    JNIEnv* env = jni.get();
    jstring jMethod = env->NewStringUTF(method.c_str());
    jstring jUrl = env->NewStringUTF(url.c_str());
    jbyteArray jBody = nullptr;
    if (!body.empty()) {
        jBody = env->NewByteArray(static_cast<jsize>(body.size()));
        env->SetByteArrayRegion(jBody, 0, static_cast<jsize>(body.size()),
                                reinterpret_cast<const jbyte*>(body.data()));
    }
    jobjectArray jHeaders = makeHeaderPairsArray(env, headers);

    auto resultObj = static_cast<jobjectArray>(env->CallObjectMethod(
        g_bridgeObj,
        g_midHttpRequest,
        jMethod,
        jUrl,
        jBody,
        jHeaders,
        static_cast<jint>(timeoutMs),
        static_cast<jboolean>(followRedirects ? JNI_TRUE : JNI_FALSE)));

    env->DeleteLocalRef(jMethod);
    env->DeleteLocalRef(jUrl);
    if (jBody) env->DeleteLocalRef(jBody);
    env->DeleteLocalRef(jHeaders);

    if (env->ExceptionCheck() || !resultObj || env->GetArrayLength(resultObj) < 3) {
        clearExceptionIfAny(env, "httpRequest");
        if (resultObj) env->DeleteLocalRef(resultObj);
        resp.error = "Android HTTP request failed";
        return resp;
    }

    // [0] Integer statusCode, [1] byte[] body, [2] String error
    jobject statusObj = env->GetObjectArrayElement(resultObj, 0);
    if (statusObj) {
        jclass intCls = env->FindClass("java/lang/Integer");
        jmethodID midIntVal = env->GetMethodID(intCls, "intValue", "()I");
        resp.statusCode = static_cast<int>(env->CallIntMethod(statusObj, midIntVal));
        env->DeleteLocalRef(intCls);
        env->DeleteLocalRef(statusObj);
    }

    auto bodyArr = static_cast<jbyteArray>(env->GetObjectArrayElement(resultObj, 1));
    if (bodyArr) {
        const jsize len = env->GetArrayLength(bodyArr);
        if (len > 0) {
            resp.body.resize(static_cast<size_t>(len));
            env->GetByteArrayRegion(bodyArr, 0, len, reinterpret_cast<jbyte*>(resp.body.data()));
        }
        env->DeleteLocalRef(bodyArr);
    }

    auto errStr = static_cast<jstring>(env->GetObjectArrayElement(resultObj, 2));
    if (errStr) {
        resp.error = jstringToStdString(env, errStr);
        env->DeleteLocalRef(errStr);
    }

    env->DeleteLocalRef(resultObj);
    clearExceptionIfAny(env, "httpRequest-parse");
    return resp;
}

HttpDownloadResult androidHttpDownload(
    const std::string& url,
    const std::string& destPath,
    const std::map<std::string, std::string>& headers,
    std::function<bool(uint64_t downloaded, uint64_t total)> progressCb,
    uint32_t timeoutMs) {
    HttpDownloadResult res;
    ScopedJniEnv jni;
    if (!jni || !g_bridgeObj || !g_midHttpDownload) {
        res.error = "Android HTTP download bridge not initialized";
        return res;
    }

    JNIEnv* env = jni.get();
    jstring jUrl = env->NewStringUTF(url.c_str());
    jstring jDest = env->NewStringUTF(destPath.c_str());
    jobjectArray jHeaders = makeHeaderPairsArray(env, headers);

    auto resultObj = static_cast<jobjectArray>(env->CallObjectMethod(
        g_bridgeObj,
        g_midHttpDownload,
        jUrl,
        jDest,
        jHeaders,
        static_cast<jint>(timeoutMs)));

    env->DeleteLocalRef(jUrl);
    env->DeleteLocalRef(jDest);
    env->DeleteLocalRef(jHeaders);

    if (env->ExceptionCheck() || !resultObj || env->GetArrayLength(resultObj) < 3) {
        clearExceptionIfAny(env, "httpDownloadToFile");
        if (resultObj) env->DeleteLocalRef(resultObj);
        res.error = "Android HTTP download failed";
        return res;
    }

    jobject statusObj = env->GetObjectArrayElement(resultObj, 0);
    if (statusObj) {
        jclass intCls = env->FindClass("java/lang/Integer");
        jmethodID midIntVal = env->GetMethodID(intCls, "intValue", "()I");
        res.statusCode = static_cast<int>(env->CallIntMethod(statusObj, midIntVal));
        env->DeleteLocalRef(intCls);
        env->DeleteLocalRef(statusObj);
    }

    jobject bytesObj = env->GetObjectArrayElement(resultObj, 1);
    if (bytesObj) {
        jclass longCls = env->FindClass("java/lang/Long");
        jmethodID midLongVal = env->GetMethodID(longCls, "longValue", "()J");
        res.bytesWritten = static_cast<uint64_t>(std::max<jlong>(0, env->CallLongMethod(bytesObj, midLongVal)));
        env->DeleteLocalRef(longCls);
        env->DeleteLocalRef(bytesObj);
    }

    auto errStr = static_cast<jstring>(env->GetObjectArrayElement(resultObj, 2));
    if (errStr) {
        res.error = jstringToStdString(env, errStr);
        env->DeleteLocalRef(errStr);
    }

    env->DeleteLocalRef(resultObj);
    if (progressCb && res.ok()) {
        progressCb(res.bytesWritten, res.bytesWritten);
    }
    return res;
}

void androidOpenUrl(const std::string& url) {
    if (url.empty()) return;
    ScopedJniEnv jni;
    if (!jni || !g_bridgeObj || !g_midOpenUrl) return;
    JNIEnv* env = jni.get();
    jstring jUrl = env->NewStringUTF(url.c_str());
    env->CallVoidMethod(g_bridgeObj, g_midOpenUrl, jUrl);
    env->DeleteLocalRef(jUrl);
    clearExceptionIfAny(env, "openUrl");
}

void androidSetClipboardText(const std::string& text) {
    ScopedJniEnv jni;
    if (!jni || !g_bridgeObj || !g_midSetClipboard) return;
    JNIEnv* env = jni.get();
    jstring jText = env->NewStringUTF(text.c_str());
    env->CallVoidMethod(g_bridgeObj, g_midSetClipboard, jText);
    env->DeleteLocalRef(jText);
    clearExceptionIfAny(env, "setClipboardText");
}

AndroidNetworkInfo androidProbeNetwork() {
    AndroidNetworkInfo info{};
    ScopedJniEnv jni;
    if (!jni || !g_bridgeObj || !g_midProbeNetwork) return info;
    JNIEnv* env = jni.get();
    auto arr = static_cast<jobjectArray>(env->CallObjectMethod(g_bridgeObj, g_midProbeNetwork));
    if (env->ExceptionCheck() || !arr || env->GetArrayLength(arr) < 5) {
        clearExceptionIfAny(env, "probeNetwork");
        if (arr) env->DeleteLocalRef(arr);
        return info;
    }

    auto nameStr = static_cast<jstring>(env->GetObjectArrayElement(arr, 0));
    if (nameStr) {
        info.adapterName = jstringToStdString(env, nameStr);
        env->DeleteLocalRef(nameStr);
    }

    jclass boolCls = env->FindClass("java/lang/Boolean");
    jmethodID midBool = env->GetMethodID(boolCls, "booleanValue", "()Z");
    jclass intCls = env->FindClass("java/lang/Integer");
    jmethodID midInt = env->GetMethodID(intCls, "intValue", "()I");

    jobject oWifi = env->GetObjectArrayElement(arr, 1);
    if (oWifi) { info.isWifi = (env->CallBooleanMethod(oWifi, midBool) == JNI_TRUE); env->DeleteLocalRef(oWifi); }
    jobject oEth = env->GetObjectArrayElement(arr, 2);
    if (oEth) { info.isEthernet = (env->CallBooleanMethod(oEth, midBool) == JNI_TRUE); env->DeleteLocalRef(oEth); }
    jobject oSpeed = env->GetObjectArrayElement(arr, 3);
    if (oSpeed) { info.linkSpeedMbps = static_cast<uint64_t>(std::max<jint>(0, env->CallIntMethod(oSpeed, midInt))); env->DeleteLocalRef(oSpeed); }
    jobject oRssi = env->GetObjectArrayElement(arr, 4);
    if (oRssi) { info.wifiSignalDbm = static_cast<int>(env->CallIntMethod(oRssi, midInt)); env->DeleteLocalRef(oRssi); }

    env->DeleteLocalRef(boolCls);
    env->DeleteLocalRef(intCls);
    env->DeleteLocalRef(arr);
    clearExceptionIfAny(env, "probeNetwork-parse");
    return info;
}

void androidTriggerRumble(float leftMotor, float rightMotor, float leftTrigger, float rightTrigger) {
    ScopedJniEnv jni;
    if (!jni || !g_bridgeObj || !g_midTriggerRumble) return;
    JNIEnv* env = jni.get();
    env->CallVoidMethod(g_bridgeObj, g_midTriggerRumble, leftMotor, rightMotor, leftTrigger, rightTrigger);
    clearExceptionIfAny(env, "triggerRumble");
}

void androidTriggerHapticTick(bool heavy) {
    ScopedJniEnv jni;
    if (!jni || !g_bridgeObj || !g_midTriggerHapticTick) return;
    JNIEnv* env = jni.get();
    env->CallVoidMethod(g_bridgeObj, g_midTriggerHapticTick, static_cast<jboolean>(heavy ? JNI_TRUE : JNI_FALSE));
    clearExceptionIfAny(env, "triggerHapticTick");
}

bool androidInstallApk(const std::string& apkPath) {
    if (apkPath.empty()) return false;
    ScopedJniEnv jni;
    if (!jni || !g_bridgeObj || !g_midInstallApk) return false;
    JNIEnv* env = jni.get();
    jstring jPath = env->NewStringUTF(apkPath.c_str());
    const jboolean ok = env->CallBooleanMethod(g_bridgeObj, g_midInstallApk, jPath);
    env->DeleteLocalRef(jPath);
    if (env->ExceptionCheck()) {
        clearExceptionIfAny(env, "installApk");
        return false;
    }
    return ok == JNI_TRUE;
}

void androidSetStreamingPerfMode(bool active) {
    ScopedJniEnv jni;
    if (!jni || !g_bridgeObj || !g_midSetStreamingPerfMode) return;
    JNIEnv* env = jni.get();
    env->CallVoidMethod(g_bridgeObj, g_midSetStreamingPerfMode, static_cast<jboolean>(active ? JNI_TRUE : JNI_FALSE));
    clearExceptionIfAny(env, "setStreamingPerfMode");
}

ANativeWindow* androidCreateVideoSurface(uint32_t oesTexId) {
    ScopedJniEnv jni;
    if (!jni || !g_bridgeObj || !g_midCreateVideoSurface) return nullptr;
    JNIEnv* env = jni.get();
    jobject surfaceObj = env->CallObjectMethod(g_bridgeObj, g_midCreateVideoSurface, static_cast<jint>(oesTexId));
    if (env->ExceptionCheck() || !surfaceObj) {
        clearExceptionIfAny(env, "createVideoSurface");
        if (surfaceObj) env->DeleteLocalRef(surfaceObj);
        return nullptr;
    }
    ANativeWindow* win = ANativeWindow_fromSurface(env, surfaceObj);
    env->DeleteLocalRef(surfaceObj);
    return win;
}

bool androidUpdateVideoTexImage(float outTransformMatrix[16]) {
    ScopedJniEnv jni;
    if (!jni || !g_bridgeObj || !g_midUpdateVideoTexImage) return false;
    JNIEnv* env = jni.get();
    jfloatArray matArr = env->NewFloatArray(16);
    const jboolean updated = env->CallBooleanMethod(g_bridgeObj, g_midUpdateVideoTexImage, matArr);
    const bool ok = !env->ExceptionCheck() && (updated == JNI_TRUE);
    if (ok && outTransformMatrix) {
        env->GetFloatArrayRegion(matArr, 0, 16, outTransformMatrix);
    }
    clearExceptionIfAny(env, "updateVideoTexImage");
    env->DeleteLocalRef(matArr);
    return ok;
}

void androidDestroyVideoSurface() {
    ScopedJniEnv jni;
    if (!jni || !g_bridgeObj || !g_midDestroyVideoSurface) return;
    JNIEnv* env = jni.get();
    env->CallVoidMethod(g_bridgeObj, g_midDestroyVideoSurface);
    clearExceptionIfAny(env, "destroyVideoSurface");
}

} // namespace xcited

#endif // __ANDROID__
