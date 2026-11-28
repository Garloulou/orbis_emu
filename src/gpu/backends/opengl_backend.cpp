#include "gpu/backends/opengl_backend.h"
#include "gpu/backends/d3d11_backend.h"
#include "gpu/backends/d3d12_backend.h"
#include "gpu/gcn/gcn_vm.h"
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <new>
#include <unordered_map>
#include <vector>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <GL/gl.h>

// Types et constantes OpenGL 3.3+ / WGL sans dépendance externe (GLAD/GLEW)
#ifndef GL_ARRAY_BUFFER
#define GL_ARRAY_BUFFER                   0x8892
#define GL_DYNAMIC_DRAW                   0x88E8
#define GL_FRAGMENT_SHADER                0x8B30
#define GL_VERTEX_SHADER                  0x8B31
#define GL_COMPILE_STATUS                 0x8B81
#define GL_LINK_STATUS                    0x8B82
#define GL_TEXTURE0                       0x84C0
#define GL_TEXTURE1                       0x84C1
#define GL_CLAMP_TO_EDGE                  0x812F
#define GL_RG                             0x8227
#define GL_R8                             0x8229
#define GL_RG8                            0x822B
#define GL_FRAMEBUFFER                    0x8D40
#define GL_RENDERBUFFER                   0x8D41
#define GL_COLOR_ATTACHMENT0              0x8CE0
#define GL_DEPTH_ATTACHMENT               0x8D00
#define GL_DEPTH24_STENCIL8               0x88F0
#define GL_FUNC_ADD                       0x8006
#define GL_MIN                            0x8007
#define GL_MAX                            0x8008
#define GL_FUNC_SUBTRACT                  0x800A
#define GL_FUNC_REVERSE_SUBTRACT          0x800B
#define GL_CONSTANT_COLOR                 0x8001
#define GL_ONE_MINUS_CONSTANT_COLOR       0x8002
#define GL_CONSTANT_ALPHA                 0x8003
#define GL_ONE_MINUS_CONSTANT_ALPHA       0x8004
#define GL_SRC1_ALPHA                     0x8589
#define GL_SRC1_COLOR                     0x88F9
#define GL_ONE_MINUS_SRC1_COLOR           0x88FA
#define GL_ONE_MINUS_SRC1_ALPHA           0x88FB
#define GL_COMPRESSED_RGBA_S3TC_DXT1_EXT  0x83F1
#define GL_COMPRESSED_RGBA_S3TC_DXT3_EXT  0x83F2
#define GL_COMPRESSED_RGBA_S3TC_DXT5_EXT  0x83F3
#define GL_COMPRESSED_RED_RGTC1           0x8DBB
#define GL_COMPRESSED_RG_RGTC2            0x8DBD
#define GL_COMPRESSED_RGBA_BPTC_UNORM     0x8E8C
#define GL_TEXTURE_MAX_ANISOTROPY_EXT     0x84FE
#define GL_UPPER_LEFT                     0x8CA2
#define GL_ZERO_TO_ONE                    0x935F
#endif

#ifndef WGL_CONTEXT_MAJOR_VERSION_ARB
#define WGL_CONTEXT_MAJOR_VERSION_ARB     0x2091
#define WGL_CONTEXT_MINOR_VERSION_ARB     0x2092
#define WGL_CONTEXT_PROFILE_MASK_ARB      0x9126
#define WGL_CONTEXT_CORE_PROFILE_BIT_ARB  0x00000001
#endif

namespace Kernel {

static std::atomic<bool> g_prefer_opengl{false};
static std::atomic<bool> g_prefer_d3d11{false};

void set_prefer_opengl_backend(bool prefer_opengl) {
    g_prefer_opengl.store(prefer_opengl, std::memory_order_release);
}

IRenderBackend& active_render_backend() {
    static bool s_env_checked = false;
    if (!s_env_checked) {
        s_env_checked = true;
        if (const char* r = std::getenv("ORBIS_RENDERER")) {
            if (std::strcmp(r, "opengl") == 0 || std::strcmp(r, "gl") == 0 || std::strcmp(r, "OpenGL") == 0) {
                g_prefer_opengl.store(true, std::memory_order_release);
            } else if (std::strcmp(r, "d3d11") == 0 || std::strcmp(r, "D3D11") == 0 || std::strcmp(r, "dx11") == 0) {
                g_prefer_d3d11.store(true, std::memory_order_release);
            }
        }
        if (const char* g = std::getenv("ORBIS_OPENGL")) {
            if (std::strcmp(g, "1") == 0 || std::strcmp(g, "true") == 0) {
                g_prefer_opengl.store(true, std::memory_order_release);
            }
        }
    }
    if (g_prefer_opengl.load(std::memory_order_acquire)) {
        return OpenGLBackend::instance();
    }
    if (g_prefer_d3d11.load(std::memory_order_acquire)) {
        return D3D11Backend::instance();
    }
    return D3D12Backend::instance();
}

static constexpr uint32_t MAX_GL_TEX_DIM = 16384U;

namespace {
using PFN_glGenBuffers            = void (APIENTRY*)(GLsizei, GLuint*);
using PFN_glDeleteBuffers         = void (APIENTRY*)(GLsizei, const GLuint*);
using PFN_glBindBuffer            = void (APIENTRY*)(GLenum, GLuint);
using PFN_glBufferData            = void (APIENTRY*)(GLenum, ptrdiff_t, const void*, GLenum);
using PFN_glBufferSubData         = void (APIENTRY*)(GLenum, ptrdiff_t, ptrdiff_t, const void*);
using PFN_glGenVertexArrays       = void (APIENTRY*)(GLsizei, GLuint*);
using PFN_glDeleteVertexArrays    = void (APIENTRY*)(GLsizei, const GLuint*);
using PFN_glBindVertexArray       = void (APIENTRY*)(GLuint);
using PFN_glEnableVertexAttribArray = void (APIENTRY*)(GLuint);
using PFN_glVertexAttribPointer   = void (APIENTRY*)(GLuint, GLint, GLenum, GLboolean, GLsizei, const void*);
using PFN_glCreateShader          = GLuint (APIENTRY*)(GLenum);
using PFN_glDeleteShader          = void (APIENTRY*)(GLuint);
using PFN_glShaderSource          = void (APIENTRY*)(GLuint, GLsizei, const char* const*, const GLint*);
using PFN_glCompileShader         = void (APIENTRY*)(GLuint);
using PFN_glGetShaderiv           = void (APIENTRY*)(GLuint, GLenum, GLint*);
using PFN_glGetShaderInfoLog      = void (APIENTRY*)(GLuint, GLsizei, GLsizei*, char*);
using PFN_glCreateProgram         = GLuint (APIENTRY*)(void);
using PFN_glDeleteProgram         = void (APIENTRY*)(GLuint);
using PFN_glAttachShader          = void (APIENTRY*)(GLuint, GLuint);
using PFN_glLinkProgram           = void (APIENTRY*)(GLuint);
using PFN_glGetProgramiv          = void (APIENTRY*)(GLuint, GLenum, GLint*);
using PFN_glUseProgram            = void (APIENTRY*)(GLuint);
using PFN_glGetUniformLocation    = GLint (APIENTRY*)(GLuint, const char*);
using PFN_glUniform1i             = void (APIENTRY*)(GLint, GLint);
using PFN_glUniform1ui            = void (APIENTRY*)(GLint, GLuint);
using PFN_glActiveTexture         = void (APIENTRY*)(GLenum);
using PFN_glGenFramebuffers       = void (APIENTRY*)(GLsizei, GLuint*);
using PFN_glDeleteFramebuffers    = void (APIENTRY*)(GLsizei, const GLuint*);
using PFN_glBindFramebuffer       = void (APIENTRY*)(GLenum, GLuint);
using PFN_glFramebufferTexture2D  = void (APIENTRY*)(GLenum, GLenum, GLenum, GLuint, GLint);
using PFN_glGenRenderbuffers      = void (APIENTRY*)(GLsizei, GLuint*);
using PFN_glDeleteRenderbuffers   = void (APIENTRY*)(GLsizei, const GLuint*);
using PFN_glBindRenderbuffer      = void (APIENTRY*)(GLenum, GLuint);
using PFN_glRenderbufferStorage   = void (APIENTRY*)(GLenum, GLenum, GLsizei, GLsizei);
using PFN_glFramebufferRenderbuffer = void (APIENTRY*)(GLenum, GLenum, GLenum, GLuint);
using PFN_glBlendFuncSeparate     = void (APIENTRY*)(GLenum, GLenum, GLenum, GLenum);
using PFN_glBlendEquationSeparate = void (APIENTRY*)(GLenum, GLenum);
using PFN_glBlendColor            = void (APIENTRY*)(GLfloat, GLfloat, GLfloat, GLfloat);
using PFN_glCompressedTexImage2D  = void (APIENTRY*)(GLenum, GLint, GLenum, GLsizei, GLsizei, GLint, GLsizei, const void*);
using PFN_glGenerateMipmap        = void (APIENTRY*)(GLenum);
using PFN_glClipControl           = void (APIENTRY*)(GLenum, GLenum);
using PFN_wglCreateContextAttribsARB = HGLRC (WINAPI*)(HDC, HGLRC, const int*);
using PFN_wglSwapIntervalEXT      = BOOL (WINAPI*)(int);
} // namespace

static const char* kGlslVS = R"(#version 330 core
layout(location = 0) in vec4 aPos;
layout(location = 1) in vec2 aUV;
layout(location = 2) in vec4 aCol;
layout(location = 3) in vec3 aNorm;

uniform int uHasClipControl;
uniform int uFlipUV;

out vec2 vUV;
out vec4 vCol;
out vec3 vNorm;

void main() {
    if (uHasClipControl != 0) {
        gl_Position = aPos;
    } else {
        gl_Position = vec4(aPos.x, -aPos.y, aPos.z * 2.0 - aPos.w, aPos.w);
    }
    vUV   = (uFlipUV != 0) ? vec2(aUV.x, 1.0 - aUV.y) : aUV;
    vCol  = aCol;
    vNorm = aNorm;
}
)";

