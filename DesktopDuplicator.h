#pragma once
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <d3d11.h>
#include <dxgi1_2.h>
#include <wrl/client.h>
#include <memory>
#include <stop_token>

// 前置声明，避免循环包含
class UdpStreamer;
class VideoCodec;
struct EncoderSettings;

class DesktopDuplicator {
public:
    bool Initialize();
    void CaptureLoop(UdpStreamer& streamer, const EncoderSettings& defaults, int defaultFpsLimit,
        std::unique_ptr<VideoCodec> codec, std::stop_token stop = {});
    int Width() const { return m_Width; }
    int Height() const { return m_Height; }
    RECT DesktopBounds() const { return m_DesktopBounds; }

private:
    void Reinitialize();

    Microsoft::WRL::ComPtr<ID3D11Device> m_Device;
    Microsoft::WRL::ComPtr<ID3D11DeviceContext> m_Context;
    Microsoft::WRL::ComPtr<IDXGIOutputDuplication> m_Duplication;

    int m_Width = 0;
    int m_Height = 0;
    RECT m_DesktopBounds{};

};