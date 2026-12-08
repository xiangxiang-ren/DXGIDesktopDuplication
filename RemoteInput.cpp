#include "RemoteInput.h"
#include <array>
#include <cstring>

namespace {

bool SetNonblocking(SOCKET socket) {
    u_long enabled = 1;
    return ioctlsocket(socket, FIONBIO, &enabled) == 0;
}

void DisableNagle(SOCKET socket) {
    const BOOL enabled = TRUE;
    setsockopt(socket, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&enabled), sizeof(enabled));
}

constexpr std::array<DWORD, 3> ButtonDown{ MOUSEEVENTF_LEFTDOWN, MOUSEEVENTF_RIGHTDOWN, MOUSEEVENTF_MIDDLEDOWN };
constexpr std::array<DWORD, 3> ButtonUp{ MOUSEEVENTF_LEFTUP, MOUSEEVENTF_RIGHTUP, MOUSEEVENTF_MIDDLEUP };

bool InjectKey(unsigned scanCode, bool extended, bool down) {
    INPUT input{};
    input.type = INPUT_KEYBOARD;
    input.ki.wScan = static_cast<WORD>(scanCode);
    input.ki.dwFlags = KEYEVENTF_SCANCODE | (extended ? KEYEVENTF_EXTENDEDKEY : 0) | (down ? 0 : KEYEVENTF_KEYUP);
    input.ki.dwExtraInfo = RemoteInputMarker;
    return SendInput(1, &input, sizeof(input)) == 1;
}

bool InjectMouse(DWORD flags, LONG x = 0, LONG y = 0, DWORD data = 0) {
    INPUT input{};
    input.type = INPUT_MOUSE;
    input.mi.dx = x;
    input.mi.dy = y;
    input.mi.mouseData = data;
    input.mi.dwFlags = flags;
    input.mi.dwExtraInfo = RemoteInputMarker;
    return SendInput(1, &input, sizeof(input)) == 1;
}

} // namespace

RemoteInputClient::~RemoteInputClient() { Close(); }

bool RemoteInputClient::Configure(const char* address, int port) {
    m_Address.sin_family = AF_INET;
    m_Address.sin_port = htons(static_cast<u_short>(port));
    if (inet_pton(AF_INET, address, &m_Address.sin_addr) != 1) return false;
    m_LocalEndpoint = IsLocalIPv4Address(m_Address.sin_addr.s_addr);
    return true;
}

void RemoteInputClient::Close() {
    if (m_Socket != INVALID_SOCKET) closesocket(m_Socket);
    m_Socket = INVALID_SOCKET;
    m_Queue.clear();
    m_Offset = 0;
    m_Ready = false;
    m_Connecting = false;
}

void RemoteInputClient::Pump(bool active) {
    if (!active || m_LocalEndpoint || !m_Address.sin_addr.s_addr) {
        if (m_Socket != INVALID_SOCKET) Close();
        return;
    }
    const ULONGLONG now = GetTickCount64();
    if (m_Socket == INVALID_SOCKET) {
        if (now < m_NextAttempt) return;
        m_NextAttempt = now + 700;
        m_Socket = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        if (m_Socket == INVALID_SOCKET || !SetNonblocking(m_Socket)) {
            Close();
            return;
        }
        DisableNagle(m_Socket);
        if (connect(m_Socket, reinterpret_cast<const sockaddr*>(&m_Address), sizeof(m_Address)) == SOCKET_ERROR) {
            if (WSAGetLastError() != WSAEWOULDBLOCK) {
                Close();
                return;
            }
            m_Connecting = true;
        }
    }
    if (m_Connecting) {
        fd_set writable, failed;
        FD_ZERO(&writable);
        FD_ZERO(&failed);
        FD_SET(m_Socket, &writable);
        FD_SET(m_Socket, &failed);
        timeval timeout{};
        const int ready = select(0, nullptr, &writable, &failed, &timeout);
        if (ready == SOCKET_ERROR || FD_ISSET(m_Socket, &failed) || now > m_NextAttempt + 2300) {
            Close();
            return;
        }
        if (!FD_ISSET(m_Socket, &writable)) return;
        m_Connecting = false;
    }

    char ready = 0;
    const int received = recv(m_Socket, &ready, 1, 0);
    if (received == 0 || (received == SOCKET_ERROR && WSAGetLastError() != WSAEWOULDBLOCK &&
        WSAGetLastError() != WSAENOTCONN)) {
        Close();
        return;
    }
    if (received == 1) {
        if (ready != 'I') {
            Close();
            return;
        }
        m_Ready = true;
    }
    if (!m_Ready && now > m_NextAttempt + 2300) Close();

    Flush();
}

