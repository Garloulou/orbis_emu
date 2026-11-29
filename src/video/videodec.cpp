#include "video/videodec.h"
#include "gpu/gcn/gcn_vm.h"
#include "gpu/render_backend.h"
#include <cstring>
#include <algorithm>
#include <atomic>
#include <iostream>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mftransform.h>
#include <mferror.h>
#include <wmcodecdsp.h>

namespace Kernel {

static const GUID kCLSID_H264DecoderMFT = {
    0x62ce7e72, 0x4c71, 0x4d20, {0xb1, 0x5d, 0x45, 0x28, 0x31, 0xa8, 0x7d, 0x9d}
};

// --- helpers begin ---
// Moyennes (echantillonnees) de Y, U et V d'une frame NV12.
// Sert uniquement au diagnostic : U et V doivent etre proches de 128 en moyenne
// sur une video normale. Si ce n'est pas le cas, le decodage lui-meme est faux.
struct Nv12Stats { uint32_t y, u, v; };

static Nv12Stats nv12_stats(const uint8_t* base, uint32_t pitch, uint32_t rows,
                            uint32_t w, uint32_t h) {
    w = std::min(w, pitch);
    h = std::min(h, rows);
    uint64_t sy = 0, su = 0, sv = 0, ny = 0, nc = 0;
    for (uint32_t y = 0; y < h; y += 8) {
        for (uint32_t x = 0; x < w; x += 8) {
            sy += base[size_t(y) * pitch + x];
            ++ny;
        }
    }
    const uint8_t* uv = base + size_t(pitch) * rows; // le plan UV suit le plan Y
    for (uint32_t y = 0; y < h / 2; y += 4) {
        for (uint32_t x = 0; x + 1 < w; x += 8) {    // x pair : (U,V) entrelaces
            su += uv[size_t(y) * pitch + x];
            sv += uv[size_t(y) * pitch + x + 1];
            ++nc;
        }
    }
    return { ny ? uint32_t(sy / ny) : 0u, nc ? uint32_t(su / nc) : 0u, nc ? uint32_t(sv / nc) : 0u };
}

// Hauteur reelle de la surface NV12 deduite de la taille du buffer.
// Le decodeur H.264 de Windows aligne la hauteur sur 16 lignes (1080 -> 1088) :
// le plan UV commence alors a pitch * 1088 et non pitch * 1080.
static uint32_t nv12_surface_rows(uint32_t frame_rows, uint32_t pitch, uint64_t buf_len) {
    if (pitch == 0) return 0;
    const uint32_t derived = static_cast<uint32_t>((buf_len * 2 / 3) / pitch) & ~1u;
    uint32_t rows = frame_rows;
    if (derived > rows && derived - rows < 32) rows = derived;
    if (uint64_t(pitch) * rows * 3 / 2 > buf_len) rows = derived; // ne jamais lire hors du buffer
    return rows;
}
// --- helpers end ---

// Surface NV12 du decodeur actif, lue par le renderer (gnm.cpp) pour reconstruire le plan UV.
static std::atomic<int>      g_active_decoders{0};
static std::atomic<uint32_t> g_surf_width{0};
static std::atomic<uint32_t> g_surf_height{0};
static std::atomic<uint32_t> g_surf_pitch{0};

bool videodec_active_surface(uint32_t& width, uint32_t& height, uint32_t& pitch) {
    if (g_active_decoders.load() <= 0) return false;
    width  = g_surf_width.load();
    height = g_surf_height.load();
    pitch  = g_surf_pitch.load();
    return width != 0 && height != 0 && pitch != 0;
}

static bool read_area(IMFMediaType* t, const GUID& key, MFVideoArea& out) {
    UINT32 sz = 0;
    return SUCCEEDED(t->GetBlob(key, reinterpret_cast<UINT8*>(&out), sizeof(out), &sz)) &&
           sz == sizeof(out);
}

struct VideodecInstance::Impl {
    IMFTransform* mft = nullptr;
    uint32_t width = 1280;   // largeur de la surface (MF_MT_FRAME_SIZE)
    uint32_t height = 720;   // hauteur de la surface (MF_MT_FRAME_SIZE)
    uint32_t stride = 1280;
    uint32_t crop_left = 0, crop_right = 0, crop_top = 0, crop_bottom = 0;
    bool     mf_started = false;
    bool     streaming = false;
    bool     counted = false; // compte dans g_active_decoders

