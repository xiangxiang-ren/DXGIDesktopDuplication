#pragma once

#include "UdpStreamer.h"
#include <windows.h>
#include <atomic>
#include <deque>
#include <stop_token>

enum class InputKind : uint8_t { Move = 1, Button, Wheel, Key };

struct InputEvent {
    InputKind kind;
    uint8_t flags;
    uint16_t first;
    int32_t second;
};
static_assert(sizeof(InputEvent) == 8);

class RemoteInputClient {
public:
    ~RemoteInputClient();
    bool Configure(const char* address, int port);
    void Pump(bool active);
    void Send(InputEvent event);
    void Close();
    bool Ready() const { return m_Ready; }
    bool IsLocalEndpoint() const { return m_LocalEndpoint; }

private:
    void Flush();
    sockaddr_in m_Address{};
    SOCKET m_Socket = INVALID_SOCKET;
    std::deque<InputEvent> m_Queue;
    size_t m_Offset = 0;
    ULONGLONG m_NextAttempt = 0;
    bool m_Ready = false;
    bool m_Connecting = false;
    bool m_LocalEndpoint = false;
};

class RemoteInputHost {
public:
    ~RemoteInputHost();
    bool Listen(int port);
    void Run(std::stop_token stop, const UdpStreamer& streamer, RECT desktop);
    bool ToggleAllowed() { return m_Allowed = !m_Allowed.load(); }

private:
    SOCKET m_Listener = INVALID_SOCKET;
    std::atomic_bool m_Allowed{};
};

constexpr ULONG_PTR RemoteInputMarker = 0x44584749;