void RemoteInputClient::Flush() {
    while (m_Ready && !m_Queue.empty()) {
        const auto* bytes = reinterpret_cast<const char*>(&m_Queue.front());
        const int sent = send(m_Socket, bytes + m_Offset, static_cast<int>(sizeof(InputEvent) - m_Offset), 0);
        if (sent == SOCKET_ERROR) {
            if (WSAGetLastError() != WSAEWOULDBLOCK) Close();
            break;
        }
        if (!sent) break;
        m_Offset += sent;
        if (m_Offset == sizeof(InputEvent)) {
            m_Offset = 0;
            m_Queue.pop_front();
        }
    }
}

void RemoteInputClient::Send(InputEvent event) {
    if (!m_Ready) return;
    if (event.kind == InputKind::Move && !m_Queue.empty() && m_Queue.back().kind == InputKind::Move &&
        (m_Queue.size() > 1 || m_Offset == 0)) {
        m_Queue.back() = event;
    }
    else {
        if (m_Queue.size() >= 128) {
            Close();
            return;
        }
        m_Queue.push_back(event);
    }
    Flush();
}

RemoteInputHost::~RemoteInputHost() {
    if (m_Listener != INVALID_SOCKET) closesocket(m_Listener);
}

bool RemoteInputHost::Listen(int port) {
    m_Listener = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (m_Listener == INVALID_SOCKET) return false;
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_port = htons(static_cast<u_short>(port));
    const BOOL exclusive = TRUE;
    return setsockopt(m_Listener, SOL_SOCKET, SO_EXCLUSIVEADDRUSE,
        reinterpret_cast<const char*>(&exclusive), sizeof(exclusive)) == 0 &&
        bind(m_Listener, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) == 0 &&
        listen(m_Listener, 2) == 0 && SetNonblocking(m_Listener);
}

