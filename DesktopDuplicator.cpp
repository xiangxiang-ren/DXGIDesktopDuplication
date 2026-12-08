#include "DesktopDuplicator.h"
#include "LosslessCodec.h"
#include "VideoCodec.h"
#include "UdpStreamer.h"
#include <algorithm>
#include <array>
#include <cstring>
#include <iomanip>
#include <iostream>
#include <memory>
#include <vector>

extern "C" {
#include <libavutil/time.h>
}

using Microsoft::WRL::ComPtr;

namespace {

class DesktopDamage {
public:
    bool Collect(IDXGIOutputDuplication& duplication, UINT metadataBytes, int width, int height) {
        const size_t cols = (width + Tile - 1) / Tile;
        const size_t rows = (height + Tile - 1) / Tile;
        m_Tiles.assign(cols * rows, false);
        m_Areas.clear();
        if (!metadataBytes) return false;
        m_Dirty.resize(metadataBytes / sizeof(RECT) + 1);
        m_Moved.resize(metadataBytes / sizeof(DXGI_OUTDUPL_MOVE_RECT) + 1);
        UINT dirtyBytes = 0;
        UINT moveBytes = 0;
        if (FAILED(duplication.GetFrameDirtyRects(static_cast<UINT>(m_Dirty.size() * sizeof(RECT)),
                m_Dirty.data(), &dirtyBytes)) ||
            FAILED(duplication.GetFrameMoveRects(static_cast<UINT>(m_Moved.size() * sizeof(DXGI_OUTDUPL_MOVE_RECT)),
                m_Moved.data(), &moveBytes))) return false;

        const auto mark = [&](const RECT& area) {
            const LONG left = (std::max)(0L, area.left);
            const LONG top = (std::max)(0L, area.top);
            const LONG right = (std::min)(static_cast<LONG>(width), area.right);
            const LONG bottom = (std::min)(static_cast<LONG>(height), area.bottom);
            if (right <= left || bottom <= top) return;
            for (size_t y = top / Tile; y <= (bottom - 1) / Tile; ++y) {
                for (size_t x = left / Tile; x <= (right - 1) / Tile; ++x) m_Tiles[y * cols + x] = true;
            }
        };
        for (size_t i = 0; i < dirtyBytes / sizeof(RECT); ++i) mark(m_Dirty[i]);
        // Send the destination pixels for moves until the wire format supports copy commands.
        for (size_t i = 0; i < moveBytes / sizeof(DXGI_OUTDUPL_MOVE_RECT); ++i) mark(m_Moved[i].DestinationRect);

        for (size_t y = 0; y < rows; ++y) {
            for (size_t x = 0; x < cols;) {
                if (!m_Tiles[y * cols + x]) { ++x; continue; }
                const size_t begin = x++;
                while (x < cols && m_Tiles[y * cols + x]) ++x;
                m_Areas.push_back({static_cast<LONG>(begin * Tile), static_cast<LONG>(y * Tile),
                    (std::min)(static_cast<LONG>(x * Tile), static_cast<LONG>(width)),
                    (std::min)(static_cast<LONG>((y + 1) * Tile), static_cast<LONG>(height))});
            }
        }
        return !m_Areas.empty();
    }

    std::span<const RECT> ChangedPixels(const D3D11_MAPPED_SUBRESOURCE& mapped, int width,
        int height, bool snapshot, std::span<const RECT> copiedAreas) {
        const size_t pitch = static_cast<size_t>(width) * 4;
        const auto* pixels = static_cast<const uint8_t*>(mapped.pData);
        if (snapshot) {
            m_Previous.resize(pitch * height);
            for (int y = 0; y < height; ++y) {
                std::memcpy(m_Previous.data() + y * pitch, pixels + static_cast<size_t>(y) * mapped.RowPitch, pitch);
            }
            return copiedAreas;
        }

        m_Changed.clear();
        for (const RECT& strip : copiedAreas) {
            for (LONG top = strip.top; top < strip.bottom; top += Tile) {
                const LONG bottom = (std::min)(top + Tile, strip.bottom);
                bool open = false;
                for (LONG x = strip.left; x < strip.right; x += Tile) {
                    const LONG right = (std::min)(x + Tile, strip.right);
                    const size_t rowBytes = static_cast<size_t>(right - x) * 4;
                    const auto sourceRow = [&](LONG y) { return pixels + static_cast<size_t>(y) * mapped.RowPitch + x * 4; };
                    const auto cacheRow = [&](LONG y) { return m_Previous.data() + static_cast<size_t>(y) * pitch + x * 4; };
                    bool changed = false;
                    for (LONG y = top; y < bottom && !changed; ++y) {
                        changed = std::memcmp(sourceRow(y), cacheRow(y), rowBytes) != 0;
                    }
                    if (!changed) {
                        open = false;
                        continue;
                    }
                    for (LONG y = top; y < bottom; ++y) {
                        std::memcpy(cacheRow(y), sourceRow(y), rowBytes);
                    }
                    if (open) m_Changed.back().right = right;
                    else m_Changed.push_back({x, top, right, bottom});
                    open = true;
                }
            }
        }
        return m_Changed;
    }

