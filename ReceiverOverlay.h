#pragma once

#include "UdpStreamer.h"
#include <windows.h>
#include <string>

class ReceiverOverlay {
public:
    bool Create(HWND receiver, UdpStreamer& streamer, bool canConfigure);
    void Tick();
    bool HandleDockPointer(POINT clientPoint);
    void TogglePinned();
    void MoveLocalCursorToToolbar() const;
    bool IsPinned() const { return m_Pinned; }
    void SetStats(std::wstring text, int actualHeight = 0);
    bool HandleCommand(UINT command);
    void Close();

private:
    static LRESULT CALLBACK WindowProc(HWND window, UINT message, WPARAM wParam, LPARAM lParam);
    void UpdateLayout(const POINT* localPointer);
    void ActivateSegment(int x);
    void Paint(HWND window);

    HWND m_Receiver = nullptr;
    HWND m_Tab = nullptr;
    HWND m_Hud = nullptr;
    UdpStreamer* m_Streamer = nullptr;
    ViewerOptions m_Options{0, 0, 0, AdaptiveColor};
    std::wstring m_Stats = L"正在等待画面";
    ULONGLONG m_LastHover = 0;
    bool m_CanConfigure = false;
    bool m_ShowStats = true;
    bool m_Expanded = false;
    bool m_Pinned = false;
    bool m_MenuOpen = false;
};
