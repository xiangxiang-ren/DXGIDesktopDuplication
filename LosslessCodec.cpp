#include "LosslessCodec.h"
#include <cstring>
#pragma comment(lib, "Cabinet.lib")

namespace {

constexpr uint32_t LosslessMagic = 0x31525844; // DXR1
constexpr uint32_t SnapshotFlag = 1;
constexpr uint32_t CompressedFlag = 2;
constexpr uint32_t GrayscaleFlag = 4;
constexpr size_t MaxCanvasBytes = 15 * 1024 * 1024;
constexpr size_t MaxAreas = 4096;

struct Header {
    uint32_t magic, width, height, flags, areaCount, rawSize;
};

size_t AreaBytes(const RECT& area) {
    return static_cast<size_t>(area.right - area.left) * (area.bottom - area.top) * 4;
}

bool ValidArea(const RECT& area, int width, int height) {
    return area.left >= 0 && area.top >= 0 && area.right <= width && area.bottom <= height &&
        area.right > area.left && area.bottom > area.top;
}

bool IsFullArea(const RECT& area, int width, int height) {
    return area.left == 0 && area.top == 0 && area.right == width && area.bottom == height;
}

size_t ValidateLayout(int width, int height, bool snapshot, std::span<const RECT> areas) {
    if (!CanUseLosslessCanvas(width, height) || areas.empty() || areas.size() > MaxAreas ||
        (snapshot && (areas.size() != 1 || !IsFullArea(areas.front(), width, height)))) return 0;
    size_t size = 0;
    for (const RECT& area : areas) {
        if (!ValidArea(area, width, height)) return 0;
        size += AreaBytes(area);
        if (size > MaxCanvasBytes) return 0;
    }
    return size;
}

} // namespace

bool IsLosslessUpdate(std::span<const uint8_t> packet) {
    uint32_t magic = 0;
    if (packet.size() >= sizeof(magic)) std::memcpy(&magic, packet.data(), sizeof(magic));
    return magic == LosslessMagic;
}

bool CanUseLosslessCanvas(int width, int height) {
    return width > 0 && width <= 8192 && height > 0 && height <= 8192 &&
        static_cast<size_t>(width) * height * 4 <= MaxCanvasBytes;
}

LosslessCodec::~LosslessCodec() {
    if (m_Compressor) CloseCompressor(m_Compressor);
    if (m_Decompressor) CloseDecompressor(m_Decompressor);
}

