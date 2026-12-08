#include "VideoCodec.h"
#include <cstring>
#include <string_view>
#include <initializer_list>
#include <iostream>
#include <string>
#include <utility>

extern "C" {
#include <libavutil/time.h>
}

namespace {

struct H264Headers {
    bool sps = false;
    bool pps = false;
    bool idr = false;
};

H264Headers InspectH264Headers(std::span<const uint8_t> data) {
    H264Headers headers;
    for (size_t i = 2; i + 1 < data.size(); ++i) {
        if (data[i - 2] != 0 || data[i - 1] != 0 || data[i] != 1) continue;
        const unsigned type = data[i + 1] & 31;
        if (type == 7) headers.sps = true;
        if (type == 8) headers.pps = true;
        if (type == 5) {
            headers.idr = true;
            break;
        }
        if (type >= 1 && type <= 4) break;
    }
    return headers;
}

int OpenIntelDevice(AVCodecContext& context) {
    AVDictionary* options = nullptr;
    av_dict_set(&options, "child_device_type", "d3d11va", 0);
    const int result = av_hwdevice_ctx_create(&context.hw_device_ctx, AV_HWDEVICE_TYPE_QSV,
        "hw", options, 0);
    av_dict_free(&options);
    return result;
}

int SetCodecOptions(AVCodecContext& context,
    std::initializer_list<std::pair<const char*, const char*>> options) {
    for (const auto& [name, value] : options) {
        const int result = av_opt_set(context.priv_data, name, value, 0);
        if (result < 0) return result;
    }
    return 0;
}

int OpenH264Encoder(AVCodecContext& context, const AVCodec* codec, std::string_view name) {
    // In-band SPS/PPS and explicit IDRs allow recovery without reconnecting.
    int result;
    if (name == "h264_amf") {
        context.flags |= AV_CODEC_FLAG_LOW_DELAY;
        result = SetCodecOptions(context, {{"usage", "ultralowlatency"}, {"preanalysis", "false"}, {"forced_idr", "1"}});
    }
    else if (name == "h264_qsv") {
        result = OpenIntelDevice(context);
        if (result < 0) return result;
        context.flags |= AV_CODEC_FLAG_GLOBAL_HEADER;
        result = SetCodecOptions(context, {{"async_depth", "1"}, {"preset", "veryfast"},
            {"look_ahead", "0"}, {"forced_idr", "1"}});
    }
    else {
        result = SetCodecOptions(context, {{"preset", "ultrafast"}, {"tune", "zerolatency"}, {"forced-idr", "1"},
            {"x264-params", "annexb=1:repeat-headers=1"}});
    }
    if (result < 0) return result;
    result = avcodec_open2(&context, codec, nullptr);
    if (result >= 0 && name == "h264_qsv") {
        const auto headers = InspectH264Headers({context.extradata, static_cast<size_t>(context.extradata_size)});
        if (!headers.sps || !headers.pps) return AVERROR_INVALIDDATA;
    }
    return result;
}

AVPixelFormat SelectIntelDecodeFormat(AVCodecContext*, const AVPixelFormat* formats) {
    // QSV still decodes in hardware, yielding NV12 in system memory for GDI.
    for (auto format = formats; *format != AV_PIX_FMT_NONE; ++format) {
        if (*format == AV_PIX_FMT_NV12) return *format;
    }
    return AV_PIX_FMT_NONE;
}

} // namespace

bool IsH264StartFrame(std::span<const uint8_t> data) {
    const auto headers = InspectH264Headers(data);
    return headers.sps && headers.pps && headers.idr;
}