static const char* kGlslPS = R"(#version 330 core
in vec2 vUV;
in vec4 vCol;
in vec3 vNorm;

uniform int  uHasTex;
uniform int  uAlphaClip;
uniform uint uDstSel;
uniform sampler2D uTex0;
uniform sampler2D uTex1;

out vec4 FragColor;

void main() {
    if (uHasTex == 2) {
        float y  = texture(uTex0, vUV).r;
        vec2  uv = texture(uTex1, vUV).rg - vec2(0.5, 0.5);
        vec3 rgb = vec3(
            y + 1.402 * uv.y,
            y - 0.344136 * uv.x - 0.714136 * uv.y,
            y + 1.772 * uv.x
        );
        FragColor = vec4(clamp(rgb, 0.0, 1.0), 1.0) * vCol;
        return;
    }
    vec4 c = vCol;
    if (uHasTex != 0) {
        vec4 t = texture(uTex0, vUV);
        if (uHasTex == 3) {
            uint sx = uDstSel & 7u;
            uint sw = (uDstSel >> 9u) & 7u;
            if (sx == 1u && sw == 4u) t = vec4(1.0, 1.0, 1.0, t.r);
            else t = vec4(t.r, t.r, t.r, (sw == 4u) ? t.r : 1.0);
        }
        vec4 col = (uAlphaClip == 2) ? vec4(1.0) : vCol;
        c = t * col;
        if (uAlphaClip == 1 && c.a < 0.01) discard;
        if (uAlphaClip != 1 && uAlphaClip != 3) c.a = 1.0;
    }
    float nlen = dot(vNorm, vNorm);
    if (nlen > 0.01) {
        vec3 N = vNorm * inversesqrt(nlen);
        vec3 L = normalize(vec3(0.35, 0.85, -0.40));
        vec3 V = normalize(vec3(0.0, 0.45, -0.90));
        vec3 H = normalize(L + V);
        float ndotl = clamp(dot(N, L), 0.0, 1.0);
        float hemi = 0.5 + 0.5 * N.y;
        float spec = pow(clamp(dot(N, H), 0.0, 1.0), 28.0) * 0.22;
        vec3 lit = mix(vec3(0.32, 0.34, 0.40), vec3(0.60, 0.60, 0.63), hemi) + ndotl * vec3(0.62, 0.60, 0.55);
        c.rgb = c.rgb * lit + spec;
    }
    FragColor = c;
}
)";

struct OpenGLBackend::Impl {
    HWND  hwnd = nullptr;
    HDC   hdc = nullptr;
    HGLRC hglrc = nullptr;

    PFN_glGenBuffers              glGenBuffers = nullptr;
    PFN_glDeleteBuffers           glDeleteBuffers = nullptr;
    PFN_glBindBuffer              glBindBuffer = nullptr;
    PFN_glBufferData              glBufferData = nullptr;
    PFN_glBufferSubData           glBufferSubData = nullptr;
    PFN_glGenVertexArrays         glGenVertexArrays = nullptr;
    PFN_glDeleteVertexArrays      glDeleteVertexArrays = nullptr;
    PFN_glBindVertexArray         glBindVertexArray = nullptr;
    PFN_glEnableVertexAttribArray glEnableVertexAttribArray = nullptr;
    PFN_glVertexAttribPointer     glVertexAttribPointer = nullptr;
    PFN_glCreateShader            glCreateShader = nullptr;
    PFN_glDeleteShader            glDeleteShader = nullptr;
    PFN_glShaderSource            glShaderSource = nullptr;
    PFN_glCompileShader           glCompileShader = nullptr;
    PFN_glGetShaderiv             glGetShaderiv = nullptr;
    PFN_glGetShaderInfoLog        glGetShaderInfoLog = nullptr;
    PFN_glCreateProgram           glCreateProgram = nullptr;
    PFN_glDeleteProgram           glDeleteProgram = nullptr;
    PFN_glAttachShader            glAttachShader = nullptr;
    PFN_glLinkProgram             glLinkProgram = nullptr;
    PFN_glGetProgramiv            glGetProgramiv = nullptr;
    PFN_glUseProgram              glUseProgram = nullptr;
    PFN_glGetUniformLocation      glGetUniformLocation = nullptr;
    PFN_glUniform1i               glUniform1i = nullptr;
    PFN_glUniform1ui              glUniform1ui = nullptr;
    PFN_glActiveTexture           glActiveTexture = nullptr;
    PFN_glGenFramebuffers         glGenFramebuffers = nullptr;
    PFN_glDeleteFramebuffers      glDeleteFramebuffers = nullptr;
    PFN_glBindFramebuffer         glBindFramebuffer = nullptr;
    PFN_glFramebufferTexture2D    glFramebufferTexture2D = nullptr;
    PFN_glGenRenderbuffers        glGenRenderbuffers = nullptr;
    PFN_glDeleteRenderbuffers     glDeleteRenderbuffers = nullptr;
    PFN_glBindRenderbuffer        glBindRenderbuffer = nullptr;
    PFN_glRenderbufferStorage     glRenderbufferStorage = nullptr;
    PFN_glFramebufferRenderbuffer glFramebufferRenderbuffer = nullptr;
    PFN_glBlendFuncSeparate       glBlendFuncSeparate = nullptr;
    PFN_glBlendEquationSeparate   glBlendEquationSeparate = nullptr;
    PFN_glBlendColor              glBlendColor = nullptr;
    PFN_glCompressedTexImage2D    glCompressedTexImage2D = nullptr;
    PFN_glGenerateMipmap          glGenerateMipmap = nullptr;
    PFN_glClipControl             glClipControl = nullptr;
    PFN_wglSwapIntervalEXT        wglSwapIntervalEXT = nullptr;

    bool has_clip_control = false;
    GLuint prog = 0;
    GLuint vao = 0;
    GLuint vbo = 0;
    uint32_t vbo_cap = 0;

