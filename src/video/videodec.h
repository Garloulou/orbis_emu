#pragma once

#include <cstdint>
#include <cstddef>

namespace Kernel {

struct SceVideodecQueryResourceInfo {
    uint64_t thisSize;
    uint32_t codecType;
    uint32_t profile;
    uint32_t level;
    uint32_t maxFrameWidth;
    uint32_t maxFrameHeight;
    uint32_t maxDpbFrameCount;
    uint32_t decodeMode;
    uint32_t reserved;
};

struct SceVideodecResourceInfo {
    uint64_t thisSize;
    uint64_t cpuMemorySize;
    uint64_t cpuMemoryAlignment;
    uint64_t gpuMemorySize;
    uint64_t gpuMemoryAlignment;
    uint64_t frameBufferSize;
    uint64_t frameBufferAlignment;
};

struct SceVideodecConfigInfo {
    uint64_t thisSize;
    uint32_t codecType;
    uint32_t profile;
    uint32_t level;
    uint32_t maxFrameWidth;
    uint32_t maxFrameHeight;
    uint32_t maxDpbFrameCount;
    uint32_t decodeMode;
    uint32_t extraFlags;
};

struct SceVideodecInputData {
    uint64_t    thisSize;
    const void* auData;
    uint64_t    auSize;
    uint64_t    ptsData;
    uint64_t    dtsData;
    uint64_t    userData;
};

struct SceVideodecFrameBuffer {
    uint64_t thisSize;
    void*    frameBuffer;
    uint64_t frameBufferSize;
};

struct SceVideodecPictureInfo {
    uint64_t thisSize;
    uint32_t isValid;
    uint32_t codecType;
    uint32_t frameWidth;
    uint32_t frameHeight;
    uint32_t framePitch;
    uint32_t colorFormat;
    uint32_t cropLeft;
    uint32_t cropRight;
    uint32_t cropTop;
    uint32_t cropBottom;
    uint64_t ptsData;
    uint64_t dtsData;
    uint64_t userData;
    uint32_t reserved[8];
};

class VideodecInstance {
public:
    static VideodecInstance* create(const SceVideodecConfigInfo* cfg);
    ~VideodecInstance();

    int32_t decode(const SceVideodecInputData* input,
                   SceVideodecFrameBuffer* frame_buf,
                   SceVideodecPictureInfo* pic_info);
    int32_t flush();
    int32_t reset();

private:
    VideodecInstance() = default;
    struct Impl;
    Impl* m_impl = nullptr;
};

// Surface NV12 (largeur, hauteur de surface, pitch en octets) du decodeur actif.
// Retourne false s'il n'y a aucun decodeur. Utilise par le renderer pour retrouver
// le plan UV d'une frame video : il suit le plan Y a pitch * hauteur octets.
bool videodec_active_surface(uint32_t& width, uint32_t& height, uint32_t& pitch);

} // namespace Kernel