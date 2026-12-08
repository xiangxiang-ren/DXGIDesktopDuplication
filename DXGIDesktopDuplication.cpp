#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <commctrl.h>
#include <shellapi.h>

#pragma comment(lib, "comctl32.lib")
#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "advapi32.lib")
#include <iostream>
#include <string>
#include <string_view>
#include "DesktopDuplicator.h"
#include "LosslessCodec.h"
#include <cstring>
#include <deque>
#include "VideoCodec.h"
#include "UdpStreamer.h"
#include "ReceiverOverlay.h"
#include "RemoteInput.h"
#include <windowsx.h>
#include "resource.h"
#include <algorithm>
#include <charconv>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

extern "C" {
#include <libavutil/time.h>
}

namespace {

constexpr UINT FrameReady = WM_APP + 1;
constexpr UINT PointerReady = WM_APP + 2;

struct ReceiverWindow {
    UdpStreamer& streamer;
    VideoCodec& codec;
    AVPacket* packet;
    FILE* dumpFile;
    DecodedFrame frame;
    DecodedFrame pendingFrame;
    bool pendingVideoFrame = false;
    std::deque<LosslessUpdate> pendingRegions;
    size_t pendingRegionBytes = 0;
    bool losslessDisplayed = false;
    bool losslessGrayDisplayed = false;
    RemotePointer pointer;
    RemotePointer pendingPointer;
    bool pointerNotificationPending = false;
    ReceiverOverlay overlay;
    RemoteInputClient input;
    unsigned buttonMask = 0;
    std::mutex mutex;
    bool notificationPending = false;
    uint64_t totalFrames = 0;
    bool intelDecoded = false;
    uint64_t previousFrames = 0;
    std::vector<int64_t> latencySamples;
    std::wstring waitingTitle = L"正在等待画面";
    std::wstring lastMeasuredTiming;
    std::atomic<ULONGLONG> lastCompleteVideoPacket{};
    int64_t encodeUs = -1;
    int64_t transportUs = -1;
    int64_t decodeUs = -1;
    ULONGLONG lastUpdate = GetTickCount64();
    bool fullscreen = false;
    LONG_PTR windowedStyle = 0;
    WINDOWPLACEMENT windowedPlacement{ sizeof(WINDOWPLACEMENT) };
};

// Called with the receiver mutex held.
void PublishFrameStats(ReceiverWindow& state, const FrameTiming& timing, int64_t framePts,
    int64_t receivedUs, int64_t decodeUs, bool intelDecoded) {
    ++state.totalFrames;
    state.intelDecoded = intelDecoded;
    state.decodeUs = decodeUs;
    if (framePts != timing.captureTimeUs || framePts <= 0 ||
        timing.sendTimeUs < framePts || timing.sendTimeUs >= INT64_MAX / 4) return;

    state.encodeUs = timing.sendTimeUs - framePts;
    state.transportUs = -1;
    if (const auto clock = state.streamer.EstimateClock()) {
        const int64_t networkUs = receivedUs - (timing.sendTimeUs - clock->hostOffsetUs);
        if (networkUs >= -clock->roundTripUs / 2 - 1000 && networkUs <= 5000000) {
            state.transportUs = (std::max)(networkUs, int64_t{0});
            state.latencySamples.push_back(state.encodeUs + state.transportUs + decodeUs);
        }
    }
}

void NotifyFrameReady(HWND window, ReceiverWindow& state) {
    if (!state.notificationPending) {
        state.notificationPending = PostMessageW(window, FrameReady, 0, 0) != FALSE;
    }
}

void ReceiveVideo(std::stop_token stop, HWND window, ReceiverWindow& state) {
    DecodedFrame frame;
    std::vector<uint8_t> frameData;
    bool waitingForKeyFrame = true;
    bool regionalStream = false;
    int losslessWidth = 0;
    int losslessHeight = 0;
    LosslessCodec lossless;
    RemotePointer lastPointer{};
    while (!stop.stop_requested()) {
        FrameTiming timing{};
        const int size = state.streamer.ReceiveFrame(frameData, timing);
        if (size < 0) break;
        const RemotePointer pointer = state.streamer.ReceivedPointer();
        if (pointer != lastPointer) {
            std::lock_guard lock(state.mutex);
            state.pendingPointer = pointer;
            if (!state.pointerNotificationPending) {
                state.pointerNotificationPending = PostMessageW(window, PointerReady, 0, 0) != FALSE;
            }
            if (state.pointerNotificationPending) lastPointer = pointer;
        }
        if (state.streamer.TakeVideoLoss() && !waitingForKeyFrame) {
            if (!regionalStream) state.codec.ResetDecoder();
            waitingForKeyFrame = true;
        }
        if (waitingForKeyFrame) state.streamer.RequestKeyFrame();
        if (size == 0) continue;
        state.lastCompleteVideoPacket.store(GetTickCount64(), std::memory_order_relaxed);
        const int64_t receivedUs = av_gettime();
        const int64_t decodeStartUs = av_gettime_relative();
        if (IsLosslessUpdate(frameData)) {
            if (!regionalStream) waitingForKeyFrame = true;
            regionalStream = true;
            LosslessUpdate update;
            if (!lossless.Decode(frameData, update)) {
                waitingForKeyFrame = true;
                continue;
            }
            if (!update.snapshot && (waitingForKeyFrame || update.width != losslessWidth ||
                update.height != losslessHeight)) {
                waitingForKeyFrame = true;
                continue;
            }
            std::lock_guard lock(state.mutex);
            if (update.snapshot) {
                state.pendingRegions.clear();
                state.pendingRegionBytes = 0;
                losslessWidth = update.width;
                losslessHeight = update.height;
                waitingForKeyFrame = false;
            }
            if (state.pendingRegionBytes + update.pixels.size() > 32 * 1024 * 1024 ||
                state.pendingRegions.size() >= 24) {
                state.pendingRegions.clear();
                state.pendingRegionBytes = 0;
                waitingForKeyFrame = true;
                continue;
            }
            state.pendingVideoFrame = false;
            state.pendingRegionBytes += update.pixels.size();
            state.pendingRegions.push_back(std::move(update));
            PublishFrameStats(state, timing, timing.captureTimeUs, receivedUs,
                av_gettime_relative() - decodeStartUs, false);
            NotifyFrameReady(window, state);
            continue;
        }

        if (regionalStream) {
            state.codec.ResetDecoder();
            waitingForKeyFrame = true;
            regionalStream = false;
        }
        const bool keyFrame = IsH264StartFrame(frameData);
        if (waitingForKeyFrame && !keyFrame) continue;
        waitingForKeyFrame = false;

        if (av_new_packet(state.packet, size) < 0) continue;
        memcpy(state.packet->data, frameData.data(), size);
        state.packet->pts = timing.captureTimeUs;
        const DecodeResult decoded = state.codec.Decode(state.packet, frame, keyFrame);
        const int64_t framePts = frame.pts;
        const int64_t decodeUs = av_gettime_relative() - decodeStartUs;
        av_packet_unref(state.packet);

        if (decoded == DecodeResult::Error) {
            waitingForKeyFrame = true;
            state.codec.ResetDecoder();
            state.streamer.RequestKeyFrame();
        }
        if (decoded == DecodeResult::Frame) {
            std::lock_guard lock(state.mutex);
            PublishFrameStats(state, timing, framePts, receivedUs, decodeUs, state.codec.UsesIntelDecoder());
            state.pendingRegions.clear();
            state.pendingRegionBytes = 0;
            std::swap(state.pendingFrame, frame);
            state.pendingVideoFrame = true;
            NotifyFrameReady(window, state);
        }

        if (state.dumpFile) fwrite(frameData.data(), 1, size, state.dumpFile);
    }
}

void UpdateReceiverStats(ReceiverWindow& state) {
    const ULONGLONG now = GetTickCount64();
    const ULONGLONG elapsed = now - state.lastUpdate;
    if (elapsed < 1000) return;

    uint64_t totalFrames;
    bool intelDecoded;
    std::vector<int64_t> samples;
    int64_t encodeUs;
    int64_t transportUs;
    int64_t decodeUs;
    {
        std::lock_guard lock(state.mutex);
        totalFrames = state.totalFrames;
        intelDecoded = state.intelDecoded;
        samples.swap(state.latencySamples);
        encodeUs = state.encodeUs;
        transportUs = state.transportUs;
        decodeUs = state.decodeUs;
        state.encodeUs = -1;
        state.transportUs = -1;
        state.decodeUs = -1;
    }

    const uint64_t newFrames = totalFrames - state.previousFrames;
    state.previousFrames = totalFrames;
    state.lastUpdate = now;
    if (!totalFrames) {
        state.overlay.SetStats(state.waitingTitle);
        return;
    }

    if (!newFrames) {
        const ULONGLONG lastPacket = state.lastCompleteVideoPacket.load(std::memory_order_relaxed);
        const ULONGLONG current = GetTickCount64();
        const wchar_t* status = L"暂无新帧 · 保留上次读数";
        if (lastPacket && current - lastPacket < 1000) {
            status = L"已收到视频 · 等待解码";
        }
        else if (state.streamer.ExpectsHostHeartbeats() && !state.streamer.HasRecentHostTraffic()) {
            status = L"暂未收到远端数据";
        }
        const auto title = std::to_wstring(state.frame.width) + L" × " + std::to_wstring(state.frame.height);
        state.overlay.SetStats(title + (state.losslessDisplayed ? L"    无损 · 暂无更新\n" : L"    暂无新帧\n") +
            status + L"\n" +
            state.lastMeasuredTiming, state.frame.height);
        return;
    }

    const double fps = newFrames * 1000.0 / elapsed;
    wchar_t latency[120] = L"延迟 --";
    if (!samples.empty()) {
        std::sort(samples.begin(), samples.end());
        const auto percentile = [&samples](size_t percent) {
            return samples[(samples.size() * percent + 99) / 100 - 1] / 1000.0;
        };
        swprintf_s(latency, L"延迟 P50 %.1f / P95 %.1f ms", percentile(50), percentile(95));
    }

    const auto formatStage = [](int64_t microseconds) {
        wchar_t value[32]{};
        if (microseconds < 0) return std::wstring{ L"—" };
        swprintf_s(value, L"%.1f ms", microseconds / 1000.0);
        return std::wstring{ value };
    };
    const auto encode = formatStage(encodeUs);
    const auto transport = transportUs < 0 && encodeUs >= 0 && decodeUs >= 0
        ? std::wstring{ L"等待时钟校准" } : formatStage(transportUs);
    const auto decode = formatStage(decodeUs);

    const auto timing = std::wstring{latency} + L"\n编码  " + encode +
        L"\n网络  " + transport + L"\n解码  " + decode;
    if (!samples.empty() || state.lastMeasuredTiming.empty()) {
        state.lastMeasuredTiming = L"上次" + timing;
    }
    wchar_t title[96]{};
    swprintf_s(title, L"%d × %d    %.1f %ls", state.frame.width, state.frame.height,
        fps, state.losslessDisplayed ? (state.losslessGrayDisplayed ? L"次/秒 · 灰度无损" : L"次/秒 · 彩色无损")
                                    : intelDecoded ? L"FPS · QSV" : L"FPS · H.264");
    state.overlay.SetStats(std::wstring{title} + L"\n" + timing, state.frame.height);
}

void ToggleFullscreen(HWND window, ReceiverWindow& state) {
    constexpr UINT frameChanged = SWP_NOZORDER | SWP_NOOWNERZORDER | SWP_FRAMECHANGED;
    if (state.fullscreen) {
        SetWindowLongPtrW(window, GWL_STYLE, state.windowedStyle);
        SetWindowPlacement(window, &state.windowedPlacement);
        SetWindowPos(window, nullptr, 0, 0, 0, 0, frameChanged | SWP_NOMOVE | SWP_NOSIZE);
        state.fullscreen = false;
        return;
    }

    MONITORINFO monitor{ sizeof(MONITORINFO) };
    if (!GetMonitorInfoW(MonitorFromWindow(window, MONITOR_DEFAULTTONEAREST), &monitor) ||
        !GetWindowPlacement(window, &state.windowedPlacement)) return;

    state.windowedStyle = GetWindowLongPtrW(window, GWL_STYLE);
    // Clear maximized state before applying the monitor bounds. The saved
    // placement restores it when returning to windowed mode.
    if (IsZoomed(window)) ShowWindow(window, SW_RESTORE);
    SetWindowLongPtrW(window, GWL_STYLE, (state.windowedStyle & ~(WS_OVERLAPPEDWINDOW | WS_MAXIMIZE)) | WS_POPUP);
    const RECT& bounds = monitor.rcMonitor;
    SetWindowPos(window, nullptr, bounds.left, bounds.top,
        bounds.right - bounds.left, bounds.bottom - bounds.top, frameChanged);
    state.fullscreen = true;
}

RECT VideoRect(HWND window, const DecodedFrame& frame) {
    RECT client{};
    GetClientRect(window, &client);
    if (frame.width <= 0 || frame.height <= 0) return {};
    const double scale = (std::min)({1.0, static_cast<double>(client.right) / frame.width,
        static_cast<double>(client.bottom) / frame.height});
    const int width = static_cast<int>(frame.width * scale);
    const int height = static_cast<int>(frame.height * scale);
    const int x = (client.right - width) / 2;
    const int y = (client.bottom - height) / 2;
    return { x, y, x + width, y + height };
}

void ApplyLosslessUpdates(HWND window, DecodedFrame& frame, std::deque<LosslessUpdate>& updates) {
    bool redrawAll = false;
    for (auto& update : updates) {
        if (update.snapshot) {
            frame.width = update.width;
            frame.height = update.height;
            frame.pixels.swap(update.pixels);
            redrawAll = true;
            continue;
        }
        if (frame.width != update.width || frame.height != update.height) continue;

        const RECT video = VideoRect(window, frame);
        const int viewWidth = video.right - video.left;
        const int viewHeight = video.bottom - video.top;
        const uint8_t* source = update.pixels.data();
        for (const RECT& area : update.areas) {
            const size_t rowBytes = static_cast<size_t>(area.right - area.left) * 4;
            for (LONG y = area.top; y < area.bottom; ++y) {
                auto* dest = frame.pixels.data() + (static_cast<size_t>(y) * frame.width + area.left) * 4;
                std::memcpy(dest, source, rowBytes);
                source += rowBytes;
            }
            if (!redrawAll) {
                const RECT invalid{
                    video.left + MulDiv(area.left, viewWidth, frame.width) - 1,
                    video.top + MulDiv(area.top, viewHeight, frame.height) - 1,
                    video.left + MulDiv(area.right, viewWidth, frame.width) + 1,
                    video.top + MulDiv(area.bottom, viewHeight, frame.height) + 1};
                InvalidateRect(window, &invalid, FALSE);
            }
        }
    }
    if (redrawAll) InvalidateRect(window, nullptr, FALSE);
}

RECT RemotePointerRect(HWND window, const DecodedFrame& frame, RemotePointer pointer) {
    const RECT video = VideoRect(window, frame);
    if (!pointer.visible || IsRectEmpty(&video)) return {};
    const LONG x = video.left + MulDiv(pointer.x, video.right - video.left - 1, 65535);
    const LONG y = video.top + MulDiv(pointer.y, video.bottom - video.top - 1, 65535);
    const int extent = MulDiv(22, GetDpiForWindow(window), 96);
    return { x - 2, y - 2, x + extent, y + extent };
}

void DrawRemotePointer(HWND window, HDC dc, const DecodedFrame& frame, RemotePointer pointer) {
    const RECT bounds = RemotePointerRect(window, frame, pointer);
    if (IsRectEmpty(&bounds)) return;
    const RECT video = VideoRect(window, frame);
    const int saved = SaveDC(dc);
    if (!saved) return;
    IntersectClipRect(dc, video.left, video.top, video.right, video.bottom);
    const UINT dpi = GetDpiForWindow(window);
    const auto point = [&](int x, int y) {
        return POINT{ bounds.left + 2 + MulDiv(x, dpi, 96), bounds.top + 2 + MulDiv(y, dpi, 96) };
    };
    const POINT outline[]{ point(0, 0), point(0, 16), point(5, 12), point(8, 18),
        point(11, 16), point(8, 10), point(14, 10) };
    const HBRUSH fill = CreateSolidBrush(RGB(35, 135, 236));
    const HPEN edge = CreatePen(PS_SOLID, MulDiv(1, dpi, 96), RGB(255, 255, 255));
    SelectObject(dc, fill);
    SelectObject(dc, edge);
    Polygon(dc, outline, static_cast<int>(std::size(outline)));
    RestoreDC(dc, saved);
    DeleteObject(edge);
    DeleteObject(fill);
}

bool SendPointer(HWND window, ReceiverWindow& state, POINT point) {
    const RECT picture = VideoRect(window, state.frame);
    if (!state.input.Ready() || picture.right <= picture.left || picture.bottom <= picture.top ||
        (!state.buttonMask && !PtInRect(&picture, point))) return false;
    const LONG x = std::clamp(point.x, picture.left, picture.right - 1);
    const LONG y = std::clamp(point.y, picture.top, picture.bottom - 1);
    const auto relative = [](LONG value, LONG start, LONG end) {
        return end - start > 1 ? MulDiv(value - start, 65535, end - start - 1) : 0;
    };
    state.input.Send({ InputKind::Move, 0, static_cast<uint16_t>(relative(x, picture.left, picture.right)),
        relative(y, picture.top, picture.bottom) });
    return true;
}

void ReleaseViewerInput(HWND window, ReceiverWindow& state) {
    state.input.Close();
    state.buttonMask = 0;
    if (GetCapture() == window) ReleaseCapture();
}

LRESULT CALLBACK ReceiverWindowProc(HWND window, UINT message, WPARAM wParam, LPARAM lParam) {
    if (message == WM_NCCREATE) {
        auto* create = reinterpret_cast<CREATESTRUCTW*>(lParam);
        SetWindowLongPtrW(window, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(create->lpCreateParams));
    }

    auto* state = reinterpret_cast<ReceiverWindow*>(GetWindowLongPtrW(window, GWLP_USERDATA));
    switch (message) {
    case WM_KEYDOWN:
    case WM_SYSKEYDOWN:
    case WM_KEYUP:
    case WM_SYSKEYUP: {
        if (static_cast<ULONG_PTR>(GetMessageExtraInfo()) == RemoteInputMarker) return 0;
        const bool down = message == WM_KEYDOWN || message == WM_SYSKEYDOWN;
        if (wParam == VK_F10) {
            if (down && (lParam & (1L << 30)) == 0) {
                state->overlay.TogglePinned();
                if (state->overlay.IsPinned()) {
                    ReleaseViewerInput(window, *state);
                    state->overlay.MoveLocalCursorToToolbar();
                }
                InvalidateRect(window, nullptr, FALSE);
            }
            return 0;
        }
        if (wParam == VK_F11 || (wParam == VK_ESCAPE && state->fullscreen)) {
            if (down && (lParam & (1L << 30)) == 0) ToggleFullscreen(window, *state);
            return 0;
        }
        if (state->input.Ready()) {
            const auto scan = static_cast<uint16_t>((lParam >> 16) & 0xff);
            const auto flags = static_cast<uint8_t>((down ? 1 : 0) | ((lParam & (1L << 24)) ? 2 : 0));
            if (scan) state->input.Send({ InputKind::Key, flags, scan, 0 });
            return 0;
        }
        return DefWindowProcW(window, message, wParam, lParam);
    }
    case WM_MOUSEMOVE:
    case WM_LBUTTONDOWN:
    case WM_RBUTTONDOWN:
    case WM_MBUTTONDOWN:
    case WM_LBUTTONUP:
    case WM_RBUTTONUP:
    case WM_MBUTTONUP:
    case WM_MOUSEWHEEL:
    case WM_MOUSEHWHEEL: {
        if (static_cast<ULONG_PTR>(GetMessageExtraInfo()) == RemoteInputMarker) return 0;
        const bool wheel = message == WM_MOUSEWHEEL || message == WM_MOUSEHWHEEL;
        POINT point{ GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam) };
        if (wheel) ScreenToClient(window, &point);
        if (!state->buttonMask && state->overlay.HandleDockPointer(point)) return 0;
        if (!SendPointer(window, *state, point)) return DefWindowProcW(window, message, wParam, lParam);
        if (wheel) {
            state->input.Send({ InputKind::Wheel, static_cast<uint8_t>(message == WM_MOUSEHWHEEL),
                0, GET_WHEEL_DELTA_WPARAM(wParam) });
        }
        else if (message != WM_MOUSEMOVE) {
            const bool down = message == WM_LBUTTONDOWN || message == WM_RBUTTONDOWN || message == WM_MBUTTONDOWN;
            const uint16_t button = message == WM_LBUTTONDOWN || message == WM_LBUTTONUP ? 0
                : message == WM_RBUTTONDOWN || message == WM_RBUTTONUP ? 1 : 2;
            if (down) {
                state->buttonMask |= 1u << button;
                SetCapture(window);
            }
            else {
                state->buttonMask &= ~(1u << button);
            }
            state->input.Send({ InputKind::Button, static_cast<uint8_t>(down), button, 0 });
            if (!state->buttonMask && GetCapture() == window) ReleaseCapture();
        }
        return 0;
    }
    case WM_KILLFOCUS:
    case WM_CANCELMODE:
        ReleaseViewerInput(window, *state);
        return DefWindowProcW(window, message, wParam, lParam);
    case WM_CAPTURECHANGED:
        if (state->buttonMask) ReleaseViewerInput(window, *state);
        return 0;
    case FrameReady: {
        std::deque<LosslessUpdate> updates;
        bool videoFrame = false;
        {
            std::lock_guard lock(state->mutex);
            updates.swap(state->pendingRegions);
            state->pendingRegionBytes = 0;
            videoFrame = state->pendingVideoFrame;
            state->pendingVideoFrame = false;
            if (videoFrame) std::swap(state->frame, state->pendingFrame);
            state->notificationPending = false;
        }
        if (!videoFrame && updates.empty()) return 0;
        state->losslessDisplayed = !updates.empty();
        state->losslessGrayDisplayed = !updates.empty() && updates.back().grayscale;
        if (updates.empty()) InvalidateRect(window, nullptr, FALSE);
        else ApplyLosslessUpdates(window, state->frame, updates);
        UpdateReceiverStats(*state);
        return 0;
    }
    case PointerReady: {
        const RECT oldBounds = RemotePointerRect(window, state->frame, state->pointer);
        {
            std::lock_guard lock(state->mutex);
            state->pointer = state->pendingPointer;
            state->pointerNotificationPending = false;
        }
        if (!state->overlay.IsPinned()) {
            const RECT newBounds = RemotePointerRect(window, state->frame, state->pointer);
            if (!IsRectEmpty(&oldBounds)) InvalidateRect(window, &oldBounds, FALSE);
            if (!IsRectEmpty(&newBounds)) InvalidateRect(window, &newBounds, FALSE);
        }
        return 0;
    }
    case WM_SETCURSOR:
        if (LOWORD(lParam) == HTCLIENT) {
            SetCursor(LoadCursorW(nullptr, IDC_ARROW));
            return TRUE;
        }
        return DefWindowProcW(window, message, wParam, lParam);
    case WM_COMMAND:
        if (state && state->overlay.HandleCommand(LOWORD(wParam))) return 0;
        return DefWindowProcW(window, message, wParam, lParam);
    case WM_TIMER:
        if (wParam == 1) UpdateReceiverStats(*state);
        if (wParam == 2) {
            state->overlay.Tick();
            state->input.Pump(!state->overlay.IsPinned() && state->frame.width > 0 &&
                GetForegroundWindow() == window);
            if (!state->input.Ready() && state->buttonMask) ReleaseViewerInput(window, *state);
        }
        return 0;
    case WM_PAINT: {
        PAINTSTRUCT paint;
        HDC dc = BeginPaint(window, &paint);
        if (state && state->frame.width > 0) {
            BITMAPINFO bitmap = {};
            bitmap.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
            bitmap.bmiHeader.biWidth = state->frame.width;
            bitmap.bmiHeader.biHeight = -state->frame.height;
            bitmap.bmiHeader.biPlanes = 1;
            bitmap.bmiHeader.biBitCount = 32;

            RECT client;
            GetClientRect(window, &client);
            const auto& frame = state->frame;
            const RECT picture = VideoRect(window, frame);
            const int x = picture.left;
            const int y = picture.top;
            const int width = picture.right - x;
            const int height = picture.bottom - y;

            const auto black = static_cast<HBRUSH>(GetStockObject(BLACK_BRUSH));
            const RECT margins[] = {{0, 0, client.right, y}, {0, y + height, client.right, client.bottom},
                {0, y, x, y + height}, {x + width, y, client.right, y + height}};
            for (const RECT& margin : margins) FillRect(dc, &margin, black);

            if (width == frame.width && height == frame.height) {
                SetDIBitsToDevice(dc, x, y, width, height, 0, 0, 0, height,
                    frame.pixels.data(), &bitmap, DIB_RGB_COLORS);
            }
            else if (width > 0 && height > 0) {
                SetStretchBltMode(dc, HALFTONE);
                SetBrushOrgEx(dc, 0, 0, nullptr);
                StretchDIBits(dc, x, y, width, height, 0, 0, frame.width, frame.height,
                    frame.pixels.data(), &bitmap, DIB_RGB_COLORS, SRCCOPY);
            }
            if (!state->overlay.IsPinned()) DrawRemotePointer(window, dc, frame, state->pointer);
        }
        else {
            FillRect(dc, &paint.rcPaint, static_cast<HBRUSH>(GetStockObject(BLACK_BRUSH)));
        }
        EndPaint(window, &paint);
        return 0;
    }
    case WM_DESTROY:
        KillTimer(window, 1);
        KillTimer(window, 2);
        if (state) {
            ReleaseViewerInput(window, *state);
            state->overlay.Close();
        }
        PostQuitMessage(0);
        return 0;
    default:
        return DefWindowProcW(window, message, wParam, lParam);
    }
}