    GLint u_has_clip = -1, u_flip_uv = -1;
    GLint u_has_tex = -1, u_alpha_clip = -1, u_dst_sel = -1;
    GLint u_tex0 = -1, u_tex1 = -1;

    struct CachedTex {
        GLuint tex = 0;
        uint32_t w = 0, h = 0, dfmt = 0, tile = 0;
        uint64_t content_hash = 0;
        bool is_bc4 = false;
    };
    std::unordered_map<uint64_t, CachedTex> tex_cache;
    std::vector<GLuint> frame_temp_texs;

    struct OffscreenRT {
        GLuint fbo = 0;
        GLuint color_tex = 0;
        GLuint depth_rb = 0;
        uint32_t w = 0, h = 0;
    };
    std::unordered_map<uint64_t, OffscreenRT> offscreen_rts;
    uint64_t active_rt_base = 0;
    uint32_t active_rt_w = 0, active_rt_h = 0;

    GLuint fps_tex = 0;
    uint32_t last_fps_x10 = 0xFFFFFFFFU;
    std::vector<uint32_t> fps_buf;

    template <typename T>
    static bool load_proc(T& fn, const char* name) {
        void* p = reinterpret_cast<void*>(wglGetProcAddress(name));
        if (!p || p == reinterpret_cast<void*>(1) || p == reinterpret_cast<void*>(2) ||
            p == reinterpret_cast<void*>(3) || p == reinterpret_cast<void*>(-1)) {
            static HMODULE s_gl_mod = GetModuleHandleA("opengl32.dll");
            p = s_gl_mod ? reinterpret_cast<void*>(GetProcAddress(s_gl_mod, name)) : nullptr;
        }
        fn = reinterpret_cast<T>(p);
        return fn != nullptr;
    }

    bool load_functions() {
        bool ok = true;
        ok &= load_proc(glGenBuffers, "glGenBuffers");
        ok &= load_proc(glDeleteBuffers, "glDeleteBuffers");
        ok &= load_proc(glBindBuffer, "glBindBuffer");
        ok &= load_proc(glBufferData, "glBufferData");
        ok &= load_proc(glBufferSubData, "glBufferSubData");
        ok &= load_proc(glGenVertexArrays, "glGenVertexArrays");
        ok &= load_proc(glDeleteVertexArrays, "glDeleteVertexArrays");
        ok &= load_proc(glBindVertexArray, "glBindVertexArray");
        ok &= load_proc(glEnableVertexAttribArray, "glEnableVertexAttribArray");
        ok &= load_proc(glVertexAttribPointer, "glVertexAttribPointer");
        ok &= load_proc(glCreateShader, "glCreateShader");
        ok &= load_proc(glDeleteShader, "glDeleteShader");
        ok &= load_proc(glShaderSource, "glShaderSource");
        ok &= load_proc(glCompileShader, "glCompileShader");
        ok &= load_proc(glGetShaderiv, "glGetShaderiv");
        ok &= load_proc(glGetShaderInfoLog, "glGetShaderInfoLog");
        ok &= load_proc(glCreateProgram, "glCreateProgram");
        ok &= load_proc(glDeleteProgram, "glDeleteProgram");
        ok &= load_proc(glAttachShader, "glAttachShader");
        ok &= load_proc(glLinkProgram, "glLinkProgram");
        ok &= load_proc(glGetProgramiv, "glGetProgramiv");
        ok &= load_proc(glUseProgram, "glUseProgram");
        ok &= load_proc(glGetUniformLocation, "glGetUniformLocation");
        ok &= load_proc(glUniform1i, "glUniform1i");
        ok &= load_proc(glUniform1ui, "glUniform1ui");
        ok &= load_proc(glActiveTexture, "glActiveTexture");
        ok &= load_proc(glGenFramebuffers, "glGenFramebuffers");
        ok &= load_proc(glDeleteFramebuffers, "glDeleteFramebuffers");
        ok &= load_proc(glBindFramebuffer, "glBindFramebuffer");
        ok &= load_proc(glFramebufferTexture2D, "glFramebufferTexture2D");
        ok &= load_proc(glGenRenderbuffers, "glGenRenderbuffers");
        ok &= load_proc(glDeleteRenderbuffers, "glDeleteRenderbuffers");
        ok &= load_proc(glBindRenderbuffer, "glBindRenderbuffer");
        ok &= load_proc(glRenderbufferStorage, "glRenderbufferStorage");
        ok &= load_proc(glFramebufferRenderbuffer, "glFramebufferRenderbuffer");
        ok &= load_proc(glBlendFuncSeparate, "glBlendFuncSeparate");
        ok &= load_proc(glBlendEquationSeparate, "glBlendEquationSeparate");
        ok &= load_proc(glBlendColor, "glBlendColor");
        ok &= load_proc(glCompressedTexImage2D, "glCompressedTexImage2D");
        ok &= load_proc(glGenerateMipmap, "glGenerateMipmap");
        load_proc(glClipControl, "glClipControl");
        load_proc(wglSwapIntervalEXT, "wglSwapIntervalEXT");
        return ok;
    }
};

namespace {
struct ContextGuard {
    HDC hdc = nullptr;
    HGLRC hglrc = nullptr;
    bool active = false;
    ContextGuard(HDC dc, HGLRC rc) : hdc(dc), hglrc(rc) {
        if (hdc && hglrc) {
            if (wglGetCurrentContext() != hglrc) {
                active = (wglMakeCurrent(hdc, hglrc) == TRUE);
            } else {
                active = true;
            }
        }
    }
    ~ContextGuard() {
        if (active) {
            wglMakeCurrent(nullptr, nullptr);
        }
    }
};
} // namespace

static GLenum map_gl_blend(uint32_t v) {
    switch (v) {
        case 0:  return GL_ZERO;
        case 1:  return GL_ONE;
        case 2:  return GL_SRC_COLOR;
        case 3:  return GL_ONE_MINUS_SRC_COLOR;
        case 4:  return GL_SRC_ALPHA;
        case 5:  return GL_ONE_MINUS_SRC_ALPHA;
        case 6:  return GL_DST_ALPHA;
        case 7:  return GL_ONE_MINUS_DST_ALPHA;
        case 8:  return GL_DST_COLOR;
        case 9:  return GL_ONE_MINUS_DST_COLOR;
        case 10: return GL_SRC_ALPHA_SATURATE;
        case 13: return GL_CONSTANT_COLOR;
        case 14: return GL_ONE_MINUS_CONSTANT_COLOR;
        case 15: return GL_SRC1_COLOR;
        case 16: return GL_ONE_MINUS_SRC1_COLOR;
        case 17: return GL_SRC1_ALPHA;
        case 18: return GL_ONE_MINUS_SRC1_ALPHA;
        case 19: return GL_CONSTANT_ALPHA;
        case 20: return GL_ONE_MINUS_CONSTANT_ALPHA;
        default: return GL_ONE;
    }
}

static GLenum map_gl_blend_op(uint32_t v) {
    switch (v) {
        case 0: return GL_FUNC_ADD;
        case 1: return GL_FUNC_SUBTRACT;
        case 2: return GL_MIN;
        case 3: return GL_MAX;
        case 4: return GL_FUNC_REVERSE_SUBTRACT;
        default: return GL_FUNC_ADD;
    }
}

OpenGLBackend& OpenGLBackend::instance() {
    static OpenGLBackend s_inst;
    return s_inst;
}

OpenGLBackend::~OpenGLBackend() {
    shutdown();
}