    std::span<const RECT> Areas() const { return m_Areas; }

private:
    static constexpr LONG Tile = 128;
    std::vector<RECT> m_Dirty;
    std::vector<DXGI_OUTDUPL_MOVE_RECT> m_Moved;
    std::vector<bool> m_Tiles;
    std::vector<RECT> m_Areas;
    std::vector<RECT> m_Changed;
    std::vector<uint8_t> m_Previous;
};

class DesktopPointer {
public:
    void Update(IDXGIOutputDuplication& duplication, const DXGI_OUTDUPL_FRAME_INFO& frame) {
        if (frame.LastMouseUpdateTime.QuadPart) {
            m_Position = frame.PointerPosition.Position;
            m_Visible = frame.PointerPosition.Visible != FALSE;
        }
        if (frame.PointerShapeBufferSize) {
            m_Shape.resize(frame.PointerShapeBufferSize);
            UINT required = 0;
            if (FAILED(duplication.GetFramePointerShape(static_cast<UINT>(m_Shape.size()),
                m_Shape.data(), &required, &m_Info))) {
                m_Shape.clear();
            }
        }
    }

    bool Visible() const { return m_Visible && !m_Shape.empty(); }

    RemotePointer Position(int width, int height) const {
        if (!m_Visible || width <= 1 || height <= 1) return {};
        const LONG x = m_Position.x + m_Info.HotSpot.x;
        const LONG y = m_Position.y + m_Info.HotSpot.y;
        if (x < 0 || y < 0 || x >= width || y >= height) return {};
        return { static_cast<uint16_t>(MulDiv(x, 65535, width - 1)),
            static_cast<uint16_t>(MulDiv(y, 65535, height - 1)), 1 };
    }

