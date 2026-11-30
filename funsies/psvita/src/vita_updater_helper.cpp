#include <psp2/appmgr.h>
#include <psp2/io/dirent.h>
#include <psp2/io/fcntl.h>
#include <psp2/io/stat.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/threadmgr.h>
#include <psp2/promoterutil.h>
#include <psp2/sysmodule.h>

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>

namespace {

constexpr const char* kUpdatePkgDir = "ux0:data/XcitedStream/update_pkg";
constexpr const char* kCleanupFlag  = "ux0:data/XcitedStream/cleanup_updater.flag";
constexpr const char* kHelperLog    = "ux0:data/XcitedStream/updater_helper.log";
constexpr const char* kTargetTitle  = "XCIT00001";

struct SfoHeader {
    uint32_t magic;
    uint32_t version;
    uint32_t keyTableOffset;
    uint32_t dataTableOffset;
    uint32_t indexTableEntries;
};

struct SfoEntry {
    uint16_t keyOffset;
    uint16_t paramFmt;
    uint32_t paramLen;
    uint32_t paramMaxLen;
    uint32_t dataOffset;
};

void helperLog(const char* msg) {
    SceUID fd = sceIoOpen(kHelperLog, SCE_O_WRONLY | SCE_O_CREAT | SCE_O_APPEND, 0777);
    if (fd >= 0) {
        sceIoWrite(fd, msg, static_cast<SceSize>(std::strlen(msg)));
        sceIoWrite(fd, "\n", 1);
        sceIoClose(fd);
    }
}

void removeRecursive(const std::string& path) {
    SceUID dfd = sceIoDopen(path.c_str());
    if (dfd >= 0) {
        SceIoDirent ent{};
        while (sceIoDread(dfd, &ent) > 0) {
            if (std::strcmp(ent.d_name, ".") == 0 || std::strcmp(ent.d_name, "..") == 0) continue;
            const std::string child = path + "/" + ent.d_name;
            if (SCE_S_ISDIR(ent.d_stat.st_mode)) {
                removeRecursive(child);
            } else {
                sceIoRemove(child.c_str());
            }
        }
        sceIoDclose(dfd);
        sceIoRmdir(path.c_str());
    } else {
        sceIoRemove(path.c_str());
    }
}

bool verifyParamSfoTitleId(const char* sfoPath, const char* expectedTitleId) {
    FILE* f = std::fopen(sfoPath, "rb");
    if (!f) return false;

    SfoHeader hdr{};
    if (std::fread(&hdr, sizeof(hdr), 1, f) != 1 || hdr.magic != 0x46535000u || hdr.indexTableEntries > 128) {
        std::fclose(f);
        return false;
    }

    bool matched = false;
    for (uint32_t i = 0; i < hdr.indexTableEntries; ++i) {
        SfoEntry ent{};
        std::fseek(f, static_cast<long>(sizeof(SfoHeader) + i * sizeof(SfoEntry)), SEEK_SET);
        if (std::fread(&ent, sizeof(ent), 1, f) != 1) break;

        char key[64]{};
        std::fseek(f, static_cast<long>(hdr.keyTableOffset + ent.keyOffset), SEEK_SET);
        std::fread(key, 1, sizeof(key) - 1, f);
        if (std::strcmp(key, "TITLE_ID") == 0) {
            char val[32]{};
            const size_t n = (ent.paramLen < sizeof(val) - 1) ? ent.paramLen : (sizeof(val) - 1);
            std::fseek(f, static_cast<long>(hdr.dataTableOffset + ent.dataOffset), SEEK_SET);
            std::fread(val, 1, n, f);
            matched = (std::strcmp(val, expectedTitleId) == 0);
            break;
        }
    }
    std::fclose(f);
    return matched;
}

int promotePkgDir(const char* dir) {
    static uint32_t scepafArgp[] = { 0x400000u, 0xEA60u, 0x40000u, 0u, 0u };
    int pafResult = -1;
    SceSysmoduleOpt loadOpt{};
    loadOpt.flags = 0;
    loadOpt.result = &pafResult;

    int rc = sceSysmoduleLoadModuleInternalWithArg(
        SCE_SYSMODULE_INTERNAL_PAF, sizeof(scepafArgp), scepafArgp, &loadOpt);
    if (rc < 0) return rc;

    rc = sceSysmoduleLoadModuleInternal(SCE_SYSMODULE_INTERNAL_PROMOTER_UTIL);
    if (rc < 0) {
        SceSysmoduleOpt unloadOpt{};
        sceSysmoduleUnloadModuleInternalWithArg(SCE_SYSMODULE_INTERNAL_PAF, 0, nullptr, &unloadOpt);
        return rc;
    }

    rc = scePromoterUtilityInit();
    if (rc >= 0) {
        rc = scePromoterUtilityPromotePkgWithRif(dir, 1);
        scePromoterUtilityExit();
    }

    sceSysmoduleUnloadModuleInternal(SCE_SYSMODULE_INTERNAL_PROMOTER_UTIL);
    SceSysmoduleOpt unloadOpt{};
    sceSysmoduleUnloadModuleInternalWithArg(SCE_SYSMODULE_INTERNAL_PAF, 0, nullptr, &unloadOpt);
    return rc;
}

} // namespace

int main() {
    sceIoRemove(kHelperLog);
    helperLog("XcitedUpdater (XCITUPD01) started");

    // Close XCIT00001 so SceAppMgr unlocks ux0:app/XCIT00001 for ScePromoterUtil
    sceAppMgrDestroyOtherApp();
    sceKernelDelayThread(350 * 1000);

    const std::string sfoPath = std::string(kUpdatePkgDir) + "/sce_sys/param.sfo";
    if (!verifyParamSfoTitleId(sfoPath.c_str(), kTargetTitle)) {
        helperLog("param.sfo missing or TITLE_ID != XCIT00001; aborting promote");
    } else {
        helperLog("Promoting ux0:data/XcitedStream/update_pkg -> XCIT00001...");
        const int rc = promotePkgDir(kUpdatePkgDir);
        char buf[96];
        std::snprintf(buf, sizeof(buf), "scePromoterUtilityPromotePkgWithRif returned 0x%08X", static_cast<unsigned int>(rc));
        helperLog(buf);
        if (rc >= 0) {
            removeRecursive(kUpdatePkgDir);
            SceUID flag = sceIoOpen(kCleanupFlag, SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0777);
            if (flag >= 0) {
                sceIoWrite(flag, "1", 1);
                sceIoClose(flag);
            }
        }
    }

    helperLog("Relaunching XCIT00001...");
    char uri[] = "psgm:play?titleid=XCIT00001";
    sceAppMgrLaunchAppByUri(0xFFFFF, uri);
    sceKernelExitProcess(0);
    return 0;
}
