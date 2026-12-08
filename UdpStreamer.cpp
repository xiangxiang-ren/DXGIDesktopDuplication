#include "UdpStreamer.h"
#include <cstring>
#include <iostream>
#include <iphlpapi.h>
#pragma comment(lib, "iphlpapi.lib")

extern "C" {
#include <libavutil/time.h>
}

namespace {
constexpr char Subscribe[] = "DXGI-VIEW/1";
constexpr char Configure[] = "DXGI-CFG/1";
constexpr char Reply[] = "DXGI-ACK/1";
constexpr char CursorCapability[] = "DXGI-LAYER/1";
constexpr char CursorPacket[] = "DXGI-PTR/1";
constexpr char ClockRequest[] = "DXGI-TIME/1";
constexpr char ClockResponse[] = "DXGI-TIME/R1";
constexpr char RecoverFrame[] = "DXGI-IDR/1";
constexpr int SlicePayload = 1400;
constexpr size_t MaxFrameBytes = 16 * 1024 * 1024;
constexpr ULONGLONG SliceTimeoutMs = 160;
constexpr ULONGLONG RecoveryIntervalMs = 300;
constexpr ULONGLONG ClockSampleLifetimeMs = 4500;
constexpr int64_t MaxRoundTripUs = 1000000;

struct ClockTimes {
    int64_t requestUs;
    int64_t hostReceiveUs;
    int64_t hostSendUs;
};

constexpr bool IsClockTime(int64_t timestamp) {
    return timestamp > 0 && timestamp < INT64_MAX / 4;
}

bool ValidOptions(const ViewerOptions& options) {
    return options.resolution <= 3 && options.mode <= LosslessColor &&
        (options.fps == 0 || options.fps == 30 || options.fps == 60 ||
         options.fps == 75 || options.fps == 120) &&
        options.bitrate <= 100;
}
constexpr uint64_t HeartbeatMs = 500;
constexpr uint64_t ViewerTimeoutMs = 2000;
}

bool IsLocalIPv4Address(uint32_t address) {
    if ((ntohl(address) >> 24) == 127) return true;
    ULONG bytes = 0;
    if (GetIpAddrTable(nullptr, &bytes, FALSE) != ERROR_INSUFFICIENT_BUFFER) return false;
    std::vector<uint8_t> buffer(bytes);
    auto* table = reinterpret_cast<PMIB_IPADDRTABLE>(buffer.data());
    if (GetIpAddrTable(table, &bytes, FALSE) != NO_ERROR) return false;
    for (DWORD i = 0; i < table->dwNumEntries; ++i) {
        if (table->table[i].dwAddr == address) return true;
    }
    return false;
}

UdpStreamer::UdpStreamer() {
    // 初始化目标地址结构体为零
    m_TargetAddr = {};
    WSADATA wsaData;
    WSAStartup(MAKEWORD(2, 2), &wsaData);
}

UdpStreamer::~UdpStreamer() {
    if (m_Socket != INVALID_SOCKET) closesocket(m_Socket);
    WSACleanup();
}

bool UdpStreamer::InitSender(const char* targetIp, int port) {
    m_IsSender = true;
    m_Socket = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (m_Socket == INVALID_SOCKET) return false;

    m_TargetAddr.sin_family = AF_INET;
    m_TargetAddr.sin_port = htons(port);
    return inet_pton(AF_INET, targetIp, &m_TargetAddr.sin_addr) == 1;
}

bool UdpStreamer::InitHost(int port) {
    m_IsSender = true;
    m_IsHost = true;
    m_Socket = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (m_Socket == INVALID_SOCKET) return false;

    sockaddr_in address = {};
    address.sin_family = AF_INET;
    address.sin_port = htons(port);
    const BOOL exclusive = TRUE;
    if (setsockopt(m_Socket, SOL_SOCKET, SO_EXCLUSIVEADDRUSE,
        reinterpret_cast<const char*>(&exclusive), sizeof(exclusive)) == SOCKET_ERROR) return false;
    if (bind(m_Socket, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) == SOCKET_ERROR) return false;

    u_long enabled = 1;
    return ioctlsocket(m_Socket, FIONBIO, &enabled) == 0;
}