    void Draw(const D3D11_MAPPED_SUBRESOURCE& mapped, int width, int height) {
        m_Dirty = {};
        if (!Visible()) return;

        const bool mono = m_Info.Type == DXGI_OUTDUPL_POINTER_SHAPE_TYPE_MONOCHROME;
        const bool masked = m_Info.Type == DXGI_OUTDUPL_POINTER_SHAPE_TYPE_MASKED_COLOR;
        if (!mono && !masked && m_Info.Type != DXGI_OUTDUPL_POINTER_SHAPE_TYPE_COLOR) return;
        const int pointerHeight = static_cast<int>(mono ? m_Info.Height / 2 : m_Info.Height);
        const size_t requiredPitch = mono ? (static_cast<size_t>(m_Info.Width) + 7) / 8
            : static_cast<size_t>(m_Info.Width) * 4;
        if (requiredPitch > m_Info.Pitch || static_cast<size_t>(m_Info.Pitch) * m_Info.Height > m_Shape.size()) return;

        const LONG x0 = (std::max)(0L, m_Position.x);
        const LONG y0 = (std::max)(0L, m_Position.y);
        const LONG x1 = (std::min)(static_cast<LONG>(width), m_Position.x + static_cast<LONG>(m_Info.Width));
        const LONG y1 = (std::min)(static_cast<LONG>(height), m_Position.y + pointerHeight);
        if (x0 >= x1 || y0 >= y1) return;

        const size_t rowBytes = static_cast<size_t>(x1 - x0) * 4;
        m_Saved.resize(rowBytes * (y1 - y0));
        m_Dirty = { x0, y0, x1, y1 };
        auto* destination = static_cast<uint8_t*>(mapped.pData);
        for (LONG y = y0; y < y1; ++y) {
            uint8_t* row = destination + static_cast<size_t>(y) * mapped.RowPitch + x0 * 4;
            std::memcpy(m_Saved.data() + (y - y0) * rowBytes, row, rowBytes);
            const auto* sprite = m_Shape.data() + static_cast<size_t>(y - m_Position.y) * m_Info.Pitch;
            for (LONG x = x0; x < x1; ++x) {
                auto* pixel = row + (x - x0) * 4;
                const auto sourceX = static_cast<size_t>(x - m_Position.x);
                if (mono) {
                    const unsigned bit = 0x80 >> (sourceX % 8);
                    const auto andMask = static_cast<uint8_t>((sprite[sourceX / 8] & bit) ? 255 : 0);
                    const auto xorMask = static_cast<uint8_t>(
                        (sprite[static_cast<size_t>(pointerHeight) * m_Info.Pitch + sourceX / 8] & bit) ? 255 : 0);
                    for (int channel = 0; channel < 3; ++channel) {
                        pixel[channel] = (pixel[channel] & andMask) ^ xorMask;
                    }
                }
                else {
                    const auto* source = sprite + sourceX * 4;
                    const unsigned alpha = source[3];
                    for (int channel = 0; channel < 3; ++channel) {
                        pixel[channel] = masked
                            ? (alpha ? static_cast<uint8_t>(pixel[channel] ^ source[channel]) : source[channel])
                            : static_cast<uint8_t>((source[channel] * alpha + pixel[channel] * (255 - alpha) + 127) / 255);
                    }
                }
            }
        }
    }

    void Restore(const D3D11_MAPPED_SUBRESOURCE& mapped) const {
        const size_t rowBytes = static_cast<size_t>(m_Dirty.right - m_Dirty.left) * 4;
        auto* destination = static_cast<uint8_t*>(mapped.pData);
        for (LONG y = m_Dirty.top; y < m_Dirty.bottom; ++y) {
            auto* row = destination + static_cast<size_t>(y) * mapped.RowPitch + m_Dirty.left * 4;
            std::memcpy(row, m_Saved.data() + (y - m_Dirty.top) * rowBytes, rowBytes);
        }
    }

private:
    POINT m_Position{};
    DXGI_OUTDUPL_POINTER_SHAPE_INFO m_Info{};
    std::vector<uint8_t> m_Shape;
    std::vector<uint8_t> m_Saved;
    RECT m_Dirty{};
    bool m_Visible = false;
};

} // namespace

bool DesktopDuplicator::Initialize() {
    D3D_FEATURE_LEVEL featureLevel;
    HRESULT hr = D3D11CreateDevice(
        nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0,
        nullptr, 0, D3D11_SDK_VERSION,
        &m_Device, &featureLevel, &m_Context
    );
    if (FAILED(hr)) return false;

    ComPtr<IDXGIDevice> dxgiDevice;
    m_Device.As(&dxgiDevice);

    ComPtr<IDXGIAdapter> adapter;
    dxgiDevice->GetAdapter(&adapter);

    ComPtr<IDXGIOutput> output;
    adapter->EnumOutputs(0, &output);

    DXGI_OUTPUT_DESC outputDesc{};
    if (!output || FAILED(output->GetDesc(&outputDesc))) return false;
    m_DesktopBounds = outputDesc.DesktopCoordinates;

    ComPtr<IDXGIOutput1> output1;
    output.As(&output1);

    hr = output1->DuplicateOutput(m_Device.Get(), &m_Duplication);
    if (FAILED(hr)) return false;

    DXGI_OUTDUPL_DESC desc;
    m_Duplication->GetDesc(&desc);
    m_Width = desc.ModeDesc.Width;
    m_Height = desc.ModeDesc.Height;

    return true; // 发送端不需要建窗口
}

void DesktopDuplicator::Reinitialize() {
    m_Duplication.Reset();
    for (int i = 0; i < 5; ++i) {
        if (Initialize()) return;
        Sleep(100);
    }
}

