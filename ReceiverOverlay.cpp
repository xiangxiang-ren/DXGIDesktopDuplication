#include "ReceiverOverlay.h"
#include <algorithm>
#include <array>
#include <utility>

namespace {

constexpr wchar_t OverlayClass[] = L"DesktopSharingOverlay";
constexpr UINT StatsCommand = 1000;
constexpr UINT FullscreenCommand = 1001;
constexpr UINT ResolutionCommand = 1010;
constexpr UINT FpsCommand = 1020;
constexpr UINT BitrateCommand = 1030;
constexpr UINT ModeCommand = 1060;
constexpr std::array<const wchar_t*, 6> ControlLabels{ L"分辨率", L"帧率", L"压缩", L"模式", L"统计", L"全屏" };

struct MenuOption {
    UINT value;
    const wchar_t* label;
};

constexpr std::array ResolutionOptions{
    MenuOption{0, L"跟随发送端"}, MenuOption{1, L"720p"}, MenuOption{2, L"1080p"}, MenuOption{3, L"2K · 1440p"} };
constexpr std::array FpsOptions{
    MenuOption{0, L"跟随发送端"}, MenuOption{30, L"30 FPS"}, MenuOption{60, L"60 FPS"},
    MenuOption{75, L"75 FPS"}, MenuOption{120, L"120 FPS"} };
constexpr std::array BitrateOptions{
    MenuOption{0, L"跟随发送端"}, MenuOption{1, L"1 Mbps"}, MenuOption{2, L"2 Mbps"},
    MenuOption{3, L"3 Mbps"}, MenuOption{4, L"4 Mbps"}, MenuOption{6, L"6 Mbps"},
    MenuOption{8, L"8 Mbps"}, MenuOption{12, L"12 Mbps"}, MenuOption{16, L"16 Mbps"},
    MenuOption{20, L"20 Mbps"}, MenuOption{24, L"24 Mbps"}, MenuOption{32, L"32 Mbps"},
    MenuOption{48, L"48 Mbps"}, MenuOption{64, L"64 Mbps"}, MenuOption{80, L"80 Mbps"},
    MenuOption{100, L"100 Mbps"} };
constexpr std::array ModeOptions{
    MenuOption{AdaptiveColor, L"彩色 · 自动（变化块 / H.264）"},
    MenuOption{LosslessColor, L"彩色 · 无损"},
    MenuOption{CompressedColor, L"彩色 · H.264 压缩"},
    MenuOption{AdaptiveGray, L"黑白 · 自动（灰度块 / H.264）"} };

template<size_t N>
void AddOptions(HMENU menu, UINT first, const std::array<MenuOption, N>& options, UINT selected) {
    for (size_t i = 0; i < N; ++i) {
        AppendMenuW(menu, MF_STRING | (selected == options[i].value ? MF_CHECKED : MF_UNCHECKED),
            first + static_cast<UINT>(i), options[i].label);
    }
}

template<size_t N>
bool SelectOption(UINT command, UINT first, const std::array<MenuOption, N>& options, uint8_t& value) {
    if (command < first || command - first >= N) return false;
    value = static_cast<uint8_t>(options[command - first].value);
    return true;
}

} // namespace

bool ReceiverOverlay::Create(HWND receiver, UdpStreamer& streamer, bool canConfigure) {
    m_Receiver = receiver;
    m_Streamer = &streamer;
    if (canConfigure) streamer.SetViewerOptions(m_Options);
    m_CanConfigure = canConfigure;
    const HINSTANCE instance = GetModuleHandleW(nullptr);
    WNDCLASSW type = {};
    type.lpfnWndProc = WindowProc;
    type.hInstance = instance;
    type.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    type.lpszClassName = OverlayClass;
    if (!RegisterClassW(&type) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS) return false;

    constexpr DWORD overlayStyle = WS_EX_LAYERED | WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW;
    m_Tab = CreateWindowExW(overlayStyle, OverlayClass, L"串流设置", WS_POPUP,
        0, 0, 0, 0, receiver, nullptr, instance, this);
    m_Hud = CreateWindowExW(overlayStyle | WS_EX_TRANSPARENT, OverlayClass, L"性能统计", WS_POPUP,
        0, 0, 0, 0, receiver, nullptr, instance, this);
    if (!m_Tab || !m_Hud) {
        Close();
        return false;
    }
    SetLayeredWindowAttributes(m_Tab, 0, 220, LWA_ALPHA);
    SetLayeredWindowAttributes(m_Hud, 0, 186, LWA_ALPHA);
    return true;
}