VideoCodec::VideoCodec(const EncoderSettings& settings)
    : m_SourceHeight(settings.sourceHeight), m_Grayscale(settings.grayscale) {
    const auto recordFailure = [this](const char* name, const char* reason) {
        if (!m_EncoderError.empty()) m_EncoderError += '\n';
        m_EncoderError += std::string(name) + ": " + reason;
        std::cerr << "[SENDER] " << name << ": " << reason << '\n';
    };

    for (const char* name : { "h264_amf", "h264_qsv", "libx264" }) {
        const AVCodec* codec = avcodec_find_encoder_by_name(name);
        if (!codec) {
            recordFailure(name, "Encoder unavailable in the bundled FFmpeg libraries.");
            continue;
        }

        m_EncCtx = avcodec_alloc_context3(codec);
        if (!m_EncCtx) {
            recordFailure(name, "Could not allocate an encoder context.");
            return;
        }
        m_EncCtx->width = settings.width;
        m_EncCtx->height = settings.height;
        m_EncCtx->time_base = { 1, settings.fps };
        m_EncCtx->framerate = { settings.fps, 1 };
        const std::string_view encoderName{name};
        m_EncCtx->pix_fmt = encoderName == "h264_qsv" ? AV_PIX_FMT_NV12 : AV_PIX_FMT_YUV420P;
        if (m_Grayscale) m_EncCtx->color_range = AVCOL_RANGE_JPEG;
        m_EncCtx->bit_rate = settings.bitrateMbps * 1000000LL;
        m_EncCtx->gop_size = settings.fps;
        m_EncCtx->max_b_frames = 0;

        const int result = OpenH264Encoder(*m_EncCtx, codec, encoderName);
        if (result < 0) {
            char message[AV_ERROR_MAX_STRING_SIZE] = {};
            av_strerror(result, message, sizeof(message));
            recordFailure(name, message);
            avcodec_free_context(&m_EncCtx);
            continue;
        }

        std::cout << "[SENDER] Encoder: " << name << (encoderName == "libx264" ? " (CPU software)" : " (hardware)")
            << std::endl;
        m_EncoderError.clear();
        break;
    }

    if (!m_EncCtx) return;
    m_EncFrame = av_frame_alloc();
    if (!m_EncFrame) {
        recordFailure(m_EncCtx->codec->name, "Could not allocate a video frame.");
        return;
    }
    m_EncFrame->format = m_EncCtx->pix_fmt;
    m_EncFrame->width = settings.width;
    m_EncFrame->height = settings.height;
    m_EncFrame->color_range = m_EncCtx->color_range;
    if (av_frame_get_buffer(m_EncFrame, 0) < 0) {
        recordFailure(m_EncCtx->codec->name, "Could not allocate a video frame buffer.");
        return;
    }

    m_EncSwsCtx = sws_getContext(settings.sourceWidth, settings.sourceHeight, AV_PIX_FMT_BGRA,
        settings.width, settings.height, m_Grayscale ? AV_PIX_FMT_GRAY8 : m_EncCtx->pix_fmt,
        SWS_FAST_BILINEAR, nullptr, nullptr, nullptr);
    if (!m_EncSwsCtx) recordFailure(m_EncCtx->codec->name, "Could not initialize pixel conversion.");
}

VideoCodec::VideoCodec() {
    m_DecFrame = av_frame_alloc();
    if (!OpenDecoder(true)) OpenDecoder(false);
}

bool VideoCodec::OpenDecoder(bool qsv) {
    avcodec_free_context(&m_DecCtx);
    const AVCodec* decoder = qsv ? avcodec_find_decoder_by_name("h264_qsv") : avcodec_find_decoder(AV_CODEC_ID_H264);
    if (!decoder || !m_DecFrame) return false;
    m_DecCtx = avcodec_alloc_context3(decoder);
    if (!m_DecCtx) return false;
    m_DecCtx->flags |= AV_CODEC_FLAG_LOW_DELAY;
    m_DecCtx->pkt_timebase = AVRational{ 1, 1000000 };
    if (qsv) {
        m_DecCtx->get_format = SelectIntelDecodeFormat;
        if (OpenIntelDevice(*m_DecCtx) < 0 ||
            SetCodecOptions(*m_DecCtx, {{"async_depth", "1"}}) < 0) {
            avcodec_free_context(&m_DecCtx);
            return false;
        }
    }
    if (avcodec_open2(m_DecCtx, decoder, nullptr) < 0) {
        avcodec_free_context(&m_DecCtx);
        return false;
    }
    std::cout << "[RECEIVER] Decoder: " << decoder->name << std::endl;
    return true;
}

