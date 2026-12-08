#pragma once
#define WIN32_LEAN_AND_MEAN
#include <winsock2.h>
#include <ws2tcpip.h>
#pragma comment(lib, "ws2_32.lib")

#include <array>
#include <atomic>
#include <optional>
#include <vector>
#include <cstdint>

// 自定义包头
struct FrameTiming {
    int64_t captureTimeUs;
    int64_t sendTimeUs;
};

#pragma pack(push, 1)
struct PacketHeader {
    uint16_t frameId;    // 帧号
    uint16_t totalSlices;// 这一帧被切成了几片
    uint16_t sliceIndex; // 当前是第几片
    FrameTiming timing;
    uint16_t dataSize;   // 这一片的数据长度
};
#pragma pack(pop)

bool IsLocalIPv4Address(uint32_t networkOrderAddress);

struct ClockEstimate {
    int64_t hostOffsetUs;
    int64_t roundTripUs;
};

struct RemotePointer {
    uint16_t x = 0;
    uint16_t y = 0;
    uint16_t visible = 0;
    bool operator==(const RemotePointer&) const = default;
};
static_assert(sizeof(RemotePointer) == 6);

enum ViewerMode : uint8_t {
    HostDefault, LegacyColor, LegacyTurbo, LegacyOffice, AdaptiveColor, AdaptiveGray, CompressedColor, LosslessColor
};

struct ViewerOptions {
    uint8_t resolution = 0; // 0 = host default, 1 = 720p, 2 = 1080p, 3 = 1440p
    uint8_t fps = 0;        // 0 = host default
    uint8_t bitrate = 0;    // 0 = host default, otherwise Mbps
    uint8_t mode = HostDefault;
    bool operator==(const ViewerOptions&) const = default;
};

struct ViewerReply {
    ViewerOptions options;
    uint32_t result = 0; // 0 = pending, 1 = applied, 2 = rejected
};
static_assert(sizeof(ViewerOptions) == 4 && sizeof(ViewerReply) == 8);

class UdpStreamer {
public:
    UdpStreamer();
    ~UdpStreamer();

    // 作为发送端（发送至目标IP和端口）
    bool InitSender(const char* targetIp, int port);
    bool InitHost(int port);
    bool HasViewer();
    bool TakeKeyFrameRequest();
    void RequestKeyFrame();
    bool TakeVideoLoss();
    bool UsesCursorLayer() const { return m_CursorLayer; }
    void SendPointer(RemotePointer pointer, bool force);
    RemotePointer ReceivedPointer() const { return m_ReceivedPointer; }
    std::optional<ClockEstimate> EstimateClock() const;
    bool ExpectsHostHeartbeats() const { return m_IsViewer; }
    bool HasRecentHostTraffic() const;
    uint32_t ViewerAddress() const { return m_ViewerAddress.load(std::memory_order_relaxed); }
    ViewerOptions HostOptions() const { return m_HostOptions; }
    void ReplyToViewer(ViewerOptions options, bool applied);
    void SetViewerOptions(ViewerOptions options) { m_ViewerOptions.store(options); }
    ViewerReply GetViewerReply() const { return m_ViewerReply.load(); }
    // 发送一帧 H.264 数据（内部自动切片）
    void SendFrame(const uint8_t* data, int size, FrameTiming timing);

    // 作为接收端（监听端口）
    bool InitReceiver(int port, const char* hostIp = nullptr);
    // 接收并重组一帧数据（返回完整帧大小，0表示没收到完整帧，-1表示出错）
    int ReceiveFrame(std::vector<uint8_t>& outFrameData, FrameTiming& timing);

private:
    SOCKET m_Socket = INVALID_SOCKET;
    sockaddr_in m_TargetAddr;
    bool m_IsSender = false;
    bool m_IsHost = false;
    bool m_IsViewer = false;
    bool m_HostSharesClock = false;
    uint64_t m_LastSubscription = 0;
    uint64_t m_LastHeartbeat = 0;
    std::atomic<ULONGLONG> m_LastHostTraffic{};
    struct ClockSample {
        ClockEstimate estimate{};
        ULONGLONG measuredAt = 0;
    };
    int64_t m_LastClockRequest = 0;
    std::array<ClockSample, 8> m_ClockSamples{};
    size_t m_NextClockSample = 0;
    bool m_CursorLayer = false;
    RemotePointer m_SentPointer{};
    RemotePointer m_ReceivedPointer{};
    ULONGLONG m_PointerSentAt = 0;
    ULONGLONG m_PointerReceivedAt = 0;
    ULONGLONG m_LastRecoveryRequestAt = 0;
    bool m_KeyFrameRequested = false;
    ViewerOptions m_HostOptions{};
    bool m_ReplyPending = false;
    std::atomic<uint32_t> m_ViewerAddress{};
    std::atomic<ViewerOptions> m_ViewerOptions{};
    std::atomic<ViewerReply> m_ViewerReply{};

    // 接收重组缓冲区
    std::vector<uint8_t> m_AssembleBuffer;
    std::vector<bool> m_ReceivedFlags;
    uint16_t m_CurrentFrameId = 0;
    ULONGLONG m_LastSliceAt = 0;
    bool m_HaveFrameId = false;
    bool m_VideoLoss = false;
    uint16_t m_ExpectedSlices = 0;
    uint16_t m_ReceivedSlices = 0;
};