void ReceiverOverlay::Tick() {
    UpdateLayout(nullptr);
}

void ReceiverOverlay::TogglePinned() {
    m_Pinned = !m_Pinned;
    if (!m_Pinned) m_LastHover = 0;
    Tick();
    if (m_Tab) InvalidateRect(m_Tab, nullptr, FALSE);
}

void ReceiverOverlay::MoveLocalCursorToToolbar() const {
    RECT bounds{};
    if (m_Tab && IsWindowVisible(m_Tab) && GetWindowRect(m_Tab, &bounds)) {
        SetCursor(LoadCursorW(nullptr, IDC_ARROW));
        SetCursorPos((bounds.left + bounds.right) / 2, (bounds.top + bounds.bottom) / 2);
    }
}

bool ReceiverOverlay::HandleDockPointer(POINT clientPoint) {
    if (!m_Tab || !m_Hud || m_MenuOpen) return false;
    RECT client{};
    GetClientRect(m_Receiver, &client);
    const UINT dpi = GetDpiForWindow(m_Receiver);
    const int center = client.right / 2;
    const int dockHalf = MulDiv(42, dpi, 96);
    const int dockHeight = MulDiv(22, dpi, 96);
    if (clientPoint.x < center - dockHalf || clientPoint.x >= center + dockHalf ||
        clientPoint.y < 0 || clientPoint.y >= dockHeight) return false;

    ClientToScreen(m_Receiver, &clientPoint);
    UpdateLayout(&clientPoint);
    return true;
}

void ReceiverOverlay::UpdateLayout(const POINT* localPointer) {
    if (!m_Tab || !m_Hud || m_MenuOpen) return;
    RECT client = {};
    GetClientRect(m_Receiver, &client);
    if (IsIconic(m_Receiver) || !IsWindowVisible(m_Receiver) ||
        client.right < 140 || client.bottom < 100) {
        if (IsWindowVisible(m_Tab)) ShowWindow(m_Tab, SW_HIDE);
        if (IsWindowVisible(m_Hud)) ShowWindow(m_Hud, SW_HIDE);
        m_Expanded = false;
        m_LastHover = 0;
        return;
    }

    POINT origin{};
    ClientToScreen(m_Receiver, &origin);
    POINT pointer{};
    if (localPointer) pointer = *localPointer;
    else GetCursorPos(&pointer);
    const UINT dpi = GetDpiForWindow(m_Receiver);
    const auto px = [dpi](int value) { return MulDiv(value, dpi, 96); };
    const int center = origin.x + client.right / 2;
    const int expandedHalf = (std::min)(px(m_CanConfigure ? 215 : 84), (static_cast<int>(client.right) - px(12)) / 2);
    const int collapsedHalf = px(42);
    const int hoverHalf = m_Expanded ? expandedHalf : collapsedHalf;
    const int hoverHeight = m_Expanded ? px(37) : px(22);
    const bool inDock = pointer.x >= center - hoverHalf && pointer.x < center + hoverHalf &&
        pointer.y >= origin.y && pointer.y < origin.y + hoverHeight;
    const bool hovered = inDock && (localPointer ||
        GetAncestor(WindowFromPoint(pointer), GA_ROOTOWNER) == m_Receiver);
    const ULONGLONG now = GetTickCount64();
    if (hovered) m_LastHover = now;
    const bool expanded = m_Pinned || (m_LastHover && now - m_LastHover < 350);
    if (m_Expanded != expanded) {
        m_Expanded = expanded;
        InvalidateRect(m_Tab, nullptr, FALSE);
    }

    const auto position = [](HWND window, int x, int y, int width, int height) {
        RECT current{};
        GetWindowRect(window, &current);
        if (IsWindowVisible(window) && current.left == x && current.top == y &&
            current.right - current.left == width && current.bottom - current.top == height) return;
        SetWindowPos(window, nullptr, x, y, width, height, SWP_SHOWWINDOW | SWP_NOACTIVATE | SWP_NOZORDER);
    };
    const int half = m_Expanded ? expandedHalf : collapsedHalf;
    position(m_Tab, center - half, origin.y, half * 2, m_Expanded ? px(36) : px(9));
    if (m_ShowStats && client.right >= px(255) && client.bottom >= px(175)) {
        const int width = client.right - px(24) < px(355) ? client.right - px(24) : px(355);
        position(m_Hud, origin.x + px(12), origin.y + client.bottom - px(160), width, px(148));
    }
    else if (IsWindowVisible(m_Hud)) {
        ShowWindow(m_Hud, SW_HIDE);
    }
}