constexpr wchar_t RunKey[] = L"Software\\Microsoft\\Windows\\CurrentVersion\\Run";
constexpr wchar_t SettingsKey[] = L"Software\\DXGIDesktopShare";
constexpr wchar_t RunValue[] = L"DXGIDesktopShare";
constexpr int StartupButton = 104;
constexpr UINT TrayCallback = WM_APP + 10;

bool StartupEnabled() {
    return RegGetValueW(HKEY_CURRENT_USER, RunKey, RunValue, RRF_RT_REG_SZ,
        nullptr, nullptr, nullptr) == ERROR_SUCCESS;
}

bool SetStartupEnabled(bool enabled) {
    if (!enabled) {
        const LSTATUS result = RegDeleteKeyValueW(HKEY_CURRENT_USER, RunKey, RunValue);
        return result == ERROR_SUCCESS || result == ERROR_FILE_NOT_FOUND;
    }
    std::wstring path(32768, L'\0');
    const DWORD length = GetModuleFileNameW(nullptr, path.data(), static_cast<DWORD>(path.size()));
    if (!length || length >= path.size()) return false;
    path.resize(length);
    const std::wstring command = L"\"" + path + L"\" --startup";
    return RegSetKeyValueW(HKEY_CURRENT_USER, RunKey, RunValue, REG_SZ, command.c_str(),
        static_cast<DWORD>((command.size() + 1) * sizeof(wchar_t))) == ERROR_SUCCESS;
}