bool OpenGLBackend::initialize(void* hwnd, int width, int height) {
    std::lock_guard<std::mutex> lock(m_mtx);
    if (m_initialized.load(std::memory_order_relaxed)) return true;
    if (!hwnd || width <= 0 || height <= 0 ||
        static_cast<uint32_t>(width) > MAX_GL_TEX_DIM ||
        static_cast<uint32_t>(height) > MAX_GL_TEX_DIM) {
        return false;
    }

    m_width = width;
    m_height = height;
    m_impl = new (std::nothrow) Impl();
    if (!m_impl) return false;
    m_impl->hwnd = static_cast<HWND>(hwnd);
    m_impl->hdc = GetDC(m_impl->hwnd);
    m_impl->active_rt_w = static_cast<uint32_t>(width);
    m_impl->active_rt_h = static_cast<uint32_t>(height);
    if (!m_impl->hdc) {
        shutdown_locked();
        return false;
    }

    PIXELFORMATDESCRIPTOR pfd{};
    pfd.nSize = sizeof(pfd);
    pfd.nVersion = 1;
    pfd.dwFlags = PFD_DRAW_TO_WINDOW | PFD_SUPPORT_OPENGL | PFD_DOUBLEBUFFER;
    pfd.iPixelType = PFD_TYPE_RGBA;
    pfd.cColorBits = 32;
    pfd.cDepthBits = 24;
    pfd.cStencilBits = 8;
    pfd.iLayerType = PFD_MAIN_PLANE;

    int pf = ChoosePixelFormat(m_impl->hdc, &pfd);
    if (!pf || !SetPixelFormat(m_impl->hdc, pf, &pfd)) {
        std::cerr << "[OpenGL] Echec ChoosePixelFormat / SetPixelFormat.\n";
        shutdown_locked();
        return false;
    }

    HGLRC temp_rc = wglCreateContext(m_impl->hdc);
    if (!temp_rc || !wglMakeCurrent(m_impl->hdc, temp_rc)) {
        if (temp_rc) wglDeleteContext(temp_rc);
        std::cerr << "[OpenGL] Echec wglCreateContext.\n";
        shutdown_locked();
        return false;
    }

    PFN_wglCreateContextAttribsARB create_attribs = nullptr;
    Impl::load_proc(create_attribs, "wglCreateContextAttribsARB");
    if (create_attribs) {
        const int attribs[] = {
            WGL_CONTEXT_MAJOR_VERSION_ARB, 3,
            WGL_CONTEXT_MINOR_VERSION_ARB, 3,
            WGL_CONTEXT_PROFILE_MASK_ARB, WGL_CONTEXT_CORE_PROFILE_BIT_ARB,
            0
        };
        HGLRC core_rc = create_attribs(m_impl->hdc, nullptr, attribs);
        if (core_rc) {
            wglMakeCurrent(nullptr, nullptr);
            wglDeleteContext(temp_rc);
            m_impl->hglrc = core_rc;
            wglMakeCurrent(m_impl->hdc, m_impl->hglrc);
        } else {
            m_impl->hglrc = temp_rc;
        }
    } else {
        m_impl->hglrc = temp_rc;
    }

    if (!m_impl->load_functions()) {
        std::cerr << "[OpenGL] Fonctions OpenGL 3.3 requises indisponibles.\n";
        wglMakeCurrent(nullptr, nullptr);
        shutdown_locked();
        return false;
    }

    auto compile_shader = [&](GLenum type, const char* src) -> GLuint {
        GLuint s = m_impl->glCreateShader(type);
        m_impl->glShaderSource(s, 1, &src, nullptr);
        m_impl->glCompileShader(s);
        GLint ok = 0;
        m_impl->glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
        if (!ok) {
            char log[1024]{};
            m_impl->glGetShaderInfoLog(s, sizeof(log), nullptr, log);
            std::cerr << "[OpenGL] Shader error: " << log << "\n";
            m_impl->glDeleteShader(s);
            return 0;
        }
        return s;
    };

    GLuint vs = compile_shader(GL_VERTEX_SHADER, kGlslVS);
    GLuint ps = compile_shader(GL_FRAGMENT_SHADER, kGlslPS);
    if (!vs || !ps) {
        if (vs) m_impl->glDeleteShader(vs);
        if (ps) m_impl->glDeleteShader(ps);
        wglMakeCurrent(nullptr, nullptr);
        shutdown_locked();
        return false;
    }

    m_impl->prog = m_impl->glCreateProgram();
    m_impl->glAttachShader(m_impl->prog, vs);
    m_impl->glAttachShader(m_impl->prog, ps);
    m_impl->glLinkProgram(m_impl->prog);
    m_impl->glDeleteShader(vs);
    m_impl->glDeleteShader(ps);

    GLint link_ok = 0;
    m_impl->glGetProgramiv(m_impl->prog, GL_LINK_STATUS, &link_ok);
    if (!link_ok) {
        wglMakeCurrent(nullptr, nullptr);
        shutdown_locked();
        return false;
    }

    m_impl->u_has_clip   = m_impl->glGetUniformLocation(m_impl->prog, "uHasClipControl");
    m_impl->u_flip_uv    = m_impl->glGetUniformLocation(m_impl->prog, "uFlipUV");
    m_impl->u_has_tex    = m_impl->glGetUniformLocation(m_impl->prog, "uHasTex");
    m_impl->u_alpha_clip = m_impl->glGetUniformLocation(m_impl->prog, "uAlphaClip");
    m_impl->u_dst_sel    = m_impl->glGetUniformLocation(m_impl->prog, "uDstSel");
    m_impl->u_tex0       = m_impl->glGetUniformLocation(m_impl->prog, "uTex0");
    m_impl->u_tex1       = m_impl->glGetUniformLocation(m_impl->prog, "uTex1");

    m_impl->glGenVertexArrays(1, &m_impl->vao);
    m_impl->glGenBuffers(1, &m_impl->vbo);
    m_impl->glBindVertexArray(m_impl->vao);
    m_impl->glBindBuffer(GL_ARRAY_BUFFER, m_impl->vbo);
    m_impl->vbo_cap = 8192;
    m_impl->glBufferData(GL_ARRAY_BUFFER, static_cast<ptrdiff_t>(m_impl->vbo_cap * sizeof(D3D11Vertex)), nullptr, GL_DYNAMIC_DRAW);

    const GLsizei stride = static_cast<GLsizei>(sizeof(D3D11Vertex));
    m_impl->glEnableVertexAttribArray(0);
    m_impl->glVertexAttribPointer(0, 4, GL_FLOAT, GL_FALSE, stride, reinterpret_cast<const void*>(offsetof(D3D11Vertex, x)));
    m_impl->glEnableVertexAttribArray(1);
    m_impl->glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, stride, reinterpret_cast<const void*>(offsetof(D3D11Vertex, u)));
    m_impl->glEnableVertexAttribArray(2);
    m_impl->glVertexAttribPointer(2, 4, GL_FLOAT, GL_FALSE, stride, reinterpret_cast<const void*>(offsetof(D3D11Vertex, r)));
    m_impl->glEnableVertexAttribArray(3);
    m_impl->glVertexAttribPointer(3, 3, GL_FLOAT, GL_FALSE, stride, reinterpret_cast<const void*>(offsetof(D3D11Vertex, nx)));

    if (m_impl->glClipControl) {
        m_impl->glClipControl(GL_UPPER_LEFT, GL_ZERO_TO_ONE);
        m_impl->has_clip_control = (glGetError() == GL_NO_ERROR);
    }
    if (m_impl->wglSwapIntervalEXT) {
        m_impl->wglSwapIntervalEXT(1);
    }

    glGenTextures(1, &m_impl->fps_tex);
    glBindTexture(GL_TEXTURE_2D, m_impl->fps_tex);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, 192, 36, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
    m_impl->fps_buf.resize(192 * 36, 0xCC101010U);

    wglMakeCurrent(nullptr, nullptr);
    m_initialized.store(true, std::memory_order_release);
    std::cout << "[OpenGL] Backend GPU OpenGL 3.3 Core initialise (" << width << "x" << height
              << ", clip_control=" << (m_impl->has_clip_control ? "oui" : "non") << ").\n";
    return true;
}

void OpenGLBackend::shutdown() {
    std::lock_guard<std::mutex> lock(m_mtx);
    shutdown_locked();
}