bool LosslessCodec::Encode(int width, int height, bool snapshot, std::span<const RECT> sourceAreas,
    const uint8_t* pixels, size_t stride, std::vector<uint8_t>& packet,
    int sourceWidth, int sourceHeight, bool grayscale) {
    packet.clear();
    if (!pixels || !CanUseLosslessCanvas(width, height) || sourceWidth <= 0 || sourceHeight <= 0 ||
        stride < static_cast<size_t>(sourceWidth) * 4) return false;
    const auto scaledEdge = [](LONG edge, int destination, int source) {
        return static_cast<LONG>((static_cast<int64_t>(edge) * destination + source - 1) / source);
    };
    m_OutputAreas.clear();
    for (const auto& source : sourceAreas) {
        if (!ValidArea(source, sourceWidth, sourceHeight)) return false;
        RECT area{scaledEdge(source.left, width, sourceWidth), scaledEdge(source.top, height, sourceHeight),
            scaledEdge(source.right, width, sourceWidth), scaledEdge(source.bottom, height, sourceHeight)};
        if (!IsRectEmpty(&area)) m_OutputAreas.push_back(area);
    }
    if (m_OutputAreas.empty()) return !snapshot;

    const std::span<const RECT> areas = m_OutputAreas;
    const size_t bgraSize = ValidateLayout(width, height, snapshot, areas);
    if (!bgraSize) return false;
    const size_t size = grayscale ? bgraSize / 4 : bgraSize;
    m_RawPixels.resize(size);
    auto* dest = m_RawPixels.data();
    const bool native = width == sourceWidth && height == sourceHeight;
    if (!native) {
        m_ColumnOffsets.resize(width);
        for (int x = 0; x < width; ++x) {
            m_ColumnOffsets[x] = (static_cast<size_t>(x) * sourceWidth / width) * 4;
        }
    }
    for (const RECT& area : areas) {
        const size_t rowBytes = static_cast<size_t>(area.right - area.left) * 4;
        for (LONG y = area.top; y < area.bottom; ++y) {
            const size_t sourceY = native ? y : static_cast<size_t>(y) * sourceHeight / height;
            const auto* row = pixels + sourceY * stride;
            if (native && !grayscale) {
                std::memcpy(dest, row + area.left * 4, rowBytes);
                dest += rowBytes;
                continue;
            }
            for (LONG x = area.left; x < area.right; ++x) {
                const auto* pixel = row + (native ? static_cast<size_t>(x) * 4 : m_ColumnOffsets[x]);
                if (grayscale) {
                    *dest++ = static_cast<uint8_t>((29 * pixel[0] + 150 * pixel[1] + 77 * pixel[2] + 128) >> 8);
                }
                else {
                    std::memcpy(dest, pixel, 4);
                    dest += 4;
                }
            }
        }
    }

    const uint32_t flags = (snapshot ? SnapshotFlag : 0) | (grayscale ? GrayscaleFlag : 0);
    Header header{LosslessMagic, static_cast<uint32_t>(width), static_cast<uint32_t>(height),
        flags, static_cast<uint32_t>(areas.size()), static_cast<uint32_t>(size)};
    const size_t metadata = sizeof(header) + areas.size_bytes();
    packet.resize(metadata + size);
    SIZE_T encodedSize = 0;
    if (!m_Compressor) CreateCompressor(COMPRESS_ALGORITHM_XPRESS, nullptr, &m_Compressor);
    if (m_Compressor && Compress(m_Compressor, m_RawPixels.data(), size, packet.data() + metadata,
        size, &encodedSize) && encodedSize < size) {
        header.flags |= CompressedFlag;
        packet.resize(metadata + encodedSize);
    }
    else {
        std::memcpy(packet.data() + metadata, m_RawPixels.data(), size);
    }
    std::memcpy(packet.data(), &header, sizeof(header));
    std::memcpy(packet.data() + sizeof(header), areas.data(), areas.size_bytes());
    return true;
}

bool LosslessCodec::Decode(std::span<const uint8_t> packet, LosslessUpdate& update) {
    if (packet.size() < sizeof(Header)) return false;
    Header header{};
    std::memcpy(&header, packet.data(), sizeof(header));
    if (header.magic != LosslessMagic || header.width > 8192 || header.height > 8192 ||
        header.flags & ~(SnapshotFlag | CompressedFlag | GrayscaleFlag) || !header.areaCount || header.areaCount > MaxAreas) {
        return false;
    }
    const size_t rectBytes = static_cast<size_t>(header.areaCount) * sizeof(RECT);
    const size_t metadata = sizeof(header) + rectBytes;
    if (packet.size() <= metadata) return false;
    update.areas.resize(header.areaCount);
    std::memcpy(update.areas.data(), packet.data() + sizeof(header), rectBytes);
    const bool snapshot = (header.flags & SnapshotFlag) != 0;
    const bool grayscale = (header.flags & GrayscaleFlag) != 0;
    const size_t bgraSize = ValidateLayout(header.width, header.height, snapshot, update.areas);
    const size_t size = grayscale ? bgraSize / 4 : bgraSize;
    if (!size || size != header.rawSize) return false;
    update.pixels.resize(bgraSize);
    if (grayscale) m_RawPixels.resize(size);
    auto* raw = grayscale ? m_RawPixels.data() : update.pixels.data();
    const auto payload = packet.subspan(metadata);
    if (header.flags & CompressedFlag) {
        SIZE_T written = 0;
        if (!m_Decompressor) CreateDecompressor(COMPRESS_ALGORITHM_XPRESS, nullptr, &m_Decompressor);
        if (!m_Decompressor || !Decompress(m_Decompressor, payload.data(), payload.size(),
            raw, size, &written) || written != size) return false;
    }
    else {
        if (payload.size() != size) return false;
        std::memcpy(raw, payload.data(), size);
    }
    if (grayscale) {
        for (size_t i = 0; i < size; ++i) {
            const uint32_t pixel = 0xff000000u | (static_cast<uint32_t>(raw[i]) * 0x010101u);
            std::memcpy(update.pixels.data() + i * 4, &pixel, 4);
        }
    }
    update.grayscale = grayscale;
    update.width = header.width;
    update.height = header.height;
    update.snapshot = snapshot;
    return true;
}