enum TrayCommand { TrayOpen = 1, TrayHome, TrayExit };

class ApplicationTray {
public:
    ~ApplicationTray() {
        if (m_IconAdded) Shell_NotifyIconW(NIM_DELETE, &m_Icon);
        if (m_Window) DestroyWindow(m_Window);
    }

    bool Create() {
        const HINSTANCE instance = GetModuleHandleW(nullptr);
        WNDCLASSW type{};
        type.hInstance = instance;
        type.lpfnWndProc = WindowProc;
        type.lpszClassName = L"DXGIDesktopShareTray";
        if (!RegisterClassW(&type)) return false;
        m_TaskbarCreated = RegisterWindowMessageW(L"TaskbarCreated");
        m_Window = CreateWindowExW(WS_EX_TOOLWINDOW, type.lpszClassName, L"桌面互联托盘",
            WS_POPUP, 0, 0, 0, 0, nullptr, nullptr, instance, this);
        if (!m_Window) return false;
        m_Icon.cbSize = sizeof(m_Icon);
        m_Icon.hWnd = m_Window;
        m_Icon.uID = 1;
        m_Icon.uFlags = NIF_MESSAGE | NIF_ICON | NIF_TIP;
        m_Icon.uCallbackMessage = TrayCallback;
        m_Icon.hIcon = LoadIconW(instance, MAKEINTRESOURCEW(IDI_APP_ICON));
        wcscpy_s(m_Icon.szTip, L"桌面互联");
        AddIcon();
        return true;
    }