void OpenGLBackend::shutdown_locked() {
    if (!m_impl) {
        m_initialized.store(false, std::memory_order_release);
        return;
    }
    if (m_impl->hdc && m_impl->hglrc) {
        ContextGuard cg(m_impl->hdc, m_impl->hglrc);
        for (GLuint t : m_impl->frame_temp_texs) if (t) glDeleteTextures(1, &t);
        m_impl->frame_temp_texs.clear();
        for (auto& kv : m_impl->tex_cache) if (kv.second.tex) glDeleteTextures(1, &kv.second.tex);
        m_impl->tex_cache.clear();
        for (auto& kv : m_impl->offscreen_rts) {
            if (kv.second.depth_rb && m_impl->glDeleteRenderbuffers) m_impl->glDeleteRenderbuffers(1, &kv.second.depth_rb);
            if (kv.second.color_tex) glDeleteTextures(1, &kv.second.color_tex);
            if (kv.second.fbo && m_impl->glDeleteFramebuffers) m_impl->glDeleteFramebuffers(1, &kv.second.fbo);
        }
        m_impl->offscreen_rts.clear();
        if (m_impl->fps_tex) glDeleteTextures(1, &m_impl->fps_tex);
        if (m_impl->vbo && m_impl->glDeleteBuffers) m_impl->glDeleteBuffers(1, &m_impl->vbo);
        if (m_impl->vao && m_impl->glDeleteVertexArrays) m_impl->glDeleteVertexArrays(1, &m_impl->vao);
        if (m_impl->prog && m_impl->glDeleteProgram) m_impl->glDeleteProgram(m_impl->prog);
    }
    if (m_impl->hglrc) {
        wglDeleteContext(m_impl->hglrc);
        m_impl->hglrc = nullptr;
    }
    if (m_impl->hdc && m_impl->hwnd) {
        ReleaseDC(m_impl->hwnd, m_impl->hdc);
        m_impl->hdc = nullptr;
    }
    delete m_impl;
    m_impl = nullptr;
    m_initialized.store(false, std::memory_order_release);
    m_has_gpu_draws.store(false, std::memory_order_release);
}

void OpenGLBackend::set_render_target(uint64_t cb_base, uint32_t width, uint32_t height) {
    std::lock_guard<std::mutex> lock(m_mtx);
    if (!m_initialized.load(std::memory_order_relaxed) || !m_impl) return;
    if (cb_base == 0 || width == 0 || height == 0 || width > MAX_GL_TEX_DIM || height > MAX_GL_TEX_DIM) {
        m_impl->active_rt_base = 0;
        m_impl->active_rt_w = static_cast<uint32_t>(m_width);
        m_impl->active_rt_h = static_cast<uint32_t>(m_height);
        return;
    }

    auto& rt = m_impl->offscreen_rts[cb_base];
    if (!rt.fbo || rt.w != width || rt.h != height) {
        ContextGuard cg(m_impl->hdc, m_impl->hglrc);
        if (rt.depth_rb) { m_impl->glDeleteRenderbuffers(1, &rt.depth_rb); rt.depth_rb = 0; }
        if (rt.color_tex) { glDeleteTextures(1, &rt.color_tex); rt.color_tex = 0; }
        if (rt.fbo) { m_impl->glDeleteFramebuffers(1, &rt.fbo); rt.fbo = 0; }

        m_impl->glGenFramebuffers(1, &rt.fbo);
        m_impl->glBindFramebuffer(GL_FRAMEBUFFER, rt.fbo);

        glGenTextures(1, &rt.color_tex);
        glBindTexture(GL_TEXTURE_2D, rt.color_tex);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, static_cast<GLsizei>(width), static_cast<GLsizei>(height),
                     0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
        m_impl->glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, rt.color_tex, 0);

        m_impl->glGenRenderbuffers(1, &rt.depth_rb);
        m_impl->glBindRenderbuffer(GL_RENDERBUFFER, rt.depth_rb);
        m_impl->glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH24_STENCIL8, static_cast<GLsizei>(width), static_cast<GLsizei>(height));
        m_impl->glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_RENDERBUFFER, rt.depth_rb);

        rt.w = width;
        rt.h = height;
        glClearColor(0.0f, 0.0f, 0.0f, 0.0f);
        glClearDepth(1.0);
        glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
        m_impl->glBindFramebuffer(GL_FRAMEBUFFER, 0);
    }
    m_impl->active_rt_base = cb_base;
    m_impl->active_rt_w = width;
    m_impl->active_rt_h = height;
}

void OpenGLBackend::clear(float r, float g, float b, float a, float clear_z) {
    std::lock_guard<std::mutex> lock(m_mtx);
    if (!m_initialized.load(std::memory_order_relaxed) || !m_impl) return;
    m_has_gpu_draws.store(true, std::memory_order_release);
    ContextGuard cg(m_impl->hdc, m_impl->hglrc);
    GLuint fbo = 0;
    if (m_impl->active_rt_base != 0) {
        auto it = m_impl->offscreen_rts.find(m_impl->active_rt_base);
        if (it != m_impl->offscreen_rts.end()) fbo = it->second.fbo;
    }
    m_impl->glBindFramebuffer(GL_FRAMEBUFFER, fbo);
    glDisable(GL_SCISSOR_TEST);
    glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    glDepthMask(GL_TRUE);
    glClearColor(r, g, b, a);
    glClearDepth(static_cast<double>(clear_z));
    glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
}

void OpenGLBackend::clear_depth(float clear_z) {
    std::lock_guard<std::mutex> lock(m_mtx);
    if (!m_initialized.load(std::memory_order_relaxed) || !m_impl) return;
    m_has_gpu_draws.store(true, std::memory_order_release);
    ContextGuard cg(m_impl->hdc, m_impl->hglrc);
    GLuint fbo = 0;
    if (m_impl->active_rt_base != 0) {
        auto it = m_impl->offscreen_rts.find(m_impl->active_rt_base);
        if (it != m_impl->offscreen_rts.end()) fbo = it->second.fbo;
    }
    m_impl->glBindFramebuffer(GL_FRAMEBUFFER, fbo);
    glDisable(GL_SCISSOR_TEST);
    glDepthMask(GL_TRUE);
    glClearDepth(static_cast<double>(clear_z));
    glClear(GL_DEPTH_BUFFER_BIT);
}