    bool configure_output_nv12() {
        if (!mft) return false;
        for (DWORD idx = 0; ; ++idx) {
            IMFMediaType* out_type = nullptr;
            HRESULT hr = mft->GetOutputAvailableType(0, idx, &out_type);
            if (FAILED(hr) || !out_type) break;

            GUID subtype{};
            if (SUCCEEDED(out_type->GetGUID(MF_MT_SUBTYPE, &subtype)) && subtype == MFVideoFormat_NV12) {
                hr = mft->SetOutputType(0, out_type, 0);
                if (SUCCEEDED(hr)) {
                    UINT32 w = 0, h = 0;
                    if (SUCCEEDED(MFGetAttributeSize(out_type, MF_MT_FRAME_SIZE, &w, &h)) && w > 0 && h > 0) {
                        width = w;
                        height = h;
                    }

                    // Le stride peut etre negatif (image bottom-up) : on garde la valeur absolue.
                    UINT32 raw_stride = 0;
                    if (SUCCEEDED(out_type->GetUINT32(MF_MT_DEFAULT_STRIDE, &raw_stride)) && raw_stride != 0) {
                        const INT32 s = static_cast<INT32>(raw_stride);
                        stride = static_cast<uint32_t>(s < 0 ? -s : s);
                    } else {
                        stride = width;
                    }
                    if (stride < width) stride = width;

                    // Zone visible (le decodeur code 1080p en 1920x1088 + aperture 1920x1080).
                    crop_left = crop_right = crop_top = crop_bottom = 0;
                    MFVideoArea area{};
                    if (read_area(out_type, MF_MT_MINIMUM_DISPLAY_APERTURE, area) ||
                        read_area(out_type, MF_MT_PAN_SCAN_APERTURE, area)) {
                        if (area.Area.cx > 0 && area.Area.cy > 0) {
                            const uint32_t ox = area.OffsetX.value > 0 ? uint32_t(area.OffsetX.value) : 0u;
                            const uint32_t oy = area.OffsetY.value > 0 ? uint32_t(area.OffsetY.value) : 0u;
                            const uint32_t aw = uint32_t(area.Area.cx);
                            const uint32_t ah = uint32_t(area.Area.cy);
                            if (ox + aw <= width && oy + ah <= height) {
                                crop_left = ox;
                                crop_top = oy;
                                crop_right = width - ox - aw;
                                crop_bottom = height - oy - ah;
                            }
                        }
                    }

                    std::cout << "[Videodec] Sortie NV12: surface " << width << "x" << height
                              << ", stride=" << stride
                              << ", crop(l,t,r,b)=" << crop_left << "," << crop_top << ","
                              << crop_right << "," << crop_bottom << "\n";
                    g_surf_width  = width;
                    g_surf_height = height;
                    g_surf_pitch  = stride;
                    out_type->Release();
                    return true;
                }
            }
            out_type->Release();
        }
        return false;
    }
};

VideodecInstance* VideodecInstance::create(const SceVideodecConfigInfo* cfg) {
    auto* inst = new VideodecInstance();
    inst->m_impl = new Impl();

    if (cfg && cfg->maxFrameWidth >= 64 && cfg->maxFrameWidth <= 4096 &&
        cfg->maxFrameHeight >= 64 && cfg->maxFrameHeight <= 4096) {
        inst->m_impl->width  = cfg->maxFrameWidth;
        inst->m_impl->height = cfg->maxFrameHeight;
        inst->m_impl->stride = cfg->maxFrameWidth;
    } else {
        inst->m_impl->width  = 1280;
        inst->m_impl->height = 720;
        inst->m_impl->stride = 1280;
    }

    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    if (SUCCEEDED(MFStartup(MF_VERSION, MFSTARTUP_LITE))) {
        inst->m_impl->mf_started = true;
    }

    HRESULT hr = CoCreateInstance(kCLSID_H264DecoderMFT, nullptr, CLSCTX_INPROC_SERVER,
                                  IID_IMFTransform, reinterpret_cast<void**>(&inst->m_impl->mft));
    if (FAILED(hr) || !inst->m_impl->mft) {
        std::cerr << "[Videodec] Echec creation CMSH264DecoderMFT (hr=0x" << std::hex << hr << std::dec << ")\n";
        return inst;
    }

    IMFMediaType* in_type = nullptr;
    if (SUCCEEDED(MFCreateMediaType(&in_type)) && in_type) {
        in_type->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
        in_type->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_H264);
        MFSetAttributeSize(in_type, MF_MT_FRAME_SIZE, inst->m_impl->width, inst->m_impl->height);
        in_type->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
        inst->m_impl->mft->SetInputType(0, in_type, 0);
        in_type->Release();
    }