void ReceiverOverlay::SetStats(std::wstring text, int actualHeight) {
    constexpr int targetHeights[] = { 0, 720, 1080, 1440 };
    const int target = m_Options.mode == LegacyOffice ? 0 : targetHeights[m_Options.resolution];
    if (target > actualHeight && actualHeight > 0 && m_Streamer) {
        const auto reply = m_Streamer->GetViewerReply();
        if (reply.options == m_Options && reply.result == 1) {
            text += L"\n目标 " + std::to_wstring(target) + L"p · 受源尺寸或比例限制";
        }
    }
    if (m_Stats == text) return;
    m_Stats = std::move(text);
    if (m_Hud) {
        SetWindowTextW(m_Hud, m_Stats.c_str());
        InvalidateRect(m_Hud, nullptr, FALSE);
    }
}

bool ReceiverOverlay::HandleCommand(UINT command) {
    if (command == StatsCommand) {
        m_ShowStats = !m_ShowStats;
        Tick();
        return true;
    }
    if (command == FullscreenCommand) {
        SendMessageW(m_Receiver, WM_KEYDOWN, VK_F11, 0);
        return true;
    }
    if (!m_CanConfigure || !m_Streamer) return false;
    if (!SelectOption(command, ResolutionCommand, ResolutionOptions, m_Options.resolution) &&
        !SelectOption(command, FpsCommand, FpsOptions, m_Options.fps) &&
        !SelectOption(command, BitrateCommand, BitrateOptions, m_Options.bitrate) &&
        !SelectOption(command, ModeCommand, ModeOptions, m_Options.mode)) return false;
    m_Streamer->SetViewerOptions(m_Options);
    return true;
}

void ReceiverOverlay::Close() {
    if (m_Tab) DestroyWindow(m_Tab);
    if (m_Hud) DestroyWindow(m_Hud);
    m_Tab = nullptr;
    m_Hud = nullptr;
}

void ReceiverOverlay::ActivateSegment(int x) {
    if (!m_Expanded) return;
    RECT bounds{};
    GetWindowRect(m_Tab, &bounds);
    const int width = bounds.right - bounds.left;
    if (width <= 0 || x < 0 || x >= width) return;

    const int segmentCount = m_CanConfigure ? 6 : 2;
    const int segment = x * segmentCount / width + (m_CanConfigure ? 0 : 4);
    if (segment == 4) {
        HandleCommand(StatsCommand);
        InvalidateRect(m_Tab, nullptr, FALSE);
        return;
    }
    if (segment == 5) {
        HandleCommand(FullscreenCommand);
        return;
    }

    HMENU menu = CreatePopupMenu();
    if (!menu) return;
    switch (segment) {
    case 0: AddOptions(menu, ResolutionCommand, ResolutionOptions, m_Options.resolution); break;
    case 1: AddOptions(menu, FpsCommand, FpsOptions, m_Options.fps); break;
    case 2:
        AppendMenuW(menu, MF_STRING | MF_GRAYED, 0,
            m_Options.mode == LosslessColor ? L"无损传输时不使用此码率"
                                          : L"H.264 目标码率 · 越低压缩越强");
        AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
        AddOptions(menu, BitrateCommand, BitrateOptions, m_Options.bitrate);
        break;
    case 3: AddOptions(menu, ModeCommand, ModeOptions, m_Options.mode); break;
    }
    if (m_Options != ViewerOptions{}) {
        const auto reply = m_Streamer->GetViewerReply();
        const wchar_t* status = nullptr;
        if (reply.options != m_Options || !reply.result) status = L"等待发送端应用设置";
        else if (reply.result == 2) status = L"发送端无法应用设置";
        if (status) {
            AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
            AppendMenuW(menu, MF_STRING | MF_GRAYED, 0, status);
        }
    }

    m_MenuOpen = true;
    const UINT command = TrackPopupMenu(menu, TPM_RETURNCMD | TPM_NONOTIFY | TPM_LEFTALIGN,
        bounds.left + width * segment / segmentCount, bounds.bottom, 0, m_Receiver, nullptr);
    m_MenuOpen = false;
    DestroyMenu(menu);
    if (command) HandleCommand(command);
    m_LastHover = GetTickCount64();
}