void OpenGLBackend::draw_triangles(const D3D11Vertex* verts,
                                   uint32_t vert_count,
                                   const uint32_t* tsharp,
                                   bool blend_en,
                                   bool z_test_en,
                                   bool z_write_en,
                                   uint32_t z_func,
                                   const uint32_t* tsharp_uv,
                                   uint32_t color_write_mask,
                                   const int* scissor_rect,
                                   uint32_t blend0_reg,
                                   uint32_t cull_mode,
                                   const float* viewport_rect) {
    std::lock_guard<std::mutex> lock(m_mtx);
    if (!m_initialized.load(std::memory_order_relaxed) || !m_impl || !verts || vert_count < 3) return;
    m_has_gpu_draws.store(true, std::memory_order_release);
    ContextGuard cg(m_impl->hdc, m_impl->hglrc);

    m_impl->glBindVertexArray(m_impl->vao);
    m_impl->glBindBuffer(GL_ARRAY_BUFFER, m_impl->vbo);
    if (vert_count > m_impl->vbo_cap) {
        m_impl->vbo_cap = std::max(vert_count, 8192U);
        m_impl->glBufferData(GL_ARRAY_BUFFER, static_cast<ptrdiff_t>(m_impl->vbo_cap * sizeof(D3D11Vertex)), nullptr, GL_DYNAMIC_DRAW);
    }
    m_impl->glBufferSubData(GL_ARRAY_BUFFER, 0, static_cast<ptrdiff_t>(vert_count * sizeof(D3D11Vertex)), verts);

    auto resolve_tex = [&](const uint32_t* ts, bool* out_is_rt, bool* out_is_bc4) -> GLuint {
        if (out_is_rt) *out_is_rt = false;
        if (out_is_bc4) *out_is_bc4 = false;
        if (!ts) return 0;
        uint64_t key = (static_cast<uint64_t>(ts[0]) << 8) | (static_cast<uint64_t>(ts[1] & 0x3FU) << 40);
        if (key == 0) return 0;

        auto rtit = m_impl->offscreen_rts.find(key);
        if (rtit != m_impl->offscreen_rts.end() && rtit->second.color_tex) {
            if (out_is_rt) *out_is_rt = true;
            return rtit->second.color_tex;
        }

        uint32_t dfmt_t  = (ts[1] >> 20) & 0x3FU;
        uint32_t tile_t  = (ts[3] >> 20) & 0x1FU;
        uint32_t w_t     = (ts[2] & 0x3FFFU) + 1U;
        uint32_t h_t     = ((ts[2] >> 14) & 0x3FFFU) + 1U;
        uint32_t pitch_t = ((ts[4] >> 13) & 0x3FFFU) + 1U;
        if (pitch_t < w_t) pitch_t = w_t;
        const bool is_dyn_yuv = (tsharp_uv != nullptr && (dfmt_t == 1 || dfmt_t == 3) && (tile_t == 8 || tile_t == 31));
        const bool check_hash = (!is_dyn_yuv && (dfmt_t == 1 || dfmt_t == 3 || dfmt_t == 10 || dfmt_t == 16 || tile_t == 8 || tile_t == 31));
        uint64_t cur_hash = 0;
        if (check_hash) {
            const uint32_t bpp_est = (dfmt_t == 1) ? 1U : ((dfmt_t == 3 || dfmt_t == 16) ? 2U : 4U);
            const size_t approx = static_cast<size_t>(pitch_t) * h_t * bpp_est;
            if (approx >= 4 && approx <= (64ULL * 1024ULL * 1024ULL) && gcn_is_valid_ptr(key, approx)) {
                const uint8_t* p = reinterpret_cast<const uint8_t*>(key);
                uint64_t h = 14695981039346656037ULL;
                size_t step = std::max<size_t>(4U, approx / 32U);
                for (size_t off = 0; off + 4 <= approx; off += step) {
                    uint32_t v = 0;
                    std::memcpy(&v, p + off, 4);
                    h ^= v;
                    h *= 1099511628211ULL;
                }
                cur_hash = h ? h : 1ULL;
            }
        }

        auto it = m_impl->tex_cache.find(key);
        if (it != m_impl->tex_cache.end()) {
            if (!is_dyn_yuv && it->second.w == w_t && it->second.h == h_t && it->second.dfmt == dfmt_t && it->second.tile == tile_t &&
                (!check_hash || cur_hash == 0 || it->second.content_hash == cur_hash)) {
                if (out_is_bc4) *out_is_bc4 = it->second.is_bc4;
                return it->second.tex;
            }
            if (it->second.tex) glDeleteTextures(1, &it->second.tex);
            m_impl->tex_cache.erase(it);
        }

        if (is_dyn_yuv && w_t <= MAX_GL_TEX_DIM && h_t <= MAX_GL_TEX_DIM &&
            gcn_is_valid_ptr(key, static_cast<size_t>(pitch_t) * ((dfmt_t == 1) ? 1U : 2U) * h_t)) {
            GLuint tex = 0;
            glGenTextures(1, &tex);
            glBindTexture(GL_TEXTURE_2D, tex);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
            glPixelStorei(GL_UNPACK_ROW_LENGTH, static_cast<GLint>(pitch_t));
            glTexImage2D(GL_TEXTURE_2D, 0, (dfmt_t == 1) ? GL_R8 : GL_RG8,
                         static_cast<GLsizei>(w_t), static_cast<GLsizei>(h_t), 0,
                         (dfmt_t == 1) ? GL_RED : GL_RG, GL_UNSIGNED_BYTE, reinterpret_cast<const void*>(key));
            glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
            m_impl->frame_temp_texs.push_back(tex);
            return tex;
        }

        uint32_t tw = 0, th = 0, dfmt = 0, nfmt = 0, row_pitch = 0;
        if (!is_dyn_yuv) {
            std::vector<uint8_t> bc_data;
            if (GcnVm::untile_bc_texture(ts, bc_data, tw, th, dfmt, nfmt, row_pitch)) {
                GLenum fmt = 0;
                if (dfmt == 19 || dfmt == 35)      fmt = GL_COMPRESSED_RGBA_S3TC_DXT1_EXT;
                else if (dfmt == 20 || dfmt == 36) fmt = GL_COMPRESSED_RGBA_S3TC_DXT3_EXT;
                else if (dfmt == 21 || dfmt == 37) fmt = GL_COMPRESSED_RGBA_S3TC_DXT5_EXT;
                else if (dfmt == 38)               fmt = GL_COMPRESSED_RED_RGTC1;
                else if (dfmt == 39)               fmt = GL_COMPRESSED_RG_RGTC2;
                else if (dfmt == 41)               fmt = GL_COMPRESSED_RGBA_BPTC_UNORM;

                const uint32_t aligned_w = (tw + 3U) & ~3U;
                const uint32_t aligned_h = (th + 3U) & ~3U;
                if (fmt != 0 && aligned_w > 0 && aligned_h > 0 && !bc_data.empty()) {
                    GLuint tex = 0;
                    glGenTextures(1, &tex);
                    glBindTexture(GL_TEXTURE_2D, tex);
                    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
                    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
                    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_REPEAT);
                    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_REPEAT);
                    m_impl->glCompressedTexImage2D(GL_TEXTURE_2D, 0, fmt,
                                                   static_cast<GLsizei>(aligned_w), static_cast<GLsizei>(aligned_h),
                                                   0, static_cast<GLsizei>(bc_data.size()), bc_data.data());
                    if (glGetError() == GL_NO_ERROR) {
                        bool is_bc4 = (fmt == GL_COMPRESSED_RED_RGTC1);
                        m_impl->tex_cache[key] = { tex, w_t, h_t, dfmt_t, tile_t, cur_hash, is_bc4 };
                        if (out_is_bc4) *out_is_bc4 = is_bc4;
                        return tex;
                    }
                    glDeleteTextures(1, &tex);
                }
            }
        } else {
            GcnVm::invalidate_texture_range(key, 4);
        }

        const uint32_t* px = GcnVm::get_decoded_texture(ts, tw, th);
        if (px && tw > 0 && th > 0 && tw <= MAX_GL_TEX_DIM && th <= MAX_GL_TEX_DIM) {
            GLuint tex = 0;
            glGenTextures(1, &tex);
            glBindTexture(GL_TEXTURE_2D, tex);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, is_dyn_yuv ? GL_LINEAR : GL_LINEAR_MIPMAP_LINEAR);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, is_dyn_yuv ? GL_CLAMP_TO_EDGE : GL_REPEAT);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, is_dyn_yuv ? GL_CLAMP_TO_EDGE : GL_REPEAT);
            glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, static_cast<GLsizei>(tw), static_cast<GLsizei>(th),
                         0, GL_RGBA, GL_UNSIGNED_BYTE, px);
            if (!is_dyn_yuv && m_impl->glGenerateMipmap) {
                m_impl->glGenerateMipmap(GL_TEXTURE_2D);
                glTexParameterf(GL_TEXTURE_2D, GL_TEXTURE_MAX_ANISOTROPY_EXT, 8.0f);
                while (glGetError() != GL_NO_ERROR) {}
                m_impl->tex_cache[key] = { tex, w_t, h_t, dfmt_t, tile_t, cur_hash, false };
            } else if (is_dyn_yuv) {
                m_impl->frame_temp_texs.push_back(tex);
            } else {
                m_impl->tex_cache[key] = { tex, w_t, h_t, dfmt_t, tile_t, cur_hash, false };
            }
            return tex;
        }
        return 0;
    };

    bool srv_is_rt = false, srv_is_bc4 = false;
    GLuint tex0 = resolve_tex(tsharp, &srv_is_rt, &srv_is_bc4);
    GLuint tex1 = resolve_tex(tsharp_uv, nullptr, nullptr);
    int has_tex_mode = (tex0 && tex1) ? 2 : (tex0 ? (srv_is_bc4 ? 3 : 1) : 0);
    uint32_t dst_sel = tsharp ? (tsharp[3] & 0xFFFU) : 0U;

    bool rt_zero_col = false;
    if (srv_is_rt && vert_count > 0) {
        const auto& v0 = verts[0];
        if (v0.r == 0.0f && v0.g == 0.0f && v0.b == 0.0f && v0.a == 0.0f) rt_zero_col = true;
    }
    int alpha_clip = rt_zero_col ? 2 : (blend_en ? (srv_is_rt ? 3 : 1) : 0);

    GLuint fbo = 0;
    uint32_t rt_w = static_cast<uint32_t>(m_width);
    uint32_t rt_h = static_cast<uint32_t>(m_height);
    if (m_impl->active_rt_base != 0) {
        auto rtit = m_impl->offscreen_rts.find(m_impl->active_rt_base);
        if (rtit != m_impl->offscreen_rts.end() && rtit->second.fbo) {
            fbo = rtit->second.fbo;
            rt_w = rtit->second.w;
            rt_h = rtit->second.h;
        }
    }
    m_impl->glBindFramebuffer(GL_FRAMEBUFFER, fbo);

    float vx = 0.0f, vy = 0.0f, vw = static_cast<float>(rt_w), vh = static_cast<float>(rt_h);
    if (viewport_rect && viewport_rect[2] > 0.0f && viewport_rect[3] > 0.0f) {
        vx = viewport_rect[0];
        vy = viewport_rect[1];
        vw = viewport_rect[2];
        vh = viewport_rect[3];
    }
    GLint gl_vy = m_impl->has_clip_control ? static_cast<GLint>(vy)
                                           : static_cast<GLint>(static_cast<float>(rt_h) - (vy + vh));
    glViewport(static_cast<GLint>(vx), gl_vy, static_cast<GLsizei>(vw), static_cast<GLsizei>(vh));

    if (scissor_rect) {
        int sl = std::clamp(scissor_rect[0], 0, static_cast<int>(rt_w));
        int st = std::clamp(scissor_rect[1], 0, static_cast<int>(rt_h));
        int sr = std::clamp(scissor_rect[2], sl, static_cast<int>(rt_w));
        int sb = std::clamp(scissor_rect[3], st, static_cast<int>(rt_h));
        glEnable(GL_SCISSOR_TEST);
        GLint gl_sy = m_impl->has_clip_control ? st : (static_cast<int>(rt_h) - sb);
        glScissor(sl, gl_sy, sr - sl, sb - st);
    } else {
        glDisable(GL_SCISSOR_TEST);
    }

    bool c_front = (cull_mode & 1U) != 0;
    bool c_back  = (cull_mode & 2U) != 0;
    bool cw_face = (cull_mode & 4U) != 0;
    if (!m_impl->has_clip_control) cw_face = !cw_face;
    if ((c_back && !c_front) || (c_front && !c_back)) {
        glEnable(GL_CULL_FACE);
        glCullFace(c_back ? GL_BACK : GL_FRONT);
        glFrontFace(cw_face ? GL_CW : GL_CCW);
    } else {
        glDisable(GL_CULL_FACE);
    }

    if (!z_test_en && !z_write_en) {
        glDisable(GL_DEPTH_TEST);
        glDepthMask(GL_FALSE);
    } else {
        glEnable(GL_DEPTH_TEST);
        glDepthMask(z_write_en ? GL_TRUE : GL_FALSE);
        static const GLenum kGlZFuncs[8] = {
            GL_NEVER, GL_LESS, GL_EQUAL, GL_LEQUAL, GL_GREATER, GL_NOTEQUAL, GL_GEQUAL, GL_ALWAYS
        };
        glDepthFunc(z_test_en ? kGlZFuncs[z_func & 7U] : GL_ALWAYS);
    }

    glColorMask((color_write_mask & 1U) ? GL_TRUE : GL_FALSE,
                (color_write_mask & 2U) ? GL_TRUE : GL_FALSE,
                (color_write_mask & 4U) ? GL_TRUE : GL_FALSE,
                (color_write_mask & 8U) ? GL_TRUE : GL_FALSE);

    bool effective_blend = blend_en && !rt_zero_col;
    if (effective_blend) {
        glEnable(GL_BLEND);
        if (blend0_reg == 0) {
            m_impl->glBlendFuncSeparate(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA, GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
            m_impl->glBlendEquationSeparate(GL_FUNC_ADD, GL_FUNC_ADD);
        } else {
            uint32_t c_src = blend0_reg & 0x1FU;
            uint32_t c_op  = (blend0_reg >> 5) & 0x7U;
            uint32_t c_dst = (blend0_reg >> 8) & 0x1FU;
            bool sep_alpha = (blend0_reg & (1U << 29)) != 0;
            uint32_t a_src = sep_alpha ? ((blend0_reg >> 16) & 0x1FU) : c_src;
            uint32_t a_op  = sep_alpha ? ((blend0_reg >> 21) & 0x7U)  : c_op;
            uint32_t a_dst = sep_alpha ? ((blend0_reg >> 24) & 0x1FU) : c_dst;
            bool is_pure_add = (c_op == 0 && c_src == 1 && c_dst == 1);
            if (is_pure_add) {
                m_impl->glBlendColor(0.15f, 0.15f, 0.15f, 0.15f);
                m_impl->glBlendFuncSeparate(GL_CONSTANT_COLOR, map_gl_blend(c_dst), map_gl_blend(a_src), map_gl_blend(a_dst));
            } else {
                m_impl->glBlendFuncSeparate(map_gl_blend(c_src), map_gl_blend(c_dst), map_gl_blend(a_src), map_gl_blend(a_dst));
            }
            m_impl->glBlendEquationSeparate(map_gl_blend_op(c_op), map_gl_blend_op(a_op));
        }
    } else {
        glDisable(GL_BLEND);
    }

    m_impl->glUseProgram(m_impl->prog);
    m_impl->glUniform1i(m_impl->u_has_clip, m_impl->has_clip_control ? 1 : 0);
    m_impl->glUniform1i(m_impl->u_flip_uv, (srv_is_rt && !m_impl->has_clip_control) ? 1 : 0);
    m_impl->glUniform1i(m_impl->u_has_tex, has_tex_mode);
    m_impl->glUniform1i(m_impl->u_alpha_clip, alpha_clip);
    m_impl->glUniform1ui(m_impl->u_dst_sel, dst_sel);
    m_impl->glUniform1i(m_impl->u_tex0, 0);
    m_impl->glUniform1i(m_impl->u_tex1, 1);

    m_impl->glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, tex0);
    m_impl->glActiveTexture(GL_TEXTURE1);
    glBindTexture(GL_TEXTURE_2D, tex1);

    glDrawArrays(GL_TRIANGLES, 0, static_cast<GLsizei>(vert_count));
}

