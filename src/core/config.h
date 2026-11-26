#pragma once

#include "core/types.h"
#include <string>

namespace xcited {

class ConfigManager {
public:
    static std::string getAppDataDir();
    static std::string getDefaultCaptureDir();
    static std::string getConfigPath();

    static AppConfig load(const std::string& path = getConfigPath());
    static bool save(const AppConfig& config, const std::string& path = getConfigPath());

    static CliOptions parseCommandLine(int argc, char** argv);
#ifdef _WIN32
    static CliOptions parseCommandLineW(const wchar_t* cmdLine);
#endif
};

} // namespace xcited