    bool Attach(HWND window, bool session) {
        if (!SetWindowSubclass(window, WindowSubclass, 1, reinterpret_cast<DWORD_PTR>(this))) return false;
        m_Active = window;
        m_Session = session;
        if (!m_IconAdded) ShowWindow(window, SW_SHOW);
        return true;
    }

    bool Exiting() const { return m_Exiting; }

private:
    void AddIcon() {
        m_IconAdded = Shell_NotifyIconW(NIM_ADD, &m_Icon) != FALSE;
        if (m_IconAdded) KillTimer(m_Window, 1);
        else SetTimer(m_Window, 1, 1500, nullptr);
    }

    void Open() {
        if (!m_Active) return;
        ShowWindow(m_Active, IsIconic(m_Active) ? SW_RESTORE : SW_SHOW);
        SetForegroundWindow(m_Active);
    }

    void ShowMenu() {
        HMENU menu = CreatePopupMenu();
        if (!menu) return;
        AppendMenuW(menu, MF_STRING, TrayOpen, L"打开窗口");
        if (m_Session) AppendMenuW(menu, MF_STRING, TrayHome, L"返回主页");
        AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
        AppendMenuW(menu, MF_STRING, TrayExit, L"退出");
        POINT point{};
        GetCursorPos(&point);
        SetForegroundWindow(m_Window);
        TrackPopupMenu(menu, TPM_RIGHTBUTTON, point.x, point.y, 0, m_Window, nullptr);
        DestroyMenu(menu);
        PostMessageW(m_Window, WM_NULL, 0, 0);
    }