static void render_gl_fps_to_rgba(uint32_t* buf, int w, int h, uint32_t fps_x10) {
    std::fill_n(buf, static_cast<size_t>(w) * h, 0xCC101010U);
    char text[32];
    uint32_t whole = fps_x10 / 10, frac = fps_x10 % 10;
    if (whole >= 10) std::snprintf(text, sizeof(text), "GL FPS: %u", whole);
    else std::snprintf(text, sizeof(text), "GL FPS: %u.%u", whole, frac);

    auto get_glyph = [](char c, uint8_t rows[7]) {
        static const uint8_t G_EMPTY[7] = {0,0,0,0,0,0,0};
        static const uint8_t G_G[7] = {0x0E,0x10,0x10,0x17,0x11,0x11,0x0F};
        static const uint8_t G_L[7] = {0x10,0x10,0x10,0x10,0x10,0x10,0x1F};
        static const uint8_t G_F[7] = {0x1F,0x10,0x10,0x1E,0x10,0x10,0x10};
        static const uint8_t G_P[7] = {0x1E,0x11,0x11,0x1E,0x10,0x10,0x10};
        static const uint8_t G_S[7] = {0x0F,0x10,0x10,0x0E,0x01,0x01,0x1E};
        static const uint8_t G_COLON[7] = {0x00,0x04,0x04,0x00,0x04,0x04,0x00};
        static const uint8_t G_DOT[7]   = {0x00,0x00,0x00,0x00,0x00,0x06,0x06};
        static const uint8_t G_DIGITS[10][7] = {
            {0x0E,0x11,0x13,0x15,0x19,0x11,0x0E}, {0x04,0x0C,0x04,0x04,0x04,0x04,0x0E},
            {0x0E,0x11,0x01,0x02,0x04,0x08,0x1F}, {0x1F,0x02,0x04,0x02,0x01,0x11,0x0E},
            {0x02,0x06,0x0A,0x12,0x1F,0x02,0x02}, {0x1F,0x10,0x1E,0x01,0x01,0x11,0x0E},
            {0x06,0x08,0x10,0x1E,0x11,0x11,0x0E}, {0x1F,0x01,0x02,0x04,0x08,0x08,0x08},
            {0x0E,0x11,0x11,0x0E,0x11,0x11,0x0E}, {0x0E,0x11,0x11,0x0F,0x01,0x02,0x0C},
        };
        const uint8_t* src = G_EMPTY;
        if (c == 'G') src = G_G; else if (c == 'L') src = G_L;
        else if (c == 'F') src = G_F; else if (c == 'P') src = G_P; else if (c == 'S') src = G_S;
        else if (c == ':') src = G_COLON; else if (c == '.') src = G_DOT;
        else if (c >= '0' && c <= '9') src = G_DIGITS[c - '0'];
        std::memcpy(rows, src, 7);
    };

    const int scale = 2, pad_x = 8, pad_y = 8;
    const int len = static_cast<int>(std::strlen(text));
    const uint32_t fg = 0xFF60FF20U;
    for (int i = 0; i < len; ++i) {
        uint8_t glyph[7];
        get_glyph(text[i], glyph);
        int gx0 = pad_x + i * (6 * scale);
        for (int row = 0; row < 7; ++row) {
            for (int col = 0; col < 5; ++col) {
                if (glyph[row] & (1 << (4 - col))) {
                    for (int sy = 0; sy < scale; ++sy) {
                        for (int sx = 0; sx < scale; ++sx) {
                            int px = gx0 + col * scale + sx;
                            int py = pad_y + row * scale + sy;
                            if (px < w && py < h) buf[py * w + px] = fg;
                        }
                    }
                }
            }
        }
    }
}