bool UdpStreamer::HasViewer() {
    if (!m_IsHost) return true;

    const uint64_t now = GetTickCount64();
    for (int i = 0; i < 8; ++i) {
        char message[sizeof(ClockRequest) + sizeof(int64_t)];
        sockaddr_in viewer = {};
        int addressSize = sizeof(viewer);
        const int bytes = recvfrom(m_Socket, message, sizeof(message), 0,
            reinterpret_cast<sockaddr*>(&viewer), &addressSize);
        if (bytes == SOCKET_ERROR) {
            if (WSAGetLastError() == WSAEMSGSIZE) continue;
            break;
        }
        const bool heartbeat = bytes == sizeof(Subscribe) && memcmp(message, Subscribe, sizeof(Subscribe)) == 0;
        const bool configure = bytes == sizeof(Configure) + sizeof(ViewerOptions) &&
            memcmp(message, Configure, sizeof(Configure)) == 0;
        const bool cursor = bytes == sizeof(CursorCapability) &&
            memcmp(message, CursorCapability, sizeof(CursorCapability)) == 0;
        const bool clock = bytes == sizeof(ClockRequest) + sizeof(int64_t) &&
            memcmp(message, ClockRequest, sizeof(ClockRequest)) == 0;
        const bool recover = bytes == sizeof(RecoverFrame) &&
            memcmp(message, RecoverFrame, sizeof(RecoverFrame)) == 0;
        if (!heartbeat && !configure && !cursor && !clock && !recover) continue;

        const bool active = m_LastSubscription && now - m_LastSubscription < ViewerTimeoutMs;
        if (active && (m_TargetAddr.sin_addr.s_addr != viewer.sin_addr.s_addr ||
            m_TargetAddr.sin_port != viewer.sin_port)) continue;
        if (recover) {
            if (active && now - m_LastRecoveryRequestAt >= RecoveryIntervalMs) {
                m_KeyFrameRequested = true;
                m_LastRecoveryRequestAt = now;
                std::cout << "[SENDER] Viewer requested a recovery keyframe.\n";
            }
            continue;
        }
        if (clock) {
            if (!active) continue;
            ClockTimes times{};
            memcpy(&times.requestUs, message + sizeof(ClockRequest), sizeof(times.requestUs));
            times.hostReceiveUs = av_gettime();
            char response[sizeof(ClockResponse) + sizeof(times)];
            memcpy(response, ClockResponse, sizeof(ClockResponse));
            times.hostSendUs = av_gettime();
            memcpy(response + sizeof(ClockResponse), &times, sizeof(times));
            sendto(m_Socket, response, sizeof(response), 0,
                reinterpret_cast<const sockaddr*>(&viewer), sizeof(viewer));
            continue;
        }
        if (!active) {
            m_HostOptions = {};
            m_ReplyPending = false;
            m_CursorLayer = false;
            m_KeyFrameRequested = false;
            m_LastRecoveryRequestAt = 0;
        }
        if (configure) {
            ViewerOptions options{};
            memcpy(&options, message + sizeof(Configure), sizeof(options));
            if (!ValidOptions(options)) continue;
            m_HostOptions = options;
            m_ReplyPending = true;
        }
        if (cursor) m_CursorLayer = true;
        m_TargetAddr = viewer;
        m_LastSubscription = now;
    }
    const bool active = m_LastSubscription && now - m_LastSubscription < ViewerTimeoutMs;
    const uint32_t address = active ? m_TargetAddr.sin_addr.s_addr : 0;
    if (address != ViewerAddress()) m_ViewerAddress.store(address, std::memory_order_relaxed);
    return active;
}

bool UdpStreamer::TakeKeyFrameRequest() {
    const bool requested = m_KeyFrameRequested;
    m_KeyFrameRequested = false;
    return requested;
}

bool UdpStreamer::TakeVideoLoss() {
    const bool lost = m_VideoLoss;
    m_VideoLoss = false;
    return lost;
}

void UdpStreamer::RequestKeyFrame() {
    if (!m_IsViewer) return;
    const ULONGLONG now = GetTickCount64();
    if (now - m_LastRecoveryRequestAt < RecoveryIntervalMs) return;
    m_LastRecoveryRequestAt = now;
    sendto(m_Socket, RecoverFrame, sizeof(RecoverFrame), 0,
        reinterpret_cast<const sockaddr*>(&m_TargetAddr), sizeof(m_TargetAddr));
}

