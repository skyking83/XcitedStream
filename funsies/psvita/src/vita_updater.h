#pragma once

#include "vita_thread.h"

#include <atomic>
#include <cstdint>
#include <mutex>
#include <string>

namespace xcited::vita {

struct VitaUpdateStatus {
    bool checking = false;
    bool installing = false;
    bool updateAvailable = false;
    bool readyToReboot = false;
    float downloadPct = 0.0f;
    std::string localSha;
    std::string remoteSha;
    std::string downloadUrl;
    std::string expectedSha256;
    std::string message;
};

// Self-updating OTA client for PS Vita (checks vita-latest GitHub Release, verifies SHA-256,
// extracts updated eboot.bin & cacert.pem into ux0:app/XCIT00001/, and hot-reboots via sceAppMgrLoadExec).
class VitaSelfUpdater {
public:
    VitaSelfUpdater();
    ~VitaSelfUpdater();

    void checkForUpdateAsync();
    void installUpdateAsync();
    void rebootIntoNewVersion();

    VitaUpdateStatus status() const;

private:
    void runCheck();
    void runInstall();

    mutable std::mutex mutex_;
    VitaUpdateStatus status_{};
    VitaThread worker_;
};

} // namespace xcited::vita
