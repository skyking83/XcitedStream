#pragma once

#include <d3d11.h>
#include <wrl/client.h>
#include <cstdint>
#include <vector>
#include <string>

struct IMFTransform;
struct IMFDXGIDeviceManager;

namespace xcited {

struct DecodedFrame {
    Microsoft::WRL::ComPtr<ID3D11Texture2D> texture; // NV12 GPU texture (zero-copy!)
    Microsoft::WRL::ComPtr<IUnknown> sampleRef;      // Keeps MF IMFSample alive until GPU blit completes
    uint32_t subresourceIndex = 0;
    uint32_t width = 0;
    uint32_t height = 0;
    double decodeTimeMs = 0.0;
    bool hardwareDecoded = false;
    // Software fallback planes if hardware MFT unavailable
    std::vector<uint8_t> cpuNv12;
};

class MfH264Decoder {
public:
    MfH264Decoder();
    ~MfH264Decoder();

    bool init(ID3D11Device* d3dDevice, uint32_t initialWidth = 1920, uint32_t initialHeight = 1080);
    void shutdown();

    // Decodes an Annex-B H.264 access unit. Returns true when a decoded frame is ready.
    bool decode(const uint8_t* annexBData, size_t size, uint64_t timestamp100ns, DecodedFrame& outFrame);

    void flush();
    bool isHardwareAccelerated() const { return hardwareAccel_; }
    uint32_t width() const { return width_; }
    uint32_t height() const { return height_; }
    std::string lastError() const { return lastError_; }

private:
    bool configureTypes(uint32_t w, uint32_t h);
    bool drainOutput(DecodedFrame& outFrame, double decodeStartMs);

    Microsoft::WRL::ComPtr<ID3D11Device> d3dDevice_;
    Microsoft::WRL::ComPtr<IMFDXGIDeviceManager> dxgiManager_;
    Microsoft::WRL::ComPtr<IMFTransform> decoder_;
    UINT resetToken_ = 0;

    bool mfStarted_ = false;
    bool initialized_ = false;
    bool hardwareAccel_ = false;
    uint32_t width_ = 1920;
    uint32_t height_ = 1080;
    std::string lastError_;
};

} // namespace xcited