    static LRESULT CALLBACK WindowProc(HWND window, UINT message, WPARAM wParam, LPARAM lParam) {
        if (message == WM_NCCREATE) {
            const auto* create = reinterpret_cast<const CREATESTRUCTW*>(lParam);
            SetWindowLongPtrW(window, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(create->lpCreateParams));
        }
        auto* tray = reinterpret_cast<ApplicationTray*>(GetWindowLongPtrW(window, GWLP_USERDATA));
        if (!tray) return DefWindowProcW(window, message, wParam, lParam);
        if (message == tray->m_TaskbarCreated || message == WM_TIMER) {
            tray->AddIcon();
            return 0;
        }
        if (message == TrayCallback) {
            if (lParam == WM_LBUTTONDBLCLK) tray->Open();
            if (lParam == WM_RBUTTONUP) tray->ShowMenu();
            return 0;
        }
        if (message == WM_COMMAND) {
            if (LOWORD(wParam) == TrayOpen) tray->Open();
            if (LOWORD(wParam) == TrayExit) tray->m_Exiting = true;
            if (tray->m_Active && (tray->m_Exiting || (LOWORD(wParam) == TrayHome && tray->m_Session))) {
                DestroyWindow(tray->m_Active);
            }
            return 0;
        }
        return DefWindowProcW(window, message, wParam, lParam);
    }

    static LRESULT CALLBACK WindowSubclass(HWND window, UINT message, WPARAM wParam,
        LPARAM lParam, UINT_PTR id, DWORD_PTR data) {
        auto& tray = *reinterpret_cast<ApplicationTray*>(data);
        if (message == WM_CLOSE) {
            ShowWindow(window, tray.m_IconAdded ? SW_HIDE : SW_MINIMIZE);
            return 0;
        }
        if (message == WM_NCDESTROY) {
            tray.m_Active = nullptr;
            tray.m_Session = false;
            RemoveWindowSubclass(window, WindowSubclass, id);
        }
        return DefSubclassProc(window, message, wParam, lParam);
    }

    HWND m_Window = nullptr;
    HWND m_Active = nullptr;
    NOTIFYICONDATAW m_Icon{};
    UINT m_TaskbarCreated = 0;
    bool m_IconAdded = false;
    bool m_Session = false;
    bool m_Exiting = false;
};

void RememberSharing(bool sharing) {
    if (sharing) {
        const DWORD enabled = 1;
        RegSetKeyValueW(HKEY_CURRENT_USER, SettingsKey, L"ResumeSharing", REG_DWORD, &enabled, sizeof(enabled));
    }
    else {
        RegDeleteKeyValueW(HKEY_CURRENT_USER, SettingsKey, L"ResumeSharing");
    }
}

struct LaunchChoice {
    ApplicationTray* tray = nullptr;
    bool hidden = false;
    RemoteInputHost* inputHost = nullptr;
    std::string mode;
    std::string address;
    HWND addressField = nullptr;
    HFONT inputFont = nullptr;
    std::wstring localAddresses;
    std::wstring encoderLabel;
    bool hosting = false;
};

constexpr int ShareButton = 100;
constexpr int ConnectButton = 101;

int RunWindowLoop(HWND dialog = nullptr) {
    MSG message = {};
    int result;
    while ((result = GetMessageW(&message, nullptr, 0, 0)) > 0) {
        if (!dialog || !IsDialogMessageW(dialog, &message)) {
            TranslateMessage(&message);
            DispatchMessageW(&message);
        }
    }
    return result < 0 ? 1 : 0;
}

constexpr int StopButton = 102;
constexpr int AllowInputButton = 103;

int UiPixels(int value) {
    return MulDiv(value, GetDpiForSystem(), 96);
}

HFONT UiFont(int size, int weight = FW_NORMAL) {
    return CreateFontW(-UiPixels(size), 0, 0, 0, weight, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
        OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH, L"Microsoft YaHei UI");
}

void DrawUiText(HDC dc, const wchar_t* text, RECT bounds, int size, COLORREF color,
    UINT format = DT_LEFT | DT_SINGLELINE | DT_VCENTER, int weight = FW_NORMAL) {
    HFONT font = UiFont(size, weight);
    auto previous = SelectObject(dc, font);
    SetTextColor(dc, color);
    SetBkMode(dc, TRANSPARENT);
    DrawTextW(dc, text, -1, &bounds, format | DT_NOPREFIX);
    SelectObject(dc, previous);
    DeleteObject(font);
}

void FillUiShape(HDC dc, const RECT& bounds, COLORREF color, int radius = 0) {
    HBRUSH brush = CreateSolidBrush(color);
    if (radius > 0) {
        auto previousBrush = SelectObject(dc, brush);
        auto previousPen = SelectObject(dc, GetStockObject(NULL_PEN));
        RoundRect(dc, bounds.left, bounds.top, bounds.right, bounds.bottom, radius, radius);
        SelectObject(dc, previousPen);
        SelectObject(dc, previousBrush);
    }
    else {
        FillRect(dc, &bounds, brush);
    }
    DeleteObject(brush);
}