    inst->m_impl->configure_output_nv12();
    inst->m_impl->mft->ProcessMessage(MFT_MESSAGE_NOTIFY_BEGIN_STREAMING, 0);
    inst->m_impl->mft->ProcessMessage(MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0);
    inst->m_impl->streaming = true;
    inst->m_impl->counted = true;
    ++g_active_decoders;

    std::cout << "[Videodec] Decodeur H.264 Media Foundation pret ("
              << inst->m_impl->width << "x" << inst->m_impl->height << ")\n";
    return inst;
}

VideodecInstance::~VideodecInstance() {
    if (m_impl) {
        if (m_impl->counted) {
            --g_active_decoders;
            m_impl->counted = false;
        }
        if (m_impl->mft) {
            if (m_impl->streaming) {
                m_impl->mft->ProcessMessage(MFT_MESSAGE_NOTIFY_END_OF_STREAM, 0);
                m_impl->mft->ProcessMessage(MFT_MESSAGE_NOTIFY_END_STREAMING, 0);
            }
            m_impl->mft->Release();
            m_impl->mft = nullptr;
        }
        if (m_impl->mf_started) {
            MFShutdown();
        }
        delete m_impl;
        m_impl = nullptr;
    }
}

int32_t VideodecInstance::decode(const SceVideodecInputData* input,
                                 SceVideodecFrameBuffer* frame_buf,
                                 SceVideodecPictureInfo* pic_info) {
    size_t pic_sz = sizeof(SceVideodecPictureInfo);
    if (pic_info) {
        uint64_t saved_sz = pic_info->thisSize;
        if (saved_sz >= 8 && saved_sz < sizeof(SceVideodecPictureInfo)) {
            pic_sz = static_cast<size_t>(saved_sz);
        }
        std::memset(pic_info, 0, pic_sz);
        pic_info->thisSize = saved_sz ? saved_sz : sizeof(SceVideodecPictureInfo);
    }

    if (!m_impl || !m_impl->mft) return 0;

    static int s_call_log = 0;
    if (s_call_log < 3) {
        ++s_call_log;
        std::cout << "[Videodec] decode() call #" << s_call_log
                  << " auSize=" << (input ? input->auSize : 0)
                  << " fb=" << (frame_buf ? frame_buf->frameBuffer : nullptr)
                  << " fbSz=" << (frame_buf ? frame_buf->frameBufferSize : 0) << "\n";
    }

    if (input && input->auData && input->auSize > 0) {
        IMFSample* sample = nullptr;
        IMFMediaBuffer* buf = nullptr;
        if (SUCCEEDED(MFCreateSample(&sample)) && sample) {
            if (SUCCEEDED(MFCreateMemoryBuffer(static_cast<DWORD>(input->auSize), &buf)) && buf) {
                BYTE* dst = nullptr;
                if (SUCCEEDED(buf->Lock(&dst, nullptr, nullptr)) && dst) {
                    std::memcpy(dst, input->auData, input->auSize);
                    buf->Unlock();
                    buf->SetCurrentLength(static_cast<DWORD>(input->auSize));
                    sample->AddBuffer(buf);
                    sample->SetSampleTime(static_cast<LONGLONG>(input->ptsData));
                    m_impl->mft->ProcessInput(0, sample, 0);
                }
                buf->Release();
            }
            sample->Release();
        }
    }

    auto try_get_output = [&]() -> HRESULT {
        MFT_OUTPUT_STREAM_INFO osi{};
        m_impl->mft->GetOutputStreamInfo(0, &osi);

        IMFSample* out_sample = nullptr;
        IMFMediaBuffer* out_buf = nullptr;
        bool mft_provides = (osi.dwFlags & (MFT_OUTPUT_STREAM_PROVIDES_SAMPLES | MFT_OUTPUT_STREAM_CAN_PROVIDE_SAMPLES)) != 0;

        MFT_OUTPUT_DATA_BUFFER odb{};
        odb.dwStreamID = 0;

        if (!mft_provides) {
            DWORD alloc_sz = std::max<DWORD>(osi.cbSize, m_impl->stride * m_impl->height * 2U);
            if (SUCCEEDED(MFCreateSample(&out_sample)) && out_sample) {
                if (SUCCEEDED(MFCreateMemoryBuffer(alloc_sz, &out_buf)) && out_buf) {
                    out_sample->AddBuffer(out_buf);
                    odb.pSample = out_sample;
                }
            }
        }

        DWORD status = 0;
        HRESULT hr = m_impl->mft->ProcessOutput(0, 1, &odb, &status);

        if (hr == MF_E_TRANSFORM_STREAM_CHANGE) {
            if (odb.pSample && odb.pSample != out_sample) odb.pSample->Release();
            if (out_buf) out_buf->Release();
            if (out_sample) out_sample->Release();
            if (odb.pEvents) odb.pEvents->Release();
            m_impl->configure_output_nv12();
            return MF_E_TRANSFORM_STREAM_CHANGE;
        }

        if (SUCCEEDED(hr) && odb.pSample) {
            IMFMediaBuffer* res_buf = nullptr;
            if (SUCCEEDED(odb.pSample->ConvertToContiguousBuffer(&res_buf)) && res_buf) {
                DWORD cur_len = 0;
                res_buf->GetCurrentLength(&cur_len);

                // On demande d'abord le vrai pitch du buffer via IMF2DBuffer ;
                // a defaut, on retombe sur le stride du type de sortie.
                const BYTE* src = nullptr;
                uint32_t src_pitch = m_impl->stride;
                IMF2DBuffer* buf2d = nullptr;
                bool locked_2d = false;
                bool locked_1d = false;

                if (SUCCEEDED(res_buf->QueryInterface(IID_PPV_ARGS(&buf2d))) && buf2d) {
                    BYTE* scan0 = nullptr;
                    LONG pitch = 0;
                    if (SUCCEEDED(buf2d->Lock2D(&scan0, &pitch))) {
                        if (scan0 && pitch > 0) {
                            src = scan0;
                            src_pitch = static_cast<uint32_t>(pitch);
                            locked_2d = true;
                        } else {
                            buf2d->Unlock2D(); // pitch negatif (bottom-up) : on passe par Lock()
                        }
                    }
                }
                if (!src) {
                    BYTE* p = nullptr;
                    DWORD len = 0;
                    if (SUCCEEDED(res_buf->Lock(&p, nullptr, &len)) && p) {
                        src = p;
                        cur_len = len;
                        locked_1d = true;
                    }
                }

                if (src && cur_len > 0 && src_pitch > 0) {
                    // Layout reel de la surface : pitch + nombre de lignes du plan Y
                    // (le plan UV commence a pitch * src_rows).
                    const uint32_t src_rows = nv12_surface_rows(m_impl->height, src_pitch, cur_len);

                    if (src_rows >= 2) {
                        g_surf_width  = m_impl->width;
                        g_surf_height = src_rows;
                        g_surf_pitch  = src_pitch;
                        const uint64_t full_size = uint64_t(src_pitch) * src_rows * 3 / 2;
                        size_t written = 0;
                        bool truncated = false;

                        if (frame_buf && frame_buf->frameBuffer && frame_buf->frameBufferSize > 0) {
                            written = static_cast<size_t>(
                                std::min<uint64_t>(full_size, frame_buf->frameBufferSize));
                            truncated = full_size > frame_buf->frameBufferSize;
                            std::memcpy(frame_buf->frameBuffer, src, written);
                            uint64_t fb_addr = reinterpret_cast<uint64_t>(frame_buf->frameBuffer);
                            GcnVm::invalidate_texture_range(fb_addr, written);
                            active_render_backend().invalidate_texture_range(fb_addr, written);
                        }

                        const uint32_t vis_w = (m_impl->width > m_impl->crop_left + m_impl->crop_right)
                            ? m_impl->width - m_impl->crop_left - m_impl->crop_right : m_impl->width;
                        const uint32_t vis_h = (m_impl->height > m_impl->crop_top + m_impl->crop_bottom)
                            ? m_impl->height - m_impl->crop_top - m_impl->crop_bottom : m_impl->height;

                        // Diagnostic (1re frame) : si U et V sont ~128, le decodage est correct
                        // et le probleme de couleur vient de la conversion YUV->RGB en aval.
                        static bool s_first_frame_logged = false;
                        if (!s_first_frame_logged) {
                            s_first_frame_logged = true;
                            const Nv12Stats st = nv12_stats(src, src_pitch, src_rows, vis_w, vis_h);
                            std::cout << "[Videodec] Premiere frame NV12 decodee (surface "
                                      << m_impl->width << "x" << m_impl->height
                                      << ", visible " << vis_w << "x" << vis_h
                                      << ", pitch=" << src_pitch << ", rows=" << src_rows
                                      << ", bytes=" << cur_len
                                      << ", ecrits=" << written << "/" << full_size
                                      << ", moyenne Y/U/V=" << st.y << "/" << st.u << "/" << st.v
                                      << ")\n";
                        }

                        static bool s_trunc_logged = false;
                        if (truncated && !s_trunc_logged) {
                            s_trunc_logged = true;
                            std::cerr << "[Videodec] ATTENTION: frameBuffer trop petit (" << frame_buf->frameBufferSize
                                      << " octets fournis, " << full_size
                                      << " necessaires) : le plan chroma UV est tronque. "
                                         "Verifier frameBufferSize dans la fonction de query/resource info.\n";
                        }

                        if (pic_info && pic_sz >= offsetof(SceVideodecPictureInfo, codec)) {
                            pic_info->isValid     = 1;
                            pic_info->codecType   = 0;
                            pic_info->frameWidth  = m_impl->width;
                            pic_info->framePitch  = src_pitch;
                            pic_info->frameHeight = src_rows;   // hauteur de surface : le UV demarre a pitch * frameHeight
                            pic_info->isErrorPic  = 0;
                            if (input) {
                                pic_info->ptsData      = input->ptsData;
                                pic_info->attachedData = input->userData;
                            }
                            if (pic_sz >= sizeof(SceVideodecPictureInfo)) {
                                pic_info->codec.avc.frameCropLeftOffset   = m_impl->crop_left;
                                pic_info->codec.avc.frameCropRightOffset  = m_impl->crop_right;
                                pic_info->codec.avc.frameCropTopOffset    = m_impl->crop_top;
                                pic_info->codec.avc.frameCropBottomOffset = m_impl->crop_bottom +
                                    (src_rows > m_impl->height ? src_rows - m_impl->height : 0u);
                            }
                        }
                    }
                }

                if (locked_2d) buf2d->Unlock2D();
                if (locked_1d) res_buf->Unlock();
                if (buf2d) buf2d->Release();
                res_buf->Release();
            }
        }

        if (odb.pSample && odb.pSample != out_sample) odb.pSample->Release();
        if (out_buf) out_buf->Release();
        if (out_sample) out_sample->Release();
        if (odb.pEvents) odb.pEvents->Release();
        return hr;
    };

    HRESULT hr = try_get_output();
    if (hr == MF_E_TRANSFORM_STREAM_CHANGE) {
        try_get_output();
    }

    return 0;
}