void DesktopDuplicator::CaptureLoop(UdpStreamer& streamer, const EncoderSettings& defaults,
    int defaultFpsLimit, std::unique_ptr<VideoCodec> codec, std::stop_token stop) {
    if (!m_Duplication || !codec || !codec->CanEncode()) return;
    const auto freePacket = [](AVPacket* packet) { av_packet_free(&packet); };
    std::unique_ptr<AVPacket, decltype(freePacket)> packet(av_packet_alloc(), freePacket);
    if (!packet) return;

    const auto sendEncodedPacket = [&](int64_t captureUs) {
        streamer.SendFrame(packet->data, packet->size, {captureUs, av_gettime()});
        av_packet_unref(packet.get());
    };
    const auto pollEncoder = [&] {
        int64_t captureUs = 0;
        if (codec->ReceiveEncodedPacket(packet.get(), captureUs)) sendEncodedPacket(captureUs);
    };

    std::array<std::vector<int64_t>, 4> samples;
    for (auto& stage : samples) stage.reserve(120);
    int64_t lastReportUs = av_gettime_relative();

    ComPtr<ID3D11Texture2D> stagingTexture;
    D3D11_TEXTURE2D_DESC stagingDesc = {};
    stagingDesc.Width = m_Width;
    stagingDesc.Height = m_Height;
    stagingDesc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    stagingDesc.MipLevels = 1;
    stagingDesc.ArraySize = 1;
    stagingDesc.SampleDesc.Count = 1;
    stagingDesc.Usage = D3D11_USAGE_STAGING;
    stagingDesc.CPUAccessFlags = D3D11_CPU_ACCESS_READ | D3D11_CPU_ACCESS_WRITE;

    if (FAILED(m_Device->CreateTexture2D(&stagingDesc, nullptr, &stagingTexture))) {
        std::cerr << "[SENDER] Cannot create capture staging texture.\n";
        return;
    }

    std::cout << "[SENDER] Capture loop started.\n";

    auto active = defaults;
    int fpsLimit = defaultFpsLimit;
    ViewerOptions lastRequest{};
    bool requestApplied = true;
    bool officeMode = false;
    bool adaptiveMode = false;
    bool adaptiveVideo = false;
    bool losslessGray = false;
    int losslessWidth = 0;
    int losslessHeight = 0;
    int64_t lastLargeChangeUs = 0;
    constexpr int64_t SettleTimeUs = 700000;
    constexpr int64_t LargeAreaPercent = 35;
    bool officeHasBaseline = false;
    LosslessCodec lossless;
    DesktopDamage damage;
    std::vector<uint8_t> losslessPacket;
    std::unique_ptr<void, decltype(&CloseHandle)> frameTimer(CreateWaitableTimerExW(nullptr, nullptr,
        CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_MODIFY_STATE | SYNCHRONIZE), CloseHandle);
    int64_t nextCaptureUs = 0;
    bool hadViewer = false;
    bool hasStagingFrame = false;
    bool refreshFrame = false;
    DesktopPointer pointer;
    bool usedCursorLayer = false;
    while (!stop.stop_requested()) {
        if (!streamer.HasViewer()) {
            hadViewer = false;
            Sleep(10);
            continue;
        }
        const ViewerOptions request = streamer.HostOptions();
        if (request != lastRequest) {
            auto requested = defaults;
            const int requestedFpsLimit = request.fps ? request.fps : defaultFpsLimit;
            requested.fps = requestedFpsLimit ? requestedFpsLimit : defaults.fps;
            if (request.mode != HostDefault) {
                requested.grayscale = request.mode == LegacyTurbo || request.mode == AdaptiveGray;
            }
            if (request.bitrate) requested.bitrateMbps = request.bitrate;
            else if (request.mode == LegacyTurbo || request.mode == AdaptiveGray) requested.bitrateMbps = 2;

            constexpr int heights[] = { 0, 720, 1080, 1440 };
            const int maxHeight = request.resolution ? heights[request.resolution]
                : request.mode == LegacyTurbo ? 720 : 0;
            if (maxHeight || request.mode != HostDefault) {
                const double scale = maxHeight
                    ? (std::min)({1.0, (maxHeight * 16.0 / 9.0) / m_Width, static_cast<double>(maxHeight) / m_Height})
                    : 1.0;
                requested.width = static_cast<int>(m_Width * scale) & ~1;
                requested.height = static_cast<int>(m_Height * scale) & ~1;
            }
            const bool forceLossless = request.mode == LegacyOffice || request.mode == LosslessColor;
            const bool automatic = request.mode == AdaptiveColor || request.mode == AdaptiveGray;
            const int updateWidth = request.mode == LegacyOffice ? m_Width : requested.width;
            const int updateHeight = request.mode == LegacyOffice ? m_Height : requested.height;
            const bool canSendRegions = CanUseLosslessCanvas(updateWidth, updateHeight);
            const bool officeRequested = canSendRegions && (forceLossless || automatic);
            requestApplied = !forceLossless || canSendRegions;
            if (!requestApplied) {
                std::cerr << "[SENDER] Lossless mode requires a smaller output resolution.\n";
            }
            if (!forceLossless && requested != active) {
                codec.reset();
                codec = std::make_unique<VideoCodec>(requested);
                if (codec->CanEncode()) {
                    active = requested;
                    refreshFrame = hasStagingFrame;
                }
                else {
                    requestApplied = false;
                    codec = std::make_unique<VideoCodec>(active);
                    if (!codec->CanEncode()) return;
                    refreshFrame = hasStagingFrame;
                }
            }
            if (requestApplied) {
                if (officeMode != officeRequested || request.mode != lastRequest.mode ||
                    losslessWidth != updateWidth || losslessHeight != updateHeight) {
                    refreshFrame = hasStagingFrame;
                    codec->RequestKeyFrame();
                    officeHasBaseline = false;
                    adaptiveVideo = false;
                }
                officeMode = officeRequested;
                adaptiveMode = automatic && officeMode;
                losslessGray = requested.grayscale;
                losslessWidth = updateWidth;
                losslessHeight = updateHeight;
                fpsLimit = requestedFpsLimit;
                nextCaptureUs = 0;
            }
            lastRequest = request;
        }
        streamer.ReplyToViewer(request, requestApplied);
        const bool cursorLayer = streamer.UsesCursorLayer();
        if (!hadViewer || usedCursorLayer != cursorLayer) {
            codec->RequestKeyFrame();
            refreshFrame = hasStagingFrame;
            if (cursorLayer) streamer.SendPointer(pointer.Position(m_Width, m_Height), true);
            hadViewer = true;
        }
        usedCursorLayer = cursorLayer;
        if (streamer.TakeKeyFrameRequest()) {
            codec->RequestKeyFrame();
            refreshFrame = hasStagingFrame;
        }
        const int64_t nowUs = av_gettime_relative();
        if (adaptiveVideo && nowUs - lastLargeChangeUs >= SettleTimeUs) {
            adaptiveVideo = false;
            officeHasBaseline = false;
            refreshFrame = hasStagingFrame;
            std::cout << "[SENDER] Adaptive mode: lossless updates.\n";
        }
        const bool videoActive = !officeMode || adaptiveVideo;
        if (videoActive) pollEncoder();
        for (int64_t remainingUs = nextCaptureUs - av_gettime_relative();
             remainingUs > 0 && !stop.stop_requested();
             remainingUs = nextCaptureUs - av_gettime_relative()) {
            // Hardware can complete the packet while waiting for the next capture slot.
            const int64_t waitUs = videoActive && codec->HasPendingEncodedFrames()
                ? (std::min)(remainingUs, int64_t{1000}) : remainingUs;
            LARGE_INTEGER dueTime;
            dueTime.QuadPart = -waitUs * 10;
            if (frameTimer && SetWaitableTimer(frameTimer.get(), &dueTime, 0, nullptr, nullptr, FALSE)) {
                WaitForSingleObject(frameTimer.get(), INFINITE);
            }
            else {
                av_usleep(static_cast<unsigned>(waitUs));
            }
            if (videoActive) pollEncoder();
        }
        if (stop.stop_requested()) break;

        DXGI_OUTDUPL_FRAME_INFO frameInfo = {};
        ComPtr<IDXGIResource> desktopResource;
        const bool reuseFrame = refreshFrame;
        refreshFrame = false;
        const HRESULT hr = reuseFrame ? S_OK : m_Duplication->AcquireNextFrame(0, &frameInfo, &desktopResource);

        if (hr == DXGI_ERROR_WAIT_TIMEOUT) {
            if (cursorLayer) streamer.SendPointer(pointer.Position(m_Width, m_Height), false);
            Sleep(1);
            continue;
        }
        if (hr == DXGI_ERROR_ACCESS_LOST) {
            std::cout << "[SENDER] Access lost, reinitializing...\n";
            Reinitialize();
            if (!m_Duplication || m_Width != stagingDesc.Width || m_Height != stagingDesc.Height ||
                FAILED(m_Device->CreateTexture2D(&stagingDesc, nullptr, stagingTexture.ReleaseAndGetAddressOf()))) {
                std::cerr << "[SENDER] Capture recovery failed. Restart the sender.\n";
                return;
            }
            hasStagingFrame = false;
            pointer = {};
            continue;
        }
        if (FAILED(hr)) continue;
        const int64_t captureTimeUs = av_gettime();
        if (!reuseFrame) pointer.Update(*m_Duplication.Get(), frameInfo);
        if (cursorLayer) streamer.SendPointer(pointer.Position(m_Width, m_Height), false);

        bool converted = false;
        int64_t readbackUs = 0;
        int64_t conversionUs = 0;
        const int64_t processingStartUs = av_gettime_relative();
        ComPtr<ID3D11Texture2D> acquiredTexture;
        const bool newFrame = !reuseFrame &&
            (!hasStagingFrame || frameInfo.LastPresentTime.QuadPart ||
                (!cursorLayer && frameInfo.LastMouseUpdateTime.QuadPart)) &&
            SUCCEEDED(desktopResource.As(&acquiredTexture));
        bool losslessEncoded = false;
        bool losslessSnapshot = false;
        if (officeMode && (reuseFrame || newFrame)) {
            const RECT full{0, 0, m_Width, m_Height};
            const bool snapshot = reuseFrame || !hasStagingFrame || !officeHasBaseline;
            const bool partialRead = !snapshot &&
                damage.Collect(*m_Duplication.Get(), frameInfo.TotalMetadataBufferSize, m_Width, m_Height);
            const std::span<const RECT> areas = partialRead ? damage.Areas() : std::span<const RECT>{&full, 1};
            if (newFrame) {
                if (!partialRead) {
                    m_Context->CopyResource(stagingTexture.Get(), acquiredTexture.Get());
                }
                else {
                    for (const RECT& area : areas) {
                        const D3D11_BOX box{static_cast<UINT>(area.left), static_cast<UINT>(area.top), 0,
                            static_cast<UINT>(area.right), static_cast<UINT>(area.bottom), 1};
                        m_Context->CopySubresourceRegion(stagingTexture.Get(), 0, box.left, box.top, 0,
                            acquiredTexture.Get(), 0, &box);
                    }
                }
                hasStagingFrame = true;
            }
            D3D11_MAPPED_SUBRESOURCE mapped{};
            bool unchanged = false;
            const bool composite = adaptiveVideo && !cursorLayer && pointer.Visible();
            if (SUCCEEDED(m_Context->Map(stagingTexture.Get(), 0,
                composite ? D3D11_MAP_READ_WRITE : D3D11_MAP_READ, 0, &mapped))) {
                const int64_t convertAt = av_gettime_relative();
                readbackUs = convertAt - processingStartUs;
                const auto changed = damage.ChangedPixels(mapped, m_Width, m_Height, snapshot, areas);
                unchanged = changed.empty();
                if (adaptiveMode && !snapshot) {
                    int64_t changedPixels = 0;
                    for (const RECT& area : changed) {
                        changedPixels += static_cast<int64_t>(area.right - area.left) * (area.bottom - area.top);
                    }
                    if (changedPixels * 100 >= static_cast<int64_t>(m_Width) * m_Height * LargeAreaPercent) {
                        lastLargeChangeUs = convertAt;
                        if (!adaptiveVideo) {
                            codec->RequestKeyFrame();
                            adaptiveVideo = true;
                            std::cout << "[SENDER] Adaptive mode: H.264 for large updates.\n";
                        }
                    }
                }

                if (adaptiveVideo && !unchanged) {
                    if (composite) pointer.Draw(mapped, m_Width, m_Height);
                    converted = codec->ConvertFrame(static_cast<const uint8_t*>(mapped.pData),
                        static_cast<int>(mapped.RowPitch));
                    if (composite) pointer.Restore(mapped);
                }
                else if (!unchanged) {
                    const bool valid = lossless.Encode(losslessWidth, losslessHeight, snapshot, changed,
                        static_cast<const uint8_t*>(mapped.pData), mapped.RowPitch, losslessPacket,
                        m_Width, m_Height, losslessGray);
                    losslessEncoded = valid && !losslessPacket.empty();
                    unchanged = valid && !losslessEncoded;
                    losslessSnapshot = snapshot;
                }
                conversionUs = av_gettime_relative() - convertAt;
                m_Context->Unmap(stagingTexture.Get(), 0);
            }
            if (converted || losslessEncoded) officeHasBaseline = true;
            else if (!unchanged) refreshFrame = hasStagingFrame;
        }
        else if (reuseFrame || newFrame) {
            const int64_t readbackStartUs = av_gettime_relative();
            if (newFrame) {
                m_Context->CopyResource(stagingTexture.Get(), acquiredTexture.Get());
                hasStagingFrame = true;
            }
            D3D11_MAPPED_SUBRESOURCE mapped = {};
            const bool composite = !cursorLayer && pointer.Visible();
            const auto access = composite ? D3D11_MAP_READ_WRITE : D3D11_MAP_READ;
            if (SUCCEEDED(m_Context->Map(stagingTexture.Get(), 0, access, 0, &mapped))) {
                const int64_t conversionStartUs = av_gettime_relative();
                readbackUs = conversionStartUs - readbackStartUs;
                if (composite) pointer.Draw(mapped, m_Width, m_Height);
                converted = codec->ConvertFrame(static_cast<const uint8_t*>(mapped.pData),
                    static_cast<int>(mapped.RowPitch));
                if (composite) pointer.Restore(mapped);
                conversionUs = av_gettime_relative() - conversionStartUs;
                m_Context->Unmap(stagingTexture.Get(), 0);
            }
        }
        acquiredTexture.Reset();
        desktopResource.Reset();
        if (!reuseFrame) m_Duplication->ReleaseFrame();
        if (reuseFrame || newFrame) {
            nextCaptureUs = processingStartUs + (fpsLimit > 0 ? (1000000 + fpsLimit - 1) / fpsLimit : 0);
        }
        if (losslessEncoded) {
            streamer.SendFrame(losslessPacket.data(), static_cast<int>(losslessPacket.size()),
                {reuseFrame ? 0 : captureTimeUs, av_gettime()});
            if (losslessSnapshot) std::cout << "[SENDER] Lossless desktop snapshot: " << losslessPacket.size()
                << " bytes." << std::endl;
            continue;
        }
        if (!converted) continue;

        const int64_t encodeStartUs = av_gettime_relative();
        int64_t encodedCaptureUs = 0;
        const bool packetReady = codec->Encode(packet.get(), reuseFrame ? 0 : captureTimeUs, encodedCaptureUs);
        const int64_t encodedUs = av_gettime_relative();
        if (packetReady) sendEncodedPacket(encodedCaptureUs);

        samples[0].push_back(readbackUs);
        samples[1].push_back(conversionUs);
        samples[2].push_back(encodedUs - encodeStartUs);
        samples[3].push_back(encodedUs - processingStartUs);
        if (encodedUs - lastReportUs >= 1000000) {
            constexpr const char* labels[] = { "Readback", "BGRA->YUV", "Encoder", "Total" };
            std::cout << "[SENDER] P50/P95 ms";
            for (size_t i = 0; i < samples.size(); ++i) {
                auto& stage = samples[i];
                std::sort(stage.begin(), stage.end());
                const auto percentile = [&stage](size_t percent) {
                    return stage[(stage.size() * percent + 99) / 100 - 1] / 1000.0;
                };
                std::cout << " | " << labels[i] << ' ' << std::fixed << std::setprecision(2)
                    << percentile(50) << '/' << percentile(95);
                stage.clear();
            }
            std::cout << std::endl;
            lastReportUs = encodedUs;
        }
    }
}
