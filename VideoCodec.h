#pragma once
#include <cstdint>
#include <deque>
#include <span>
#include <utility>
#include <string>
#include <vector>
extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/opt.h>
#include <libavutil/imgutils.h>
#include <libavutil/hwcontext.h>
#include <libswscale/swscale.h>
}

struct EncoderSettings {
    int sourceWidth;
    int sourceHeight;
    int width;
    int height;
    int bitrateMbps;
    int fps;
    bool grayscale;
    bool operator==(const EncoderSettings&) const = default;
};

struct DecodedFrame {
    std::vector<uint8_t> pixels;
    int width = 0;
    int height = 0;
    int64_t pts = AV_NOPTS_VALUE;
};

enum class DecodeResult { Frame, Waiting, Error };

bool IsH264StartFrame(std::span<const uint8_t> data);

class VideoCodec {
public:
    VideoCodec();
    explicit VideoCodec(const EncoderSettings& settings);
    bool CanEncode() const { return m_EncCtx && m_EncFrame && m_EncSwsCtx; }
    const std::string& EncoderError() const { return m_EncoderError; }
    const char* EncoderName() const;
    bool UsesIntelDecoder() const;
    ~VideoCodec();

    bool ConvertFrame(const uint8_t* bgraData, int stride);
    bool Encode(AVPacket* outPacket, int64_t captureUs, int64_t& encodedCaptureUs);
    bool ReceiveEncodedPacket(AVPacket* outPacket, int64_t& encodedCaptureUs);
    bool HasPendingEncodedFrames() const { return !m_CaptureTimes.empty(); }
    void RequestKeyFrame() { m_LastIdrUs = AV_NOPTS_VALUE; }
    DecodeResult Decode(AVPacket* inPacket, DecodedFrame& frame, bool keyFrame);
    void ResetDecoder();
    int GetLastPacketSize() const { return m_LastPacketSize; }

private:
    bool OpenDecoder(bool qsv);
    int DecodePacket(AVPacket* packet);

    std::string m_EncoderError;
    int m_SourceHeight = 0;
    bool m_Grayscale = false;
    AVCodecContext* m_EncCtx = nullptr;
    AVFrame* m_EncFrame = nullptr;
    SwsContext* m_EncSwsCtx = nullptr;

    AVCodecContext* m_DecCtx = nullptr;
    AVFrame* m_DecFrame = nullptr;
    SwsContext* m_DecSwsCtx = nullptr;

    int m_LastPacketSize = 0;
    int64_t m_Pts = 0;
    std::deque<std::pair<int64_t, int64_t>> m_CaptureTimes;
    int64_t m_LastIdrUs = AV_NOPTS_VALUE;
};