void PaintLauncher(HWND window, const LaunchChoice& choice) {
    PAINTSTRUCT paint;
    HDC dc = BeginPaint(window, &paint);
    RECT client;
    GetClientRect(window, &client);
    constexpr COLORREF paper = RGB(245, 246, 249);
    constexpr COLORREF ink = RGB(30, 34, 43);
    constexpr COLORREF muted = RGB(98, 107, 121);
    constexpr COLORREF white = RGB(255, 255, 255);

    const auto rect = [](int l, int t, int r, int b) {
        return RECT{ UiPixels(l), UiPixels(t), UiPixels(r), UiPixels(b) };
    };
    const auto text = [&](const wchar_t* label, int x, int y, int w, int h, int size,
        COLORREF color, int weight = FW_NORMAL) {
        DrawUiText(dc, label, rect(x, y, x + w, y + h), size, color, DT_SINGLELINE | DT_VCENTER, weight);
    };

    FillUiShape(dc, client, paper);
    FillUiShape(dc, rect(0, 0, 194, 438), RGB(30, 34, 43));
    FillUiShape(dc, rect(22, 27, 55, 60), RGB(255, 174, 82), UiPixels(9));
    DrawUiText(dc, L"连", rect(22, 27, 55, 60), 17, ink, DT_CENTER | DT_VCENTER | DT_SINGLELINE, FW_BOLD);
    text(L"桌面互联", 65, 26, 116, 34, 19, white, FW_BOLD);
    FillUiShape(dc, rect(16, 89, 178, 133), RGB(52, 56, 65), UiPixels(9));
    FillUiShape(dc, rect(16, 101, 19, 121), RGB(255, 174, 82), UiPixels(2));
    text(L"局域网远程桌面", 29, 90, 139, 42, 14, white, FW_SEMIBOLD);

    if (choice.hosting) {
        text(L"正在共享本机", 224, 28, 530, 40, 28, ink, FW_BOLD);
        text(L"让接收端输入下方地址，即可连接到本机。", 225, 76, 532, 24, 14, muted);
        FillUiShape(dc, rect(224, 122, 750, 286), white, UiPixels(14));
        text(L"本机 IPv4 地址", 245, 142, 482, 26, 17, ink, FW_SEMIBOLD);
        DrawUiText(dc, choice.localAddresses.c_str(), rect(245, 182, 725, 250), 17, ink, DT_WORDBREAK, FW_SEMIBOLD);
        text(choice.encoderLabel.c_str(), 245, 251, 480, 23, 13, muted);
    }
    else {
        text(L"远程桌面", 224, 28, 530, 40, 28, ink, FW_BOLD);
        text(L"连接另一台电脑，或将本机画面共享到局域网。", 225, 76, 532, 24, 14, muted);
        FillUiShape(dc, rect(224, 122, 750, 266), white, UiPixels(14));
        text(L"连接远程电脑", 245, 140, 476, 28, 17, ink, FW_SEMIBOLD);
        text(L"输入共享电脑的 IPv4 地址", 245, 174, 482, 23, 13, muted);
        FillUiShape(dc, rect(244, 207, 585, 247), RGB(210, 215, 224), UiPixels(8));
        FillUiShape(dc, rect(245, 208, 584, 246), white, UiPixels(7));

        FillUiShape(dc, rect(224, 286, 750, 398), white, UiPixels(14));
        text(L"共享本机画面", 245, 305, 309, 29, 17, ink, FW_SEMIBOLD);
        text(L"启动共享后，在另一台电脑上输入本机地址。", 245, 342, 320, 23, 13, muted);
    }
    EndPaint(window, &paint);
}

LRESULT CALLBACK LauncherWindowProc(HWND window, UINT message, WPARAM wParam, LPARAM lParam) {
    if (message == WM_NCCREATE) {
        auto* create = reinterpret_cast<CREATESTRUCTW*>(lParam);
        SetWindowLongPtrW(window, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(create->lpCreateParams));
    }
    auto* choice = reinterpret_cast<LaunchChoice*>(GetWindowLongPtrW(window, GWLP_USERDATA));
    if (message == WM_CREATE && choice) {
        const auto control = [window](const wchar_t* type, const wchar_t* label, DWORD style,
            int x, int y, int width, int height, int id = 0) {
            return CreateWindowExW(0, type, label, WS_CHILD | WS_VISIBLE | style,
                UiPixels(x), UiPixels(y), UiPixels(width), UiPixels(height), window,
                reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)), GetModuleHandleW(nullptr), nullptr);
        };
        if (choice->tray) {
            control(L"BUTTON", StartupEnabled() ? L"开机自启动：开启" : L"开机自启动：关闭",
                WS_TABSTOP | BS_OWNERDRAW, 16, 365, 168, 40, StartupButton);
        }
        if (choice->hosting) {
            const HWND stop = control(L"BUTTON", L"停止共享", WS_TABSTOP | BS_OWNERDRAW,
                224, 310, 139, 40, StopButton);
            if (choice->inputHost) {
                control(L"BUTTON", L"允许远程键鼠", WS_TABSTOP | BS_OWNERDRAW, 377, 310, 152, 40, AllowInputButton);
            }
            if (!choice->hidden) SetFocus(stop);
        }
        else {
            choice->addressField = control(L"EDIT", L"", WS_TABSTOP | ES_AUTOHSCROLL, 256, 214, 310, 25);
            choice->inputFont = UiFont(16);
            SendMessageW(choice->addressField, WM_SETFONT, reinterpret_cast<WPARAM>(choice->inputFont), TRUE);
            SendMessageW(choice->addressField, EM_SETLIMITTEXT, 15, 0);
            SendMessageW(choice->addressField, EM_SETCUEBANNER, TRUE, reinterpret_cast<LPARAM>(L"例如 192.168.1.50"));
            control(L"BUTTON", L"连接", WS_TABSTOP | BS_OWNERDRAW, 598, 207, 130, 40, ConnectButton);
            control(L"BUTTON", L"开始共享", WS_TABSTOP | BS_OWNERDRAW, 598, 322, 130, 40, ShareButton);
            if (!choice->hidden) SetFocus(choice->addressField);
        }
        return 0;
    }
    if (message == WM_PAINT && choice) {
        PaintLauncher(window, *choice);
        return 0;
    }
    if (message == WM_DRAWITEM) {
        const auto& item = *reinterpret_cast<const DRAWITEMSTRUCT*>(lParam);
        if (item.CtlType == ODT_BUTTON) {
            const bool primary = item.CtlID == ConnectButton;
            const bool pressed = (item.itemState & ODS_SELECTED) != 0;
            const COLORREF fill = primary
                ? (pressed ? RGB(233, 144, 55) : RGB(255, 174, 82))
                : (pressed ? RGB(249, 219, 189) : RGB(255, 237, 217));
            if (item.CtlID == StartupButton) {
                FillUiShape(item.hDC, item.rcItem, RGB(28, 32, 41));
            }
            else FillUiShape(item.hDC, item.rcItem, (item.CtlID == StopButton || item.CtlID == AllowInputButton) ? RGB(245, 246, 249) : RGB(255, 255, 255));
            FillUiShape(item.hDC, item.rcItem, fill, UiPixels(10));
            wchar_t label[32] = {};
            GetWindowTextW(item.hwndItem, label, 32);
            DrawUiText(item.hDC, label, item.rcItem, 15, RGB(56, 35, 20),
                DT_SINGLELINE | DT_VCENTER | DT_CENTER, FW_SEMIBOLD);
            if (item.itemState & ODS_FOCUS) {
                RECT focus = item.rcItem;
                InflateRect(&focus, -UiPixels(4), -UiPixels(4));
                DrawFocusRect(item.hDC, &focus);
            }
            return TRUE;
        }
    }
    if (message == WM_COMMAND && choice) {
        if (LOWORD(wParam) == StartupButton) {
            const bool enabled = !StartupEnabled();
            if (SetStartupEnabled(enabled)) {
                SetWindowTextW(GetDlgItem(window, StartupButton),
                    enabled ? L"开机自启动：开启" : L"开机自启动：关闭");
            }
            else {
                MessageBoxW(window, L"无法保存开机自启动设置。", L"桌面互联", MB_OK | MB_ICONERROR);
            }
            return 0;
        }
        if (LOWORD(wParam) == AllowInputButton && choice->inputHost) {
            const bool allowed = choice->inputHost->ToggleAllowed();
            SetWindowTextW(GetDlgItem(window, AllowInputButton), allowed ? L"禁止远程键鼠" : L"允许远程键鼠");
            return 0;
        }
        if (LOWORD(wParam) == StopButton && choice->hosting) {
            DestroyWindow(window);
            return 0;
        }
        if (LOWORD(wParam) == ShareButton) {
            choice->mode = "host";
            DestroyWindow(window);
            return 0;
        }
        if (LOWORD(wParam) == ConnectButton || LOWORD(wParam) == IDOK) {
            char address[16] = {};
            GetWindowTextA(choice->addressField, address, sizeof(address));
            IN_ADDR parsed = {};
            if (InetPtonA(AF_INET, address, &parsed) != 1) {
                MessageBoxW(window, L"请输入共享电脑的 IPv4 地址，例如 192.168.1.50。",
                    L"连接远程电脑", MB_OK | MB_ICONINFORMATION);
                SetFocus(choice->addressField);
                return 0;
            }
            choice->mode = "connect";
            choice->address = address;
            DestroyWindow(window);
            return 0;
        }
    }
    if (message == WM_DESTROY) {
        PostQuitMessage(0);
        return 0;
    }
    if (message == WM_NCDESTROY && choice && choice->inputFont) {
        DeleteObject(choice->inputFont);
        choice->inputFont = nullptr;
    }
    return DefWindowProcW(window, message, wParam, lParam);
}