const char* VideoCodec::EncoderName() const {
    return m_EncCtx ? m_EncCtx->codec->name : "";
}

bool VideoCodec::UsesIntelDecoder() const {
    return m_DecCtx && std::strcmp(m_DecCtx->codec->name, "h264_qsv") == 0;
}

void VideoCodec::ResetDecoder() {
    if (m_DecCtx) avcodec_flush_buffers(m_DecCtx);
}

VideoCodec::~VideoCodec() {
    sws_freeContext(m_EncSwsCtx);
    sws_freeContext(m_DecSwsCtx);
    av_frame_free(&m_EncFrame);
    av_frame_free(&m_DecFrame);
    avcodec_free_context(&m_EncCtx);
    avcodec_free_context(&m_DecCtx);
}

bool VideoCodec::ConvertFrame(const uint8_t* bgraData, int stride) {
    if (!m_EncFrame || !m_EncSwsCtx || av_frame_make_writable(m_EncFrame) < 0) return false;

    const uint8_t* srcData[] = { bgraData, nullptr, nullptr, nullptr };
    const int srcLinesize[] = { stride, 0, 0, 0 };
    if (sws_scale(m_EncSwsCtx, srcData, srcLinesize, 0, m_SourceHeight,
        m_EncFrame->data, m_EncFrame->linesize) != m_EncFrame->height) return false;

    if (m_Grayscale) {
        const int chromaRows = m_EncFrame->height / 2;
        const int chromaPlanes = m_EncFrame->format == AV_PIX_FMT_NV12 ? 1 : 2;
        for (int plane = 1; plane <= chromaPlanes; ++plane) {
            std::memset(m_EncFrame->data[plane], 128,
                static_cast<size_t>(m_EncFrame->linesize[plane]) * chromaRows);
        }
    }
    return true;
}

bool VideoCodec::Encode(AVPacket* outPacket, int64_t captureUs, int64_t& encodedCaptureUs) {
    const int64_t nowUs = av_gettime_relative();
    const bool requestIdr = m_LastIdrUs == AV_NOPTS_VALUE || nowUs - m_LastIdrUs >= 1000000;
    m_EncFrame->pict_type = requestIdr ? AV_PICTURE_TYPE_I : AV_PICTURE_TYPE_NONE;
    m_EncFrame->pts = m_Pts;

    if (avcodec_send_frame(m_EncCtx, m_EncFrame) >= 0) {
        if (requestIdr) m_LastIdrUs = nowUs;
        m_CaptureTimes.emplace_back(m_Pts++, captureUs);
        if (m_CaptureTimes.size() > 120) m_CaptureTimes.pop_front();
    }
    return ReceiveEncodedPacket(outPacket, encodedCaptureUs);
}

bool VideoCodec::ReceiveEncodedPacket(AVPacket* outPacket, int64_t& encodedCaptureUs) {
    if (!HasPendingEncodedFrames() || avcodec_receive_packet(m_EncCtx, outPacket) < 0) return false;
    encodedCaptureUs = 0;
    while (!m_CaptureTimes.empty() && m_CaptureTimes.front().first <= outPacket->pts) {
        const auto [pts, when] = m_CaptureTimes.front();
        if (pts == outPacket->pts) encodedCaptureUs = when;
        m_CaptureTimes.pop_front();
    }

    if (m_EncCtx->pix_fmt == AV_PIX_FMT_NV12 && (outPacket->flags & AV_PKT_FLAG_KEY) &&
        !IsH264StartFrame({outPacket->data, static_cast<size_t>(outPacket->size)})) {
        const int packetSize = outPacket->size;
        const int headersSize = m_EncCtx->extradata_size;
        if (av_grow_packet(outPacket, headersSize) < 0) {
            av_packet_unref(outPacket);
            RequestKeyFrame();
            return false;
        }
        std::memmove(outPacket->data + headersSize, outPacket->data, packetSize);
        std::memcpy(outPacket->data, m_EncCtx->extradata, headersSize);
    }
    m_LastPacketSize = outPacket->size;
    return true;
}