void ReceiverOverlay::Paint(HWND window) {
    PAINTSTRUCT paint{};
    HDC dc = BeginPaint(window, &paint);
    RECT client{};
    GetClientRect(window, &client);
    HBRUSH background = CreateSolidBrush(RGB(25, 29, 38));
    FillRect(dc, &client, background);
    DeleteObject(background);
    const auto dpi = GetDpiForWindow(m_Receiver);
    if (window == m_Hud || m_Expanded) {
        HFONT font = CreateFontW(-MulDiv(window == m_Hud ? 13 : 14, dpi, 96), 0, 0, 0, FW_SEMIBOLD,
            FALSE, FALSE, FALSE, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
            CLEARTYPE_QUALITY, DEFAULT_PITCH, L"Microsoft YaHei UI");
        const auto previous = SelectObject(dc, font);
        SetTextColor(dc, RGB(248, 249, 251));
        SetBkMode(dc, TRANSPARENT);
        if (window == m_Hud) {
            InflateRect(&client, -MulDiv(10, dpi, 96), -MulDiv(8, dpi, 96));
            DrawTextW(dc, m_Stats.c_str(), -1, &client, DT_LEFT | DT_NOPREFIX);
        }
        else {
            const int start = m_CanConfigure ? 0 : 4;
            const int count = m_CanConfigure ? 6 : 2;
            for (int i = 0; i < count; ++i) {
                RECT segment{ client.right * i / count, 0, client.right * (i + 1) / count, client.bottom };
                const int control = i + start;
                SetTextColor(dc, control == 4 && m_ShowStats ? RGB(255, 174, 82) : RGB(248, 249, 251));
                DrawTextW(dc, ControlLabels[control], -1, &segment,
                    DT_CENTER | DT_SINGLELINE | DT_VCENTER | DT_NOPREFIX | DT_END_ELLIPSIS);
            }
        }
        SelectObject(dc, previous);
        DeleteObject(font);
    }
    else {
        const int gripWidth = MulDiv(22, dpi, 96);
        const int x = (client.right - gripWidth) / 2;
        RECT grip{ x, client.bottom / 2 - 1, x + gripWidth, client.bottom / 2 + 1 };
        HBRUSH accent = CreateSolidBrush(RGB(255, 174, 82));
        FillRect(dc, &grip, accent);
        DeleteObject(accent);
    }
    EndPaint(window, &paint);
}

LRESULT CALLBACK ReceiverOverlay::WindowProc(HWND window, UINT message, WPARAM wParam, LPARAM lParam) {
    if (message == WM_NCCREATE) {
        const auto* create = reinterpret_cast<const CREATESTRUCTW*>(lParam);
        SetWindowLongPtrW(window, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(create->lpCreateParams));
    }
    auto* overlay = reinterpret_cast<ReceiverOverlay*>(GetWindowLongPtrW(window, GWLP_USERDATA));
    if (overlay) {
        switch (message) {
        case WM_MOUSEACTIVATE:
            return MA_NOACTIVATE;
        case WM_PAINT:
            overlay->Paint(window);
            return 0;
        case WM_LBUTTONUP:
            if (window == overlay->m_Tab) overlay->ActivateSegment(static_cast<int>(LOWORD(lParam)));
            return 0;
        }
    }
    return DefWindowProcW(window, message, wParam, lParam);
}