void OpenGLBackend::present(uint32_t fps_x10) {
    std::lock_guard<std::mutex> lock(m_mtx);
    if (!m_initialized.load(std::memory_order_relaxed) || !m_impl) return;
    uint64_t fc = m_frame_count.fetch_add(1, std::memory_order_relaxed) + 1;
    if (fc == 1 || (fc % 300 == 0)) {
        std::cout << "[OPENGL_LOG frame=" << fc << "] tex_cache=" << m_impl->tex_cache.size()
                  << " offscreen_rts=" << m_impl->offscreen_rts.size() << "\n";
    }
    ContextGuard cg(m_impl->hdc, m_impl->hglrc);

    if (m_impl->fps_tex && m_width > 0 && m_height > 0) {
        if (fps_x10 != m_impl->last_fps_x10) {
            m_impl->last_fps_x10 = fps_x10;
            render_gl_fps_to_rgba(m_impl->fps_buf.data(), 192, 36, fps_x10);
            glBindTexture(GL_TEXTURE_2D, m_impl->fps_tex);
            glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, 192, 36, GL_RGBA, GL_UNSIGNED_BYTE, m_impl->fps_buf.data());
        }
        float x0 = -1.0f + (16.0f * 2.0f) / m_width;
        float y0 =  1.0f - (16.0f * 2.0f) / m_height;
        float x1 = -1.0f + ((16.0f + 192.0f) * 2.0f) / m_width;
        float y1 =  1.0f - ((16.0f + 36.0f) * 2.0f) / m_height;
        D3D11Vertex q[6] = {
            {x0, y0, 0.0f, 1.0f, 0.0f, 0.0f, 1, 1, 1, 1},
            {x1, y0, 0.0f, 1.0f, 1.0f, 0.0f, 1, 1, 1, 1},
            {x1, y1, 0.0f, 1.0f, 1.0f, 1.0f, 1, 1, 1, 1},
            {x0, y0, 0.0f, 1.0f, 0.0f, 0.0f, 1, 1, 1, 1},
            {x1, y1, 0.0f, 1.0f, 1.0f, 1.0f, 1, 1, 1, 1},
            {x0, y1, 0.0f, 1.0f, 0.0f, 1.0f, 1, 1, 1, 1},
        };
        m_impl->glBindFramebuffer(GL_FRAMEBUFFER, 0);
        glViewport(0, 0, m_width, m_height);
        glDisable(GL_SCISSOR_TEST);
        glDisable(GL_CULL_FACE);
        glDisable(GL_DEPTH_TEST);
        glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
        glEnable(GL_BLEND);
        m_impl->glBlendFuncSeparate(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA, GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
        m_impl->glBlendEquationSeparate(GL_FUNC_ADD, GL_FUNC_ADD);

        m_impl->glBindVertexArray(m_impl->vao);
        m_impl->glBindBuffer(GL_ARRAY_BUFFER, m_impl->vbo);
        m_impl->glBufferSubData(GL_ARRAY_BUFFER, 0, sizeof(q), q);
        m_impl->glUseProgram(m_impl->prog);
        m_impl->glUniform1i(m_impl->u_has_clip, m_impl->has_clip_control ? 1 : 0);
        m_impl->glUniform1i(m_impl->u_flip_uv, 0);
        m_impl->glUniform1i(m_impl->u_has_tex, 1);
        m_impl->glUniform1i(m_impl->u_alpha_clip, 1);
        m_impl->glUniform1ui(m_impl->u_dst_sel, 0);
        m_impl->glUniform1i(m_impl->u_tex0, 0);
        m_impl->glActiveTexture(GL_TEXTURE0);
        glBindTexture(GL_TEXTURE_2D, m_impl->fps_tex);
        glDrawArrays(GL_TRIANGLES, 0, 6);
    }

    SwapBuffers(m_impl->hdc);
    for (GLuint t : m_impl->frame_temp_texs) if (t) glDeleteTextures(1, &t);
    m_impl->frame_temp_texs.clear();
}

void OpenGLBackend::invalidate_texture_range(uint64_t addr, size_t size) {
    std::lock_guard<std::mutex> lock(m_mtx);
    if (!m_initialized.load(std::memory_order_relaxed) || !m_impl || addr == 0 || size == 0) return;
    ContextGuard cg(m_impl->hdc, m_impl->hglrc);
    for (auto it = m_impl->tex_cache.begin(); it != m_impl->tex_cache.end(); ) {
        if (it->first >= addr && (it->first - addr) < static_cast<uint64_t>(size)) {
            if (it->second.tex) glDeleteTextures(1, &it->second.tex);
            it = m_impl->tex_cache.erase(it);
        } else {
            ++it;
        }
    }
}

} // namespace Kernel

#else

namespace Kernel {
void set_prefer_opengl_backend(bool) {}
IRenderBackend& active_render_backend() { return OpenGLBackend::instance(); }
OpenGLBackend& OpenGLBackend::instance() { static OpenGLBackend s; return s; }
OpenGLBackend::~OpenGLBackend() {}
bool OpenGLBackend::initialize(void*, int, int) { return false; }
void OpenGLBackend::shutdown() {}
void OpenGLBackend::shutdown_locked() {}
void OpenGLBackend::set_render_target(uint64_t, uint32_t, uint32_t) {}
void OpenGLBackend::clear(float, float, float, float, float) {}
void OpenGLBackend::clear_depth(float) {}
void OpenGLBackend::draw_triangles(const D3D11Vertex*, uint32_t, const uint32_t*, bool, bool, bool, uint32_t, const uint32_t*, uint32_t, const int*, uint32_t, uint32_t, const float*) {}
void OpenGLBackend::present(uint32_t) {}
void OpenGLBackend::invalidate_texture_range(uint64_t, size_t) {}
} // namespace Kernel

#endif