void UdpStreamer::ReplyToViewer(ViewerOptions options, bool applied) {
    if (!m_ReplyPending) return;
    m_ReplyPending = false;
    const ViewerReply reply{ options, applied ? 1u : 2u };
    char message[sizeof(Reply) + sizeof(reply)];
    memcpy(message, Reply, sizeof(Reply));
    memcpy(message + sizeof(Reply), &reply, sizeof(reply));
    sendto(m_Socket, message, sizeof(message), 0,
        reinterpret_cast<const sockaddr*>(&m_TargetAddr), sizeof(m_TargetAddr));
}

void UdpStreamer::SendPointer(RemotePointer pointer, bool force) {
    if (!m_CursorLayer) return;
    const ULONGLONG now = GetTickCount64();
    if (!force && pointer == m_SentPointer && now - m_PointerSentAt < 350) return;
    char message[sizeof(CursorPacket) + sizeof(pointer)];
    memcpy(message, CursorPacket, sizeof(CursorPacket));
    memcpy(message + sizeof(CursorPacket), &pointer, sizeof(pointer));
    if (sendto(m_Socket, message, sizeof(message), 0,
        reinterpret_cast<const sockaddr*>(&m_TargetAddr), sizeof(m_TargetAddr)) != SOCKET_ERROR) {
        m_SentPointer = pointer;
        m_PointerSentAt = now;
    }
}

void UdpStreamer::SendFrame(const uint8_t* data, int size, FrameTiming timing) {
    if (!m_IsSender || size <= 0 || static_cast<size_t>(size) > MaxFrameBytes) return;

    const auto totalSlices = static_cast<uint16_t>((size + SlicePayload - 1) / SlicePayload);

    // 全局帧号自增
    static uint16_t frameId = 0;
    frameId++;

    for (uint16_t i = 0; i < totalSlices; ++i) {
        int offset = i * SlicePayload;
        int chunkSize = min(SlicePayload, size - offset);

        PacketHeader header;
        header.frameId = frameId;
        header.totalSlices = totalSlices;
        header.sliceIndex = i;
        header.timing = timing;
        header.dataSize = chunkSize;

        // 组装包：[Header] + [Data]
        std::vector<uint8_t> packet(sizeof(PacketHeader) + chunkSize);
        memcpy(packet.data(), &header, sizeof(PacketHeader));
        memcpy(packet.data() + sizeof(PacketHeader), data + offset, chunkSize);

        sendto(m_Socket, (const char*)packet.data(), (int)packet.size(), 0, (sockaddr*)&m_TargetAddr, sizeof(m_TargetAddr));
    }
}

bool UdpStreamer::InitReceiver(int port, const char* hostIp) {
    m_IsSender = false;
    m_Socket = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (m_Socket == INVALID_SOCKET) return false;

    // 接收端建议设置大一点的缓冲区，防止丢包
    int rcvbuf = 16 * 1024 * 1024;
    setsockopt(m_Socket, SOL_SOCKET, SO_RCVBUF, (char*)&rcvbuf, sizeof(rcvbuf));

    sockaddr_in localAddr = {};
    localAddr.sin_family = AF_INET;
    localAddr.sin_port = hostIp ? 0 : htons(port);
    localAddr.sin_addr.s_addr = INADDR_ANY;
    if (hostIp) {
        m_IsViewer = true;
        m_TargetAddr.sin_family = AF_INET;
        m_TargetAddr.sin_port = htons(port);
        if (inet_pton(AF_INET, hostIp, &m_TargetAddr.sin_addr) != 1) return false;
        m_HostSharesClock = IsLocalIPv4Address(m_TargetAddr.sin_addr.s_addr);
    }

    if (bind(m_Socket, (sockaddr*)&localAddr, sizeof(localAddr)) == SOCKET_ERROR) {
        return false;
    }

    // Wake periodically to let the worker stop when the window closes.
    const DWORD timeoutMs = 100;
    return setsockopt(m_Socket, SOL_SOCKET, SO_RCVTIMEO,
        reinterpret_cast<const char*>(&timeoutMs), sizeof(timeoutMs)) == 0;
}

