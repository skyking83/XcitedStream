#pragma once

#include <psp2/kernel/threadmgr.h>

#include <functional>
#include <string>
#include <utility>

namespace xcited::vita {

// Native PS Vita thread wrapper using sceKernelCreateThread with a generous stack size.
// Avoids VitaSDK's static libpthread weak-symbol issue with std::thread AND avoids
// tiny 64 KB default pthread stacks overflowing during OpenSSL/libcurl TLS handshakes.
class VitaThread {
public:
    VitaThread() = default;
    ~VitaThread() { join(); }

    VitaThread(const VitaThread&) = delete;
    VitaThread& operator=(const VitaThread&) = delete;

    bool start(const char* name, std::function<void()> fn, int stackBytes = 1024 * 1024,
               int priority = 0x10000100, int cpuAffinityMask = 0) {
        join();
        if (!fn) return false;

        auto* ctx = new Context{std::move(fn)};
        thid_ = sceKernelCreateThread(name ? name : "XcitedWorker", &VitaThread::trampoline,
                                      priority, stackBytes, 0, cpuAffinityMask, nullptr);
        if (thid_ < 0) {
            delete ctx;
            thid_ = -1;
            return false;
        }
        Context* argPtr = ctx;
        const int rc = sceKernelStartThread(thid_, sizeof(argPtr), &argPtr);
        if (rc < 0) {
            sceKernelDeleteThread(thid_);
            thid_ = -1;
            delete ctx;
            return false;
        }
        return true;
    }

    bool joinable() const { return thid_ >= 0; }

    void join() {
        if (thid_ >= 0) {
            int stat = 0;
            sceKernelWaitThreadEnd(thid_, &stat, nullptr);
            sceKernelDeleteThread(thid_);
            thid_ = -1;
        }
    }

private:
    struct Context {
        std::function<void()> fn;
    };

    static int trampoline(SceSize args, void* argp) {
        if (args == sizeof(Context*) && argp) {
            Context* ctx = *static_cast<Context**>(argp);
            if (ctx) {
                if (ctx->fn) {
                    ctx->fn();
                }
                delete ctx;
            }
        }
        return sceKernelExitThread(0);
    }

    SceUID thid_ = -1;
};

} // namespace xcited::vita
