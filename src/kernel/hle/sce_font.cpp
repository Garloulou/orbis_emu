// =========================================================================
// libSceFont (stubs)
// =========================================================================

#include "kernel/hle/hle_internal.h"

namespace Kernel {

static int SYSV_ABI hle_sceFontMemoryInit(void* mem, void* alloc, void* free_fn, void* realloc_fn, void* calloc_fn, void* user, void** outMem) {
    (void)alloc; (void)free_fn; (void)realloc_fn; (void)calloc_fn; (void)user;
    if (mem) std::memset(mem, 0, 64);
    if (outMem) *outMem = mem ? mem : reinterpret_cast<void*>(0x61000001ULL);
    return 0;
}

static int SYSV_ABI hle_sceFontCreateLibraryWithEdition(void* params, uint64_t a2, uint64_t a3, void** outLib) {
    (void)params; (void)a2; (void)a3;
    if (outLib) *outLib = reinterpret_cast<void*>(0x61000002ULL);
    return 0;
}

static int SYSV_ABI hle_sceFontOpenFontMemory(void* lib, void* addr, size_t size, void* param, void** outFont) {
    (void)lib; (void)addr; (void)size; (void)param;
    if (outFont) *outFont = reinterpret_cast<void*>(0x61000003ULL);
    return 0;
}

static int SYSV_ABI hle_sceFontCreateRendererWithEdition(void* params, uint64_t a2, uint64_t a3, void** outRend) {
    (void)params; (void)a2; (void)a3;
    if (outRend) *outRend = reinterpret_cast<void*>(0x61000004ULL);
    return 0;
}

static int SYSV_ABI hle_sceFontOpenFontInstance(void* font, void* param, void** outInst) {
    (void)font; (void)param;
    if (outInst) *outInst = reinterpret_cast<void*>(0x61000005ULL);
    return 0;
}

static int SYSV_ABI hle_sceFontGetHorizontalLayout(void* font, float* layout) {
    (void)font;
    if (layout) {
        layout[0] = 18.0f; // baseLineY
        layout[1] = 24.0f; // lineHeight
        layout[2] = 0.0f;
    }
    return 0;
}

static int SYSV_ABI hle_sceFontRenderSurfaceInit(void* surf, void* buf, int32_t widthByte, int32_t pixelSize, int32_t w, int32_t h) {
    (void)pixelSize; (void)w;
    if (surf) std::memset(surf, 0, 128);
    if (buf && widthByte > 0 && h > 0 && static_cast<size_t>(widthByte) * h <= 4 * 1024 * 1024) {
        std::memset(buf, 0, static_cast<size_t>(widthByte) * h);
    }
    return 0;
}

static int SYSV_ABI hle_sceFontRenderCharGlyphImage(void* font, uint32_t code, void* surf, void* res, void* metrics) {
    (void)font; (void)code; (void)surf;
    if (res) std::memset(res, 0, 64);
    if (metrics) std::memset(metrics, 0, 64);
    return 0;
}

// -------------------------------------------------------------------------
// Enregistrement des symboles HLE de ce module
// -------------------------------------------------------------------------
// Selections de backend FreeType : le jeu ne fait que passer ces pointeurs a CreateLibrary/Renderer
static const void* SYSV_ABI hle_sceFontSelectLibraryFt(int value) {
    (void)value;
    alignas(16) static uint8_t s_lib_sel[64] = {};
    return s_lib_sel;
}
static const void* SYSV_ABI hle_sceFontSelectRendererFt(int value) {
    (void)value;
    alignas(16) static uint8_t s_rend_sel[64] = {};
    return s_rend_sel;
}
static int SYSV_ABI hle_sceFontGetScalePixel(void* font, float* w, float* h) {
    (void)font;
    if (w) *w = 16.0f;
    if (h) *h = 16.0f;
    return 0;
}

void register_sce_font(SyscallManager& mgr) {
    REG_HLE("sceFontSelectLibraryFt", hle_sceFontSelectLibraryFt);
    REG_HLE("sceFontSelectRendererFt", hle_sceFontSelectRendererFt);
    REG_HLE("sceFontGetScalePixel", hle_sceFontGetScalePixel);
    REG_HLE("sceFontMemoryInit", hle_sceFontMemoryInit);
    REG_HLE("sceFontMemoryTerm", hle_sceCommonStubZero);
    REG_HLE("sceFontCreateLibraryWithEdition", hle_sceFontCreateLibraryWithEdition);
    REG_HLE("sceFontCreateLibrary", hle_sceFontCreateLibraryWithEdition);
    REG_HLE("sceFontDestroyLibrary", hle_sceCommonStubZero);
    REG_HLE("sceFontSupportSystemFonts", hle_sceCommonStubZero);
    REG_HLE("sceFontSupportExternalFonts", hle_sceCommonStubZero);
    REG_HLE("sceFontAttachDeviceCacheBuffer", hle_sceCommonStubZero);
    REG_HLE("sceFontOpenFontMemory", hle_sceFontOpenFontMemory);
    REG_HLE("sceFontCreateRendererWithEdition", hle_sceFontCreateRendererWithEdition);
    REG_HLE("sceFontOpenFontInstance", hle_sceFontOpenFontInstance);
    REG_HLE("sceFontCloseFont", hle_sceCommonStubZero);
    REG_HLE("sceFontBindRenderer", hle_sceCommonStubZero);
    REG_HLE("sceFontUnbindRenderer", hle_sceCommonStubZero);
    REG_HLE("sceFontSetResolutionDpi", hle_sceCommonStubZero);
    REG_HLE("sceFontSetScalePixel", hle_sceCommonStubZero);
    REG_HLE("sceFontSetScalePoint", hle_sceCommonStubZero);
    REG_HLE("sceFontSetEffectWeight", hle_sceCommonStubZero);
    REG_HLE("sceFontSetEffectSlant", hle_sceCommonStubZero);
    REG_HLE("sceFontGetHorizontalLayout", hle_sceFontGetHorizontalLayout);
    REG_HLE("sceFontSetupRenderScalePixel", hle_sceCommonStubZero);
    REG_HLE("sceFontSetupRenderEffectWeight", hle_sceCommonStubZero);
    REG_HLE("sceFontSetupRenderEffectSlant", hle_sceCommonStubZero);
    REG_HLE("sceFontRenderSurfaceInit", hle_sceFontRenderSurfaceInit);
    REG_HLE("sceFontRenderSurfaceSetScissor", hle_sceCommonStubZero);
    REG_HLE("sceFontRenderCharGlyphImage", hle_sceFontRenderCharGlyphImage);
}

} // namespace Kernel