HWND OpenLauncherWindow(LaunchChoice& choice) {
    constexpr wchar_t className[] = L"DXGIDesktopShareLauncher";
    const HINSTANCE instance = GetModuleHandleW(nullptr);
    WNDCLASSW type = {};
    type.lpfnWndProc = LauncherWindowProc;
    type.hInstance = instance;
    type.hCursor = LoadCursor(nullptr, IDC_ARROW);
    type.hIcon = LoadIconW(instance, MAKEINTRESOURCEW(IDI_APP_ICON));
    type.lpszClassName = className;
    if (!RegisterClassW(&type) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS) return nullptr;

    constexpr DWORD style = WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX;
    RECT bounds{ 0, 0, UiPixels(778), UiPixels(430) };
    AdjustWindowRect(&bounds, style, FALSE);
    const int width = bounds.right - bounds.left;
    const int height = bounds.bottom - bounds.top;
    RECT workArea = {};
    SystemParametersInfoW(SPI_GETWORKAREA, 0, &workArea, 0);
    HWND window = CreateWindowExW(WS_EX_CONTROLPARENT, className, choice.hosting ? L"桌面互联 · 正在共享" : L"桌面互联",
        style | (choice.hidden ? 0 : WS_VISIBLE), workArea.left + (workArea.right - workArea.left - width) / 2,
        workArea.top + (workArea.bottom - workArea.top - height) / 2, width, height,
        nullptr, nullptr, instance, &choice);
    if (window && choice.tray && !choice.tray->Attach(window, choice.hosting)) {
        DestroyWindow(window);
        MSG quit{};
        PeekMessageW(&quit, nullptr, WM_QUIT, WM_QUIT, PM_REMOVE);
        return nullptr;
    }
    return window;
}

std::wstring LocalAddressLabel() {
    char hostname[256] = {};
    if (gethostname(hostname, sizeof(hostname)) != 0) return L"运行 ipconfig 查看本机 IPv4 地址。";

    addrinfo hints = {};
    hints.ai_family = AF_INET;
    addrinfo* addresses = nullptr;
    if (getaddrinfo(hostname, nullptr, &hints, &addresses) != 0) {
        return L"运行 ipconfig 查看本机 IPv4 地址。";
    }
    std::wstring label;
    for (auto* address = addresses; address; address = address->ai_next) {
        auto* ipv4 = reinterpret_cast<const sockaddr_in*>(address->ai_addr);
        wchar_t text[16] = {};
        if (InetNtopW(AF_INET, &ipv4->sin_addr, text, 16)) {
            if (!label.empty()) label += L"  /  ";
            label += text;
        }
    }
    freeaddrinfo(addresses);
    return !label.empty() ? label : L"运行 ipconfig 查看本机 IPv4 地址。";
}