std::optional<ClockEstimate> UdpStreamer::EstimateClock() const {
    if (!m_IsViewer || m_HostSharesClock) return ClockEstimate{ 0, 0 };
    const ULONGLONG now = GetTickCount64();
    const ClockSample* best = nullptr;
    for (const auto& sample : m_ClockSamples) {
        if (sample.measuredAt && now - sample.measuredAt < ClockSampleLifetimeMs &&
            (!best || sample.estimate.roundTripUs < best->estimate.roundTripUs ||
             (sample.estimate.roundTripUs == best->estimate.roundTripUs && sample.measuredAt > best->measuredAt))) {
            best = &sample;
        }
    }
    return best ? std::optional{ best->estimate } : std::nullopt;
}

bool UdpStreamer::HasRecentHostTraffic() const {
    const ULONGLONG last = m_LastHostTraffic.load(std::memory_order_relaxed);
    return last && GetTickCount64() - last < 3000;
}

int UdpStreamer::ReceiveFrame(std::vector<uint8_t>& outFrameData, FrameTiming& timing) {
    const ULONGLONG receiveAt = GetTickCount64();
    if (m_ExpectedSlices && receiveAt - m_LastSliceAt >= SliceTimeoutMs) {
        m_ExpectedSlices = 0;
        m_VideoLoss = true;
    }
    if (m_IsViewer) {
        const uint64_t now = GetTickCount64();
        if (!m_LastHeartbeat || now - m_LastHeartbeat >= HeartbeatMs) {
            sendto(m_Socket, Subscribe, sizeof(Subscribe), 0,
                reinterpret_cast<const sockaddr*>(&m_TargetAddr), sizeof(m_TargetAddr));
            sendto(m_Socket, CursorCapability, sizeof(CursorCapability), 0,
                reinterpret_cast<const sockaddr*>(&m_TargetAddr), sizeof(m_TargetAddr));
            const ViewerOptions options = m_ViewerOptions.load();
            char message[sizeof(Configure) + sizeof(options)];
            memcpy(message, Configure, sizeof(Configure));
            memcpy(message + sizeof(Configure), &options, sizeof(options));
            sendto(m_Socket, message, sizeof(message), 0,
                reinterpret_cast<const sockaddr*>(&m_TargetAddr), sizeof(m_TargetAddr));
            if (!m_HostSharesClock) {
                char clock[sizeof(ClockRequest) + sizeof(m_LastClockRequest)];
                memcpy(clock, ClockRequest, sizeof(ClockRequest));
                m_LastClockRequest = av_gettime();
                memcpy(clock + sizeof(ClockRequest), &m_LastClockRequest, sizeof(m_LastClockRequest));
                sendto(m_Socket, clock, sizeof(clock), 0,
                    reinterpret_cast<const sockaddr*>(&m_TargetAddr), sizeof(m_TargetAddr));
            }
            m_LastHeartbeat = now;
        }
    }

    if (m_ReceivedPointer.visible && GetTickCount64() - m_PointerReceivedAt >= 2000) {
        m_ReceivedPointer = {};
    }
    uint8_t buffer[1500];
    sockaddr_in senderAddr;
    int senderAddrSize = sizeof(senderAddr);

    int bytesReceived = recvfrom(m_Socket, (char*)buffer, sizeof(buffer), 0, (sockaddr*)&senderAddr, &senderAddrSize);
    if (bytesReceived == SOCKET_ERROR) {
        const int error = WSAGetLastError();
        if (error == WSAETIMEDOUT || error == WSAEMSGSIZE || error == WSAECONNRESET) return 0;
        std::cerr << "[RECEIVER] recvfrom failed: " << error << '\n';
        return -1;
    }
    if (bytesReceived == 0) return 0;
    if (m_IsViewer && (senderAddr.sin_addr.s_addr != m_TargetAddr.sin_addr.s_addr ||
        senderAddr.sin_port != m_TargetAddr.sin_port)) return 0;
    if (m_IsViewer) m_LastHostTraffic.store(GetTickCount64(), std::memory_order_relaxed);

    if (m_IsViewer && bytesReceived == sizeof(ClockResponse) + sizeof(ClockTimes) &&
        memcmp(buffer, ClockResponse, sizeof(ClockResponse)) == 0) {
        const int64_t arrivedUs = av_gettime();
        ClockTimes times{};
        memcpy(&times, buffer + sizeof(ClockResponse), sizeof(times));
        if (times.requestUs == m_LastClockRequest && IsClockTime(times.requestUs) &&
            IsClockTime(times.hostReceiveUs) && IsClockTime(times.hostSendUs) &&
            arrivedUs >= times.requestUs && times.hostSendUs >= times.hostReceiveUs) {
            const int64_t roundTripUs = arrivedUs - times.requestUs - (times.hostSendUs - times.hostReceiveUs);
            if (roundTripUs >= 0 && roundTripUs <= MaxRoundTripUs) {
                const int64_t offsetUs = (times.hostReceiveUs - times.requestUs + times.hostSendUs - arrivedUs) / 2;
                m_ClockSamples[m_NextClockSample] = {{ offsetUs, roundTripUs }, GetTickCount64()};
                m_NextClockSample = (m_NextClockSample + 1) % m_ClockSamples.size();
                m_LastClockRequest = 0;
            }
        }
        return 0;
    }
    if (m_IsViewer && bytesReceived == sizeof(CursorPacket) + sizeof(RemotePointer) &&
        memcmp(buffer, CursorPacket, sizeof(CursorPacket)) == 0) {
        RemotePointer pointer{};
        memcpy(&pointer, buffer + sizeof(CursorPacket), sizeof(pointer));
        if (pointer.visible <= 1) {
            m_ReceivedPointer = pointer;
            m_PointerReceivedAt = GetTickCount64();
        }
        return 0;
    }
    if (m_IsViewer && bytesReceived == sizeof(Reply) + sizeof(ViewerReply) &&
        memcmp(buffer, Reply, sizeof(Reply)) == 0) {
        ViewerReply reply{};
        memcpy(&reply, buffer + sizeof(Reply), sizeof(reply));
        m_ViewerReply.store(reply);
        return 0;
    }
    if (bytesReceived < sizeof(PacketHeader)) return 0;

    PacketHeader header;
    memcpy(&header, buffer, sizeof(PacketHeader));
    if (header.totalSlices == 0 || header.sliceIndex >= header.totalSlices ||
        header.dataSize == 0 || header.dataSize > SlicePayload ||
        (header.sliceIndex + 1 < header.totalSlices && header.dataSize != SlicePayload) ||
        (static_cast<size_t>(header.totalSlices) - 1) * SlicePayload >= MaxFrameBytes ||
        bytesReceived != sizeof(PacketHeader) + header.dataSize) return 0;

    const uint16_t previousFrame = m_CurrentFrameId;
    const auto advance = static_cast<uint16_t>(header.frameId - previousFrame);
    if (m_HaveFrameId && (advance >= 0x8000 || !advance) &&
        receiveAt - m_LastSliceAt > ViewerTimeoutMs) {
        // A restarted sender can begin at a lower sequence number.
        m_HaveFrameId = false;
        m_VideoLoss = true;
    }
    if (m_HaveFrameId && advance >= 0x8000) return 0; // Late fragment from an older frame.
    if (!m_HaveFrameId || advance) {
        if (m_HaveFrameId && (m_ExpectedSlices || advance > 1)) m_VideoLoss = true;
        m_HaveFrameId = true;
        m_CurrentFrameId = header.frameId;
        m_ExpectedSlices = header.totalSlices;
        m_ReceivedSlices = 0;
        m_AssembleBuffer.clear();
        m_ReceivedFlags.assign(m_ExpectedSlices, false);
    }
    if (header.totalSlices != m_ExpectedSlices || m_ReceivedFlags[header.sliceIndex]) return 0;
    const size_t offset = static_cast<size_t>(header.sliceIndex) * SlicePayload;
    const size_t end = offset + header.dataSize;
    if (end > MaxFrameBytes) return 0;
    if (end > m_AssembleBuffer.size()) m_AssembleBuffer.resize(end);
    memcpy(m_AssembleBuffer.data() + offset, buffer + sizeof(PacketHeader), header.dataSize);
    m_LastSliceAt = GetTickCount64();
    m_ReceivedFlags[header.sliceIndex] = true;

    if (++m_ReceivedSlices != m_ExpectedSlices) return 0;
    timing = header.timing;
    m_AssembleBuffer.swap(outFrameData);
    m_ExpectedSlices = 0;
    return static_cast<int>(outFrameData.size());
}