int32_t VideodecInstance::flush() {
    if (m_impl && m_impl->mft) {
        m_impl->mft->ProcessMessage(MFT_MESSAGE_COMMAND_DRAIN, 0);
    }
    return 0;
}

int32_t VideodecInstance::reset() {
    if (m_impl && m_impl->mft) {
        m_impl->mft->ProcessMessage(MFT_MESSAGE_COMMAND_FLUSH, 0);
    }
    return 0;
}

} // namespace Kernel

#else

namespace Kernel {

static const GUID kCLSID_H264DecoderMFT = {
    0x62ce7e72, 0x4c71, 0x4d20, {0xb1, 0x5d, 0x45, 0x28, 0x31, 0xa8, 0x7d, 0x9d}
};
struct VideodecInstance::Impl {};
VideodecInstance* VideodecInstance::create(const SceVideodecConfigInfo*) { return new VideodecInstance(); }
VideodecInstance::~VideodecInstance() {}
int32_t VideodecInstance::decode(const SceVideodecInputData*, SceVideodecFrameBuffer*, SceVideodecPictureInfo* pic_info) {
    if (pic_info) pic_info->isValid = 0;
    return 0;
}
int32_t VideodecInstance::flush() { return 0; }
int32_t VideodecInstance::reset() { return 0; }
bool videodec_active_surface(uint32_t&, uint32_t&, uint32_t&) { return false; }
} // namespace Kernel

#endif