int RunSession(const LaunchChoice& choice, bool graphicalLaunch, int argc, char* argv[]) {
    const int screenWidth = GetSystemMetrics(SM_CXSCREEN);
    const int screenHeight = GetSystemMetrics(SM_CYSCREEN);
    if (choice.mode == "send" || choice.mode == "host") {
        const bool hosting = choice.mode == "host";
        const std::string targetIp = choice.address.empty() ? "127.0.0.1" : choice.address;
        int bitrateMbps = 0;
        int fpsLimit = 0;
        bool turbo = false;
        for (int i = hosting ? 2 : 3; i < argc; ++i) {
            std::string_view argument = argv[i];
            if (argument == "--turbo") {
                turbo = true;
            }
            else if (argument == "--fps" && i + 1 < argc) {
                const std::string_view value = argv[++i];
                const auto parsed = std::from_chars(value.data(), value.data() + value.size(), fpsLimit);
                if (parsed.ec != std::errc{} || parsed.ptr != value.data() + value.size() ||
                    (fpsLimit != 30 && fpsLimit != 60 && fpsLimit != 75 && fpsLimit != 120)) {
                    std::cerr << "[SENDER] --fps must be 30, 60, 75 or 120.\n";
                    return 1;
                }
            }
            else {
                const auto parsed = std::from_chars(argument.data(), argument.data() + argument.size(), bitrateMbps);
                if (parsed.ec != std::errc{} || parsed.ptr != argument.data() + argument.size() ||
                    bitrateMbps < 1 || bitrateMbps > 100) {
                    std::cerr << "[SENDER] Expected bitrate_mbps (1-100), --turbo or --fps.\n";
                    return 1;
                }
            }
        }
        if (!bitrateMbps) bitrateMbps = turbo ? 2 : 4;
        if (turbo && !fpsLimit) fpsLimit = 60;

        UdpStreamer streamer;
        const bool opened = hosting ? streamer.InitHost(8888) : streamer.InitSender(targetIp.c_str(), 8888);
        if (!opened) {
            const wchar_t* message = hosting ? L"无法监听 UDP 8888。请检查是否已开启另一个共享窗口。" : L"目标地址无效，或无法打开 UDP 套接字。";
            if (graphicalLaunch) MessageBoxW(nullptr, message, L"桌面互联", MB_OK | MB_ICONERROR);
            else std::wcerr << message << '\n';
            return 1;
        }

        DesktopDuplicator duplicator;
        if (!duplicator.Initialize()) {
            if (graphicalLaunch) MessageBoxW(nullptr, L"无法采集当前屏幕。", L"桌面互联", MB_OK | MB_ICONERROR);
            else std::cerr << "[SENDER] Cannot capture this display.\n";
            return 1;
        }

        const int sourceWidth = duplicator.Width();
        const int sourceHeight = duplicator.Height();
        const double scale = turbo ? (std::min)({ 1.0, 1280.0 / sourceWidth, 720.0 / sourceHeight }) : 1.0;
        const int width = static_cast<int>(sourceWidth * scale) & ~1;
        const int height = static_cast<int>(sourceHeight * scale) & ~1;
        if (width < 2 || height < 2) return 1;
        const int encoderFps = fpsLimit ? fpsLimit : 60;
        std::cout << "[SENDER] " << width << 'x' << height << (turbo ? " grayscale" : " color")
            << " at " << bitrateMbps << " Mbps target. ";
        if (hosting) std::cout << "Waiting for a viewer on UDP 8888.\n";
        else std::cout << "Sending to " << targetIp << ":8888.\n";

        const EncoderSettings settings{ sourceWidth, sourceHeight, width, height, bitrateMbps, encoderFps, turbo };
        auto codec = std::make_unique<VideoCodec>(settings);
        if (!codec->CanEncode()) {
            if (graphicalLaunch) {
                const auto& details = codec->EncoderError();
                const std::wstring message = L"无法初始化视频编码器。\n\n" +
                    std::wstring(details.begin(), details.end());
                MessageBoxW(nullptr, message.c_str(), L"桌面互联", MB_OK | MB_ICONERROR);
            }
            return 1;
        }

        if (hosting && graphicalLaunch) {
            RemoteInputHost inputHost;
            LaunchChoice status;
            status.hosting = true;
            status.tray = choice.tray;
            status.hidden = choice.hidden;
            if (inputHost.Listen(8888)) status.inputHost = &inputHost;
            const RECT desktop = duplicator.DesktopBounds();
            status.localAddresses = LocalAddressLabel();
            const std::string_view encoder = codec->EncoderName();
            status.encoderLabel = encoder == "h264_qsv" ? L"启动编码器：Intel 硬件编码（QSV）"
                : encoder == "h264_amf" ? L"启动编码器：AMD 硬件编码（AMF）"
                : L"启动编码器：CPU 软件编码（libx264）";
            HWND hostWindow = OpenLauncherWindow(status);
            if (!hostWindow) return 1;
            RememberSharing(true);
            std::jthread worker([&](std::stop_token stop) {
                duplicator.CaptureLoop(streamer, settings, fpsLimit, std::move(codec), stop);
            });
            std::jthread inputWorker;
            if (status.inputHost) {
                inputWorker = std::jthread([&](std::stop_token stop) { inputHost.Run(stop, streamer, desktop); });
            }
            return RunWindowLoop(hostWindow);
        }
        duplicator.CaptureLoop(streamer, settings, fpsLimit, std::move(codec));
    }
    else if (choice.mode == "recv" || choice.mode == "connect") {
        const bool connecting = choice.mode == "connect";
        if (connecting && choice.address.empty()) {
            std::cerr << "Usage: app.exe connect <Sender_IP>\n";
            return 1;
        }

        UdpStreamer streamer;
        if (!streamer.InitReceiver(8888, connecting ? choice.address.c_str() : nullptr)) {
            if (graphicalLaunch) MessageBoxW(nullptr, L"无法打开视频连接。", L"桌面互联", MB_OK | MB_ICONERROR);
            else std::cerr << "[RECEIVER] Cannot open the video connection.\n";
            return 1;
        }

        VideoCodec codec;
        AVPacket* packet = av_packet_alloc();
        if (!packet) return 1;
        const auto freePacket = [](AVPacket* value) { av_packet_free(&value); };
        std::unique_ptr<AVPacket, decltype(freePacket)> packetOwner(packet, freePacket);

        FILE* dumpFile = nullptr;
        fopen_s(&dumpFile, "dump.h264", "wb");
        std::unique_ptr<FILE, decltype(&fclose)> dumpOwner(dumpFile, fclose);

        ReceiverWindow state{ streamer, codec, packet, dumpFile };
        if (connecting) {
            state.waitingTitle = L"正在连接 " + std::wstring(choice.address.begin(), choice.address.end());
            state.input.Configure(choice.address.c_str(), 8888);
        }
        WNDCLASSW windowClass = {};
        windowClass.style = CS_HREDRAW | CS_VREDRAW;
        windowClass.lpfnWndProc = ReceiverWindowProc;
        windowClass.hInstance = GetModuleHandleW(nullptr);
        windowClass.hCursor = LoadCursor(nullptr, IDC_ARROW);
        windowClass.hIcon = LoadIconW(windowClass.hInstance, MAKEINTRESOURCEW(IDI_APP_ICON));
        windowClass.lpszClassName = L"DesktopDuplicationReceiver";
        if (!RegisterClassW(&windowClass) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS) return 1;

        const wchar_t* title = state.input.IsLocalEndpoint()
            ? L"远程画面 · 本机回环（仅观看） · F10 工具栏"
            : L"远程画面 · F10 工具栏";
        HWND window = CreateWindowExW(0, windowClass.lpszClassName, title,
            WS_OVERLAPPEDWINDOW | (choice.hidden ? 0 : WS_VISIBLE), CW_USEDEFAULT, CW_USEDEFAULT,
            screenWidth / 2, screenHeight / 2, nullptr, nullptr, windowClass.hInstance, &state);
        if (!window) return 1;
        if ((choice.tray && !choice.tray->Attach(window, true)) ||
            !state.overlay.Create(window, streamer, connecting) ||
            !SetTimer(window, 1, 1000, nullptr) || !SetTimer(window, 2, 40, nullptr)) {
            DestroyWindow(window);
            MSG quit{};
            PeekMessageW(&quit, nullptr, WM_QUIT, WM_QUIT, PM_REMOVE);
            return 1;
        }

        state.overlay.SetStats(state.waitingTitle);
        if (choice.tray) RememberSharing(false);
        std::jthread worker(ReceiveVideo, window, std::ref(state));
        return RunWindowLoop();
    }
    else {
        std::cout << "Usage: app.exe [host | connect <Sender_IP> | recv | send <Receiver_IP>]\n";
        std::cout << "host and send options: [bitrate_mbps] [--turbo] [--fps 30|60|75|120]\n";
        return choice.mode == "--help" ? 0 : 1;
    }

    return 0;
}

} // namespace

int main(int argc, char* argv[]) {
    SetProcessDPIAware();
    const bool startup = argc == 2 && std::string_view(argv[1]) == "--startup";
    if (argc >= 2 && !startup) {
        LaunchChoice choice;
        choice.mode = argv[1];
        if ((choice.mode == "connect" || choice.mode == "send") && argc >= 3) choice.address = argv[2];
        return RunSession(choice, false, argc, argv);
    }

    FreeConsole();
    ApplicationTray tray;
    if (!tray.Create()) return 1;
    bool hidden = startup;
    DWORD resumeSharing = 0;
    DWORD size = sizeof(resumeSharing);
    if (startup && RegGetValueW(HKEY_CURRENT_USER, SettingsKey, L"ResumeSharing", RRF_RT_REG_DWORD,
        nullptr, &resumeSharing, &size) == ERROR_SUCCESS && resumeSharing == 1) {
        LaunchChoice choice;
        choice.tray = &tray;
        choice.hidden = true;
        choice.mode = "host";
        RunSession(choice, true, argc, argv);
        hidden = false;
    }
    while (!tray.Exiting()) {
        LaunchChoice choice;
        choice.tray = &tray;
        choice.hidden = hidden;
        hidden = false;
        HWND launcher = OpenLauncherWindow(choice);
        if (!launcher) return 1;
        const int result = RunWindowLoop(launcher);
        if (result || choice.mode.empty()) return result;
        RunSession(choice, true, argc, argv);
    }
    return 0;
}
