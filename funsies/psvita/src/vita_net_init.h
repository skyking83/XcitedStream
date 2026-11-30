#pragma once

#include <string>
#include <cstdint>

namespace xcited::vita {

// Initializes Sony SceSysmodule NET/SSL/HTTP + SceNet + SceNetCtl + libcurl once.
bool initNetwork();
void shutdownNetwork();

// Returns the Vita's local Wi-Fi IPv4 address (e.g. "192.168.1.42"), or empty if offline.
std::string getLocalIpv4();

// Returns true if Wi-Fi is connected and has an IPv4 address.
bool isNetworkConnected();

// Returns live PS Vita Wi-Fi signal strength (0..100%), or -1 if unavailable.
int getWifiRssiPercent();

// Ensures ux0:data/XcitedStream exists.
void ensureDataDir();

} // namespace xcited::vita