int VideoCodec::DecodePacket(AVPacket* packet) {
    if (!m_DecCtx || !m_DecFrame) return AVERROR(EINVAL);
    const int result = avcodec_send_packet(m_DecCtx, packet);
    if (result < 0) return result;
    return avcodec_receive_frame(m_DecCtx, m_DecFrame);
}

DecodeResult VideoCodec::Decode(AVPacket* inPacket, DecodedFrame& frame, bool keyFrame) {
    int result = DecodePacket(inPacket);
    if (result < 0 && result != AVERROR(EAGAIN) && UsesIntelDecoder()) {
        std::cerr << "[RECEIVER] Intel QSV decode failed. Switching to CPU decoding.\n";
        if (OpenDecoder(false) && keyFrame) result = DecodePacket(inPacket);
    }
    if (result == AVERROR(EAGAIN)) return DecodeResult::Waiting;
    if (result < 0 || (m_DecFrame->flags & AV_FRAME_FLAG_CORRUPT) || m_DecFrame->decode_error_flags) {
        return DecodeResult::Error;
    }

    const int width = m_DecFrame->width;
    const int height = m_DecFrame->height;
    const int bytes = av_image_get_buffer_size(AV_PIX_FMT_BGRA, width, height, 1);
    if (bytes < 0) return DecodeResult::Error;
    const auto decodedFormat = static_cast<AVPixelFormat>(m_DecFrame->format);
    const auto swsFormat = decodedFormat == AV_PIX_FMT_YUVJ420P ? AV_PIX_FMT_YUV420P : decodedFormat;
    m_DecSwsCtx = sws_getCachedContext(m_DecSwsCtx, width, height, swsFormat, width, height,
        AV_PIX_FMT_BGRA, SWS_BILINEAR, nullptr, nullptr, nullptr);
    if (!m_DecSwsCtx) return DecodeResult::Error;

    const int sourceRange = decodedFormat == AV_PIX_FMT_YUVJ420P || m_DecFrame->color_range == AVCOL_RANGE_JPEG;
    int* sourceCoefficients;
    int* destinationCoefficients;
    int currentSourceRange, destinationRange, brightness, contrast, saturation;
    if (sws_getColorspaceDetails(m_DecSwsCtx, &sourceCoefficients, &currentSourceRange,
        &destinationCoefficients, &destinationRange, &brightness, &contrast, &saturation) >= 0 &&
        currentSourceRange != sourceRange) {
        sws_setColorspaceDetails(m_DecSwsCtx, sourceCoefficients, sourceRange,
            destinationCoefficients, destinationRange, brightness, contrast, saturation);
    }

    frame.pixels.resize(static_cast<size_t>(bytes) + AV_INPUT_BUFFER_PADDING_SIZE);
    uint8_t* dstData[] = { frame.pixels.data(), nullptr, nullptr, nullptr };
    const int dstLinesize[] = { width * 4, 0, 0, 0 };
    if (sws_scale(m_DecSwsCtx, m_DecFrame->data, m_DecFrame->linesize, 0, height,
        dstData, dstLinesize) != height) return DecodeResult::Error;

    frame.width = width;
    frame.height = height;
    frame.pts = m_DecFrame->pts != AV_NOPTS_VALUE ? m_DecFrame->pts : m_DecFrame->best_effort_timestamp;
    return DecodeResult::Frame;
}