void RemoteInputHost::Run(std::stop_token stop, const UdpStreamer& streamer, RECT desktop) {
    SOCKET peer = INVALID_SOCKET;
    uint32_t peerAddress = 0;
    std::array<bool, 512> keys{};
    std::array<bool, 3> buttons{};
    std::array<char, sizeof(InputEvent) * 64> bytes{};
    size_t offset = 0;

    const auto closePeer = [&] {
        if (peer == INVALID_SOCKET) return;
        closesocket(peer);
        peer = INVALID_SOCKET;
        offset = 0;
        for (unsigned i = 0; i < keys.size(); ++i) {
            if (keys[i]) InjectKey(i % 256, i >= 256, false);
        }
        for (unsigned i = 0; i < buttons.size(); ++i) {
            if (buttons[i]) InjectMouse(ButtonUp[i]);
        }
        keys.fill(false);
        buttons.fill(false);
    };

    const auto inject = [&](const InputEvent& event) {
        switch (event.kind) {
        case InputKind::Move:
            if (event.second >= 0 && event.second <= 65535) {
                const LONG x = desktop.left + MulDiv(event.first, desktop.right - desktop.left - 1, 65535);
                const LONG y = desktop.top + MulDiv(event.second, desktop.bottom - desktop.top - 1, 65535);
                const int virtualWidth = GetSystemMetrics(SM_CXVIRTUALSCREEN);
                const int virtualHeight = GetSystemMetrics(SM_CYVIRTUALSCREEN);
                if (virtualWidth > 1 && virtualHeight > 1) {
                    InjectMouse(MOUSEEVENTF_MOVE | MOUSEEVENTF_ABSOLUTE | MOUSEEVENTF_VIRTUALDESK,
                        MulDiv(x - GetSystemMetrics(SM_XVIRTUALSCREEN), 65535, virtualWidth - 1),
                        MulDiv(y - GetSystemMetrics(SM_YVIRTUALSCREEN), 65535, virtualHeight - 1));
                }
            }
            break;
        case InputKind::Button:
            if (event.first < buttons.size() && event.flags <= 1 &&
                InjectMouse(event.flags ? ButtonDown[event.first] : ButtonUp[event.first])) {
                buttons[event.first] = event.flags != 0;
            }
            break;
        case InputKind::Wheel:
            if (event.flags <= 1 && event.second >= -1200 && event.second <= 1200) {
                InjectMouse(event.flags ? MOUSEEVENTF_HWHEEL : MOUSEEVENTF_WHEEL, 0, 0,
                    static_cast<DWORD>(event.second));
            }
            break;
        case InputKind::Key:
            if (event.first >= 1 && event.first <= 255 && event.flags <= 3 &&
                InjectKey(event.first, event.flags & 2, event.flags & 1)) {
                keys[event.first + (event.flags & 2 ? 256 : 0)] = (event.flags & 1) != 0;
            }
            break;
        }
    };

    while (!stop.stop_requested()) {
        if (peer != INVALID_SOCKET && (!m_Allowed.load() || peerAddress != streamer.ViewerAddress())) closePeer();
        fd_set readable;
        FD_ZERO(&readable);
        FD_SET(m_Listener, &readable);
        if (peer != INVALID_SOCKET) FD_SET(peer, &readable);
        timeval timeout{ 0, 15000 };
        const int selected = select(0, &readable, nullptr, nullptr, &timeout);
        if (selected == SOCKET_ERROR) break;
        if (!selected) continue;

        if (FD_ISSET(m_Listener, &readable)) {
            sockaddr_in from{};
            int length = sizeof(from);
            SOCKET candidate = accept(m_Listener, reinterpret_cast<sockaddr*>(&from), &length);
            if (candidate != INVALID_SOCKET) {
                if (peer == INVALID_SOCKET && m_Allowed.load() && from.sin_addr.s_addr &&
                    from.sin_addr.s_addr == streamer.ViewerAddress() &&
                    !IsLocalIPv4Address(from.sin_addr.s_addr) && SetNonblocking(candidate) &&
                    send(candidate, "I", 1, 0) == 1) {
                    DisableNagle(candidate);
                    peer = candidate;
                    peerAddress = from.sin_addr.s_addr;
                }
                else {
                    closesocket(candidate);
                }
            }
        }
        if (peer == INVALID_SOCKET || !FD_ISSET(peer, &readable)) continue;
        if (!m_Allowed.load() || peerAddress != streamer.ViewerAddress()) {
            closePeer();
            continue;
        }
        // Drain a bounded TCP batch. Old pointer positions do not need to
        // reach the desktop if there is a newer position before the next click.
        const size_t available = offset;
        const int received = recv(peer, bytes.data() + available,
            static_cast<int>(bytes.size() - available), 0);
        if (received == SOCKET_ERROR && WSAGetLastError() == WSAEWOULDBLOCK) continue;
        if (received <= 0) {
            closePeer();
            continue;
        }
        const size_t total = available + received;
        size_t consumed = 0;
        InputEvent pendingMove{};
        while (total - consumed >= sizeof(InputEvent)) {
            InputEvent event{};
            std::memcpy(&event, bytes.data() + consumed, sizeof(event));
            consumed += sizeof(event);
            if (!m_Allowed.load() || peerAddress != streamer.ViewerAddress()) {
                closePeer();
                break;
            }
            if (event.kind == InputKind::Move) {
                pendingMove = event;
                continue;
            }
            if (pendingMove.kind == InputKind::Move) {
                inject(pendingMove);
                pendingMove = {};
            }
            inject(event);
        }
        if (peer != INVALID_SOCKET) {
            if (pendingMove.kind == InputKind::Move && m_Allowed.load()) inject(pendingMove);
            offset = total - consumed;
            if (offset) std::memmove(bytes.data(), bytes.data() + consumed, offset);
        }
    }
    closePeer();
}
