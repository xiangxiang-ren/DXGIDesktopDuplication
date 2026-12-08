#pragma once
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <compressapi.h>
#include <cstdint>
#include <span>
#include <vector>

struct LosslessUpdate {
    int width = 0;
    int height = 0;
    bool snapshot = false;
    bool grayscale = false;
    std::vector<RECT> areas;
    std::vector<uint8_t> pixels;
};

bool IsLosslessUpdate(std::span<const uint8_t> packet);
bool CanUseLosslessCanvas(int width, int height);

class LosslessCodec {
public:
    LosslessCodec() = default;
    ~LosslessCodec();
    LosslessCodec(const LosslessCodec&) = delete;
    LosslessCodec& operator=(const LosslessCodec&) = delete;

    bool Encode(int width, int height, bool snapshot, std::span<const RECT> sourceAreas,
        const uint8_t* pixels, size_t stride, std::vector<uint8_t>& packet,
        int sourceWidth, int sourceHeight, bool grayscale);
    bool Decode(std::span<const uint8_t> packet, LosslessUpdate& update);

private:
    COMPRESSOR_HANDLE m_Compressor = nullptr;
    DECOMPRESSOR_HANDLE m_Decompressor = nullptr;
    std::vector<uint8_t> m_RawPixels;
    std::vector<RECT> m_OutputAreas;
    std::vector<size_t> m_ColumnOffsets;
};
