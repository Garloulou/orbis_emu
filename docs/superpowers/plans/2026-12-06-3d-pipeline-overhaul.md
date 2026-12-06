# 3D Pipeline Overhaul (Approche A) Implementation Plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development (recommended) or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** Deliver a complete, accurate, and high-performance 3D rendering pipeline across `PM4/Gnm -> GCN VS/PS/CS HLSL Translators -> Direct3D 12 Backend` without per-game hacks.

**Architecture:** Unify Sea Islands GCN ISA decoding/HLSL emission in a shared header (`gcn_isa_hlsl.h`) with automated C++ unit tests, complete D3D12 resource/texture types (`Cube`, `2DArray`, `3D`, multi-mip BCn + `BC6H`, native HDR formats), and wire all missing hardware pipeline states (per-MRT blend, blend factor, depth bias, clip control, viewport Z, GPU `RECTLIST`/`QUADLIST` and zero-copy triangle index upload).

**Tech Stack:** C++20 (`RelWithDebInfo`, MinGW-w64 GCC `ucrt64`, `-fno-exceptions`), Direct3D 12 (`d3d12`, `dxgi`, `d3dcompiler`), HLSL Shader Model 5.0 (`vs_5_0`, `ps_5_0`, `cs_5_0`), CMake + Ninja (`build.ps1`).

**Spec:** `docs/superpowers/specs/2026-12-06-3d-pipeline-overhaul-design.md`

## Global Constraints
- Windows x64, MinGW-w64 GCC 11+ (`-Wall -Wextra`, `-fno-exceptions -fno-asynchronous-unwind-tables`), zero warnings and zero errors on `.\build.ps1`.
- No per-title (`CUSA*`) workarounds or hacks in the renderer.
- Keep `PsoKey` explicitly padded (`static_assert(sizeof(PsoKey) == ...)` with `std::memcmp` equality).
- `PRIM_RECTLIST` (`17`) early skip applies ONLY to `cb_mode >= 2` (`CB_ELIMINATE_FAST_CLEAR` / `CB_RESOLVE` / `CB_DECOMPRESS` / `CB_FMASK_DECOMPRESS`); all other `PRIM_RECTLIST` draws run through `draw_gcn_gpu_vs` + GPU PS first, keeping the old `clear()`/drop heuristic strictly as fallback when VS or PS translation fails.
- Every task must keep existing 2D/3D titles (`2048`, `Celeste`, 3D `RomJeu` titles) compiling and free of regressions (`D3D12_IQ` = 0 errors under `ORBIS_D3D12_DEBUG=1`).

## Review Focus
- `gcn_vs_translator.cpp` / `gcn_ps_translator.cpp` silent ISA mis-decodings (`VOP3` `0x140..0x171`, `SOP2` `1..42`, `SOPK` `2..17`, 64-bit `SOP2` high-dword logic) that produce garbage geometry/lighting instead of failing cleanly.
- `T#` texture reuse or type transitions (`2D` vs `2DArray` vs `Cube` vs `3D`, `mip_count > 1`, `BC6H`, native HDR) colliding in `tex_cache` or binding mismatched `SRV` dimensions vs HLSL shader declarations.
- `PRIM_RECTLIST (index_count == 3)` depth-only (`cb_mode == 0`) or PS-colored fullscreen passes being dropped before GPU VS+PS, or leaving stale `m_has_const_ps_color` / `clear()` side effects.
- `D3D12Backend` `kTableSize` / root signature / `srv_ring_pos` overflow when expanding `PS` textures to 16 and binding `VB` SRVs (`MUBUF` in PS) alongside `VS` SRVs.
- `DepthBuf` reuse when a `db_z_base` address is reallocated at smaller dimensions (snapshot dimensions must match the active render target / depth surface).

---

### Task 1: Standalone GPU Unit Test Harness & Shared GCN ISA HLSL Helpers

**Files:**
- Create: `src/gpu/gcn/gcn_isa_hlsl.h`
- Create: `tests/gpu_pipeline_tests.cpp`
- Modify: `CMakeLists.txt`

**Interfaces:**
- Produces in `src/gpu/gcn/gcn_isa_hlsl.h` (under `namespace Kernel::GcnIsa`):
  - `bool decode_sop2_scalar(uint32_t op, uint32_t a, uint32_t b, uint64_t a64, uint64_t b64, uint32_t& scc, uint32_t& out32, uint64_t& out64, bool& is64)`
  - `bool decode_sopk_scalar(uint32_t op, uint32_t cur_sd, int16_t simm, uint32_t& scc, uint32_t& out32, bool& write_dst)`
  - `std::string vop3_3src_hlsl(uint32_t op, const std::string& a, const std::string& b, const std::string& c, bool& is_float)`
  - `std::string tbuf_load_hlsl_helper()` (shared `gcn_tbuf_load` supporting `dfmt` 1..14 including `10_10_10_2` and `11_11_10_FLOAT`)
- Consumes: `src/common/log.h`, `src/gpu/gcn/gcn_vm.h`.

- [ ] **Step 1: Add `tests/gpu_pipeline_tests.cpp` and optional CMake test target `orbis_gpu_tests` (links only `gpu/gcn` + `common/log.cpp` + `memory` stubs, no window required)**

```cpp
// tests/gpu_pipeline_tests.cpp — test assertions for Task 1:
// 1. decode_sop2_scalar: S_SUB_U32(op=1), S_MUL_I32(op=38), S_BFE_U32(op=39),
//    S_BFE_I32(op=40), S_OR_B64(op=17) preserves upper 32 bits, S_XOR_B64(op=19), S_ANDN2_B64(op=21).
// 2. decode_sopk_scalar: S_CMOVK_I32(op=2), S_CMPK_*(op=3..14) sets scc,
//    S_ADDK_I32(op=15), S_MULK_I32(op=16).
// 3. vop3_3src_hlsl: V_MAD_LEGACY_F32(320), V_MAD_F32(321), V_MAD_I32_I24(322),
//    V_MAD_U32_U24(323), V_CUBEID(324), V_BFE_U32(328), V_BFE_I32(329),
//    V_BFI_B32(330), V_FMA_F32(331), V_MIN3_F32(337), V_MAX3_F32(340), V_MED3_F32(343).
```

- [ ] **Step 2: Build `orbis_gpu_tests` and verify it fails (missing `gcn_isa_hlsl.h`)**

Run: `cmake --build build --target orbis_gpu_tests`
Expected: FAIL because `src/gpu/gcn/gcn_isa_hlsl.h` does not exist yet.

- [ ] **Step 3: Create `src/gpu/gcn/gcn_isa_hlsl.h` implementing `GcnIsa` decoders & HLSL helpers, and update `CMakeLists.txt` to add `orbis_gpu_tests` (built under `ORBIS_BUILD_TESTS` ON by default)**

Implement the exact Sea Islands GCN encodings for `SOP2`, `SOPK`, `VOP3` (3-src and integer/cube ops), and `gcn_tbuf_load`.

- [ ] **Step 4: Build and run `orbis_gpu_tests.exe`**

Run: `powershell -NoProfile -ExecutionPolicy Bypass -File .\build.ps1 && .\build\orbis_gpu_tests.exe`
Expected: PASS (exit 0, all Task 1 assertions pass, 0 compiler warnings).

- [ ] **Step 5: Commit Task 1**

```bash
git add CMakeLists.txt src/gpu/gcn/gcn_isa_hlsl.h tests/gpu_pipeline_tests.cpp
git commit -m "gpu(gcn): add shared Sea Islands ISA HLSL helpers and unit test harness"
```

---

### Task 2: Fix GCN Vertex Shader Translator (`gcn_vs_translator`)

**Files:**
- Modify: `src/gpu/gcn/gcn_vs_translator.h`
- Modify: `src/gpu/gcn/gcn_vs_translator.cpp`
- Modify: `src/gpu/gnm.cpp` (pass `vgpr_comp_cnt` from `SH_SPI_SHADER_PGM_RSRC1_VS` into `GcnVsConfig`)
- Modify: `tests/gpu_pipeline_tests.cpp`

**Interfaces:**
- Consumes: `Kernel::GcnIsa::decode_sop2_scalar`, `decode_sopk_scalar`, `vop3_3src_hlsl`, `tbuf_load_hlsl_helper` from `src/gpu/gcn/gcn_isa_hlsl.h`.
- Produces in `src/gpu/gcn/gcn_vs_translator.h`:
  - `static constexpr uint32_t GCN_VS_MAX_SLOTS = 4096;`
  - `GcnVsConfig::vgpr_comp_cnt` (`uint32_t`, default `0`) and `GcnVsConfig::base_vertex` / `start_instance` support (via `cbuffer` or `user_data`/reg)
  - `struct GcnVsTexBinding { int ts_slot[8]; int ss_slot[4]; bool is_load; uint8_t dim; };` and `std::vector<GcnVsTexBinding> GcnVsProgram::tex;`

- [ ] **Step 1: Add failing unit tests in `tests/gpu_pipeline_tests.cpp` assembling GCN VS machine code buffers**
  - Test 1 (`vs_vop3_sop2_sopk`): Assemble a VS using `V_MAD_F32` (`0x141`), `V_MAD_U32_U24` (`0x143`), `V_BFE_U32` (`0x148`), `V_FMA_F32` (`0x14B`), `S_MUL_I32` (`38`), `S_SUB_U32` (`1`), `S_OR_B64` (`17`), `S_MULK_I32` (`16`), `S_ADDK_I32` (`15`), `EXP pos0`, `S_ENDPGM`; assert `prog->ok == true`, `slots` scalar eval produces exact 64-bit `OR` upper dword & `MULK`/`ADDK`/`MUL_I32`/`SUB_U32` values, and HLSL does NOT emit `uint *` for `V_MAD_LEGACY_F32` or `min3` for `CUBEID`.
  - Test 2 (`vs_slots_over_512`): Assemble a VS with > 520 scalar writes; assert `prog->ok == true` and `cbuffer GcnVsCB` declares `uint4 S[1024]`.
  - Test 3 (`vs_mimg_and_vgpr_comp_cnt`): Assemble a VS with `IMAGE_SAMPLE_L` (`MIMG`) and `vgpr_comp_cnt = 2`; assert `prog->ok == true`, `prog->tex.size() == 1`, and `VSMain` maps `v0 = vid`, `v1`/`v2` per `vgpr_comp_cnt`.
  - Test 4 (`vs_readfirstlane_and_loops`): Assemble a VS with `V_READFIRSTLANE_B32` (`VOP1 op=2` / `VOP3` encoding), `S_GETPC_B64` (`SOP1 op=31`), `S_CBRANCH_EXECZ/NZ` structured loop, and `MUBUF` `BUFFER_LOAD_UBYTE/USHORT`; assert `prog->ok == true`.

- [ ] **Step 2: Run `orbis_gpu_tests` to verify the new VS tests fail**

Run: `powershell -NoProfile -ExecutionPolicy Bypass -File .\build.ps1 && .\build\orbis_gpu_tests.exe`
Expected: FAIL on the new VS tests.

- [ ] **Step 3: Update `gcn_vs_translator.h`, `gcn_vs_translator.cpp`, and `gnm.cpp` (`vcfg.vgpr_comp_cnt`)**
  - Bump `GCN_VS_MAX_SLOTS` to `4096` and emit `uint4 S[1024]`.
  - Replace broken `SOP2`, `SOPK`, `VOP3`, and `gcn_tbuf_load` paths with `GcnIsa` helpers; fix `svec_sgpr` `SOP2` opcode check (`1`/`3` sub, `38` mul).
  - Add `MIMG` (`IMAGE_LOAD`, `IMAGE_SAMPLE_L` / `LZ`) in VS, `S_GETPC_B64` (`SOP1 op=31`), `V_READFIRSTLANE_B32` (`VOP1 op=2`), `MUBUF` byte/short loads (`op=8..11` / `16..19` per SI ISA), and `S_CBRANCH_EXECZ/NZ` structured `for` loops (mirroring `gcn_ps_translator.cpp`).
  - Pass `vgpr_comp_cnt = m_state.sh_regs[SH_SPI_SHADER_PGM_RSRC1_VS] & 0x3U` (Wait: bits `27:26` or `21:20`? Verify exact `SPI_SHADER_PGM_RSRC1_VS.VGPR_COMP_CNT` bits `[27:26]` in AMD SI/CI ISA! Note in `VSMain`: `v0 = vid`, `v1 = (vgpr_comp_cnt >= 1) ? iid : 0u`, `v2 = (vgpr_comp_cnt >= 2) ? iid : 0u`, `v3 = (vgpr_comp_cnt >= 3) ? iid : 0u`).

- [ ] **Step 4: Build & run `orbis_gpu_tests.exe`**

Run: `powershell -NoProfile -ExecutionPolicy Bypass -File .\build.ps1 && .\build\orbis_gpu_tests.exe`
Expected: PASS (all VS + ISA tests pass, 0 compiler warnings).

- [ ] **Step 5: Commit Task 2**

```bash
git add src/gpu/gcn/gcn_vs_translator.h src/gpu/gcn/gcn_vs_translator.cpp src/gpu/gnm.cpp tests/gpu_pipeline_tests.cpp
git commit -m "gpu(vs): fix VOP3/SOP2/SOPK ISA bugs, bump slots to 4096, add MIMG/MUBUF/loops"
```

---

### Task 3: Upgrade GCN Pixel Shader Translator (`gcn_ps_translator`)

**Files:**
- Modify: `src/gpu/gcn/gcn_ps_translator.h`
- Modify: `src/gpu/gcn/gcn_ps_translator.cpp`
- Modify: `src/gpu/gnm.cpp` (pass `ps_input_ena` into `GcnPsConfig`)
- Modify: `tests/gpu_pipeline_tests.cpp`

**Interfaces:**
- Consumes: `Kernel::GcnIsa::decode_sop2_scalar`, `decode_sopk_scalar`, `vop3_3src_hlsl`, `tbuf_load_hlsl_helper`.
- Produces in `src/gpu/gcn/gcn_ps_translator.h`:
  - `static constexpr uint32_t GCN_PS_MAX_SLOTS = 4096;`
  - `static constexpr uint32_t GCN_PS_MAX_TEX = 16;`
  - `static constexpr uint32_t GCN_PS_MAX_BUFS = 8;`
  - `GcnPsConfig::input_ena` (`uint32_t`, from `CTX_SPI_PS_INPUT_ENA`)
  - `enum class GcnTexDim : uint8_t { Tex2D = 0, Tex2DArray = 1, TexCube = 2, Tex3D = 3, Tex1D = 4 };`
  - `GcnPsTexBinding::dim` (`GcnTexDim`, detected from `T#[3]` `TYPE` bits `[31:28]` during scalar eval or `da` flag!)
  - `struct GcnPsBufBinding { int ts_slot[4]; };` and `std::vector<GcnPsBufBinding> GcnPsProgram::bufs;`

- [ ] **Step 1: Add failing unit tests in `tests/gpu_pipeline_tests.cpp` for PS translator**
  - Test 1 (`ps_slots_and_sopk_scc`): PS with `SOPK` `S_CMPK_EQ_I32` controlling `S_CBRANCH_SCC1`, plus > 520 scalar slots -> `prog->ok == true`, `uint4 S[1024]`.
  - Test 2 (`ps_mubuf_buffer_load`): PS with `S_BUFFER_LOAD` + `MUBUF` `BUFFER_LOAD_DWORDX4` (`enc6 == 0x38`) -> `prog->ok == true`, `prog->bufs.size() == 1`, emits `ByteAddressBuffer PB0`.
  - Test 3 (`ps_tex_dims_and_16_tex`): PS sampling `TextureCube` (`T# TYPE=13`), `Texture3D` (`T# TYPE=10`), `Texture2DArray` (`da=1` / `TYPE=12`), and 10 distinct textures (`> 8`) -> `prog->ok == true`, emits `TextureCube`, `Texture3D`, `Texture2DArray`, and `T0..T9`.
  - Test 4 (`ps_front_face_and_vpos`): PS with `input_ena` having `FRONT_FACE_ENA` (bit 9) and `POS_X_FLOAT_ENA` (bit 4) -> emits `bool front_face : SV_IsFrontFace` and initializes the matching VGPRs.

- [ ] **Step 2: Run `orbis_gpu_tests` to verify the new PS tests fail**

Run: `powershell -NoProfile -ExecutionPolicy Bypass -File .\build.ps1 && .\build\orbis_gpu_tests.exe`
Expected: FAIL on the new PS tests.

- [ ] **Step 3: Update `gcn_ps_translator.h`, `gcn_ps_translator.cpp`, and `gnm.cpp` (`cfg.input_ena`)**
  - Bump `GCN_PS_MAX_SLOTS = 4096` and `GCN_PS_MAX_TEX = 16`, add `GCN_PS_MAX_BUFS = 8`.
  - Reuse `GcnIsa` helpers for `SOP2`, `SOPK` (fixing `w.scc` update for `op 3..14`!), and `VOP3`.
  - Add `MUBUF` / `MTBUF` read support (`ByteAddressBuffer PB0..PB7 : register(t16..t23)` or unified table `t16..t23` so PS textures stay `t0..t15`).
  - Detect `GcnTexDim` from `T#[3]` `TYPE` field (`(t3 >> 28) & 0xFU`: `8=1D`, `9=2D`, `10=3D`, `12=2DArray`, `13=Cube`, `14=CubeArray` mapped to `2DArray` or `TextureCubeArray`) during `MIMG` evaluation, falling back to `da ? Tex2DArray : Tex2D`, and include `tex_dims` in `hash`/`prog.key`!
  - Fix `MIMG` coordinate assembly for `TexCube` (`float3(u, v, slice_or_z)`) and `Tex3D` (`float3(u, v, z)` / `int4` for `Load`).
  - Map `SPI_PS_INPUT_ENA` (`POS_X/Y/Z/W_FLOAT` -> `IN.pos`, `FRONT_FACE_ENA` -> `front_face ? 1u : 0u`) in `PSMain` prologue VGPR initialization, and compute `bary_vgprs` accurately instead of hardcoding `v0/v1`!

- [ ] **Step 4: Build & run `orbis_gpu_tests.exe`**

Run: `powershell -NoProfile -ExecutionPolicy Bypass -File .\build.ps1 && .\build\orbis_gpu_tests.exe`
Expected: PASS (all PS + VS + ISA tests pass, 0 warnings).

- [ ] **Step 5: Commit Task 3**

```bash
git add src/gpu/gcn/gcn_ps_translator.h src/gpu/gcn/gcn_ps_translator.cpp src/gpu/gnm.cpp tests/gpu_pipeline_tests.cpp
git commit -m "gpu(ps): add MUBUF buffer reads, 16 textures, Cube/3D/Array dims, FrontFace, 4096 slots"
```

---

### Task 4: Native Multi-Mip BCn/BC6H, HDR Formats, Cube/3D/Array Textures (`gcn_vm` + `d3d12_backend`)

**Files:**
- Modify: `src/gpu/gcn/gcn_vm.h`
- Modify: `src/gpu/gcn/gcn_vm.cpp`
- Modify: `src/gpu/backends/d3d12_backend.cpp`
- Modify: `tests/gpu_pipeline_tests.cpp`

**Interfaces:**
- Produces in `src/gpu/gcn/gcn_vm.h`:
  - `struct UntiledSubresource { uint32_t w, h, row_pitch; std::vector<uint8_t> data; };`
  - `static bool untile_texture_native(const uint32_t tsharp[8], uint32_t& out_dxgi_fmt, uint32_t& out_type, uint32_t& out_depth_or_slices, uint32_t& out_mip_count, std::vector<UntiledSubresource>& out_subs);` (or keep `untile_bc_texture` and extend it cleanly for multi-mip + `BC6H` + native HDR untiling!)

- [ ] **Step 1: Add failing unit tests in `tests/gpu_pipeline_tests.cpp` for `GcnVm` untiling**
  - Test 1 (`untile_bc6h_and_mips`): Construct synthetic linear/micro-tiled `T#` for `BC6H` (`dfmt = 40`, `nfmt = 7` UF16 / `6` SF16) and a 2-mip `BC1` texture (`LAST_LEVEL = 1` in `ts[3]`); verify `untile_texture_native` returns `DXGI_FORMAT_BC6H_UF16`, `mip_count == 2` for the 2-mip `BC1`, and exact subresource byte sizes.
  - Test 2 (`untile_cube_and_3d`): Construct synthetic linear `T#` with `TYPE = 13` (`Cube`, 6 faces) and `TYPE = 10` (`3D`, `depth = 4`); verify `out_type` and `out_subs.size() == 6 * mips` / `depth = 4`.
  - Test 3 (`untile_hdr_native`): Construct synthetic `R16G16B16A16_FLOAT` (`dfmt = 12, nfmt = 7`) and `R11G11B10_FLOAT` (`dfmt = 8, nfmt = 7`) `T#`; verify `untile_texture_native` preserves raw 16F/11-11-10 bits without 8-bit quantization.

- [ ] **Step 2: Run `orbis_gpu_tests` to verify the untiling tests fail**

Run: `powershell -NoProfile -ExecutionPolicy Bypass -File .\build.ps1 && .\build\orbis_gpu_tests.exe`
Expected: FAIL on new untiling tests.

- [ ] **Step 3: Implement `untile_texture_native` in `gcn_vm.cpp` and upgrade `Tex12` / `create_tex` / `resolve_tsharp` / `DepthBuf` in `d3d12_backend.cpp`**
  - Implement PS4 mipmap offset / aligned mip dimensions (`max(1, w >> m)`, padded to power-of-2 / tile alignment per GCN addrlib rules for `BASE_LEVEL..LAST_LEVEL`) and slice stride for `Cube` (`6` slices), `2DArray` (`(ts[4] & 0x1FFF) + 1`), and `3D`.
  - Add native DXGI mapping for `BC6H_UF16/SF16` and uncompressed HDR formats (`R16G16B16A16_FLOAT`, `R16G16_FLOAT`, `R16_FLOAT`, `R32G32B32A32_FLOAT`, `R32G32_FLOAT`, `R32_FLOAT`, `R11G11B10_FLOAT`, `R10G10B10A2_UNORM`).
  - Update `D3D12Backend::Impl::create_tex_ex` & `resolve_tsharp` to create `TEXTURE2D`, `TEXTURE2DARRAY`, `TEXTURECUBE`, `TEXTURE3D` with exact `DepthOrArraySize`, `MipLevels`, and matching `D3D12_SHADER_RESOURCE_VIEW_DESC` (`SRV_DIMENSION_TEXTURE2D / TEXTURE2DARRAY / TEXTURECUBE / TEXTURE3D`), and store `type`, `depth`, `mips` in `CachedTex`.
  - Also update `set_depth_target` in `d3d12_backend.cpp` so if `db_z_base` is reused at smaller dimensions than `db.w, db.h` (when `w + 64U < db.w || h + 64U < db.h`), `db` is recreated at `(w, h)` so `snapshot_depth` returns exact dimensions.

- [ ] **Step 4: Build & run `orbis_gpu_tests.exe`**

Run: `powershell -NoProfile -ExecutionPolicy Bypass -File .\build.ps1 && .\build\orbis_gpu_tests.exe`
Expected: PASS (all untiling + translator tests pass, 0 warnings).

- [ ] **Step 5: Commit Task 4**

```bash
git add src/gpu/gcn/gcn_vm.h src/gpu/gcn/gcn_vm.cpp src/gpu/backends/d3d12_backend.cpp tests/gpu_pipeline_tests.cpp
git commit -m "gpu(tex): add native multi-mip BCn/BC6H, HDR formats, Cube/3D/Array SRVs"
```

---

### Task 5: Full D3D12 Pipeline States & GPU Geometry Submission (`gnm` + `render_backend` + `d3d12_backend`)

**Files:**
- Modify: `src/gpu/gnm.h`
- Modify: `src/gpu/gnm.cpp`
- Modify: `src/gpu/render_backend.h`
- Modify: `src/gpu/backends/d3d12_backend.cpp`
- Modify: `tests/gpu_pipeline_tests.cpp`

**Interfaces:**
- Produces in `src/gpu/gnm.h`:
  - Context reg enums: `CTX_CB_BLEND_RED = 0x105`, `CTX_CB_BLEND_GREEN = 0x106`, `CTX_CB_BLEND_BLUE = 0x107`, `CTX_CB_BLEND_ALPHA = 0x108`, `CTX_PA_CL_CLIP_CNTL = 0x204`, `CTX_PA_SU_POLY_OFFSET_DB_FMT_CNTL = 0x2DE`, `CTX_PA_SU_POLY_OFFSET_CLAMP = 0x2DF`, `CTX_PA_SU_POLY_OFFSET_FRONT_SCALE = 0x2E0`, `CTX_PA_SU_POLY_OFFSET_FRONT_OFFSET = 0x2E1` (verify exact Sea Islands context register offsets `(addr - 0x28000)/4` in `gnm.cpp`!).
  - `GpuState::GpuState()` sets `context_regs[CTX_CB_TARGET_MASK] = 0xFFFFFFFFU;` (all 8 RTs enabled by default, matching hardware reset!).
- Produces in `src/gpu/render_backend.h` (`GcnDrawParams`):
  - `uint32_t tsharp[16][8]{}; uint32_t ssharp[16][4]{};` (expanded from `8` to `16`)
  - `uint32_t ps_bufs[8][4]{}; uint32_t num_ps_bufs = 0;`
  - `uint32_t cb_blend_control[8]{};` (per-MRT blend controls `0..7`), `uint32_t cb_target_mask = 0xFFFFFFFFu;`, `uint32_t cb_shader_mask = 0xFFFFFFFFu;`
  - `float blend_factor[4] = {1.0f, 1.0f, 1.0f, 1.0f};`
  - `bool depth_clip_enable = true;`, `float depth_bias_clamp = 0.0f;`, `float slope_scaled_depth_bias = 0.0f;`, `int32_t depth_bias = 0;`
  - `float vp_min_depth = 0.0f, vp_max_depth = 1.0f;`
  - `uint32_t ps_input_ena = 0;`

- [ ] **Step 1: Add unit tests in `tests/gpu_pipeline_tests.cpp` for `PRIM_RECTLIST` / `QUADLIST` index synthesis, `PA_SC_VPORT_Z` min/max depth extraction, and `PsoKey` layout/independent blend**
  - Verify `GcnRectQuad` helper converts `PRIM_RECTLIST` (`17`, 3 verts per rect) and `PRIM_QUADLIST` (`19`, 4 verts per quad) into valid triangle indices/vertices and handles `vp_min_depth`/`vp_max_depth` (`zoff - |zscale|`, `zoff + |zscale|`).

- [ ] **Step 2: Implement hardware register wiring & root signature expansion (`D3D12Backend`)**
  - Verify exact SI context register offsets for `CB_BLEND_RED..ALPHA` (`0x28414..0x28420` -> `0x105..0x108`), `PA_CL_CLIP_CNTL` (`0x28810` -> `0x204`), `PA_SU_POLY_OFFSET_DB_FMT_CNTL` (`0x28B78` -> `0x2DE`), `CLAMP` (`0x28B7C` -> `0x2DF`), `FRONT_SCALE` (`0x28B80` -> `0x2E0`), `FRONT_OFFSET` (`0x28B84` -> `0x2E1`).
  - Expand `D3D12Backend` root signature & `kTableSize` to `16` for PS textures (`t0..t15`, `s0..s15`) plus a PS `VB`/`PB` table (`t16..t23` via `kBufTableSize = 8`) and VS textures (`t24..t31` or separate SRV range for VS `VB0..VB7` + `VT0..VT7`). Update `kSrvRingPerFrame` proportionally (`>= 4096 * 4`).
  - Update `PsoKey` (with `static_assert` verifying zero implicit padding) to include per-MRT blend (`8` RTs, `IndependentBlendEnable = TRUE` when MRT 1..7 differ from RT0), `cb_target_mask & cb_shader_mask`, `depth_clip_enable`, `depth_bias`, `slope_scaled_depth_bias`, `depth_bias_clamp`, and `front_ccw` even when `cull == NONE`.
  - Pass `blend_factor` (`CB_BLEND_RED..ALPHA`), `vp.MinDepth` / `vp.MaxDepth` (`zoff - |zscale|`, `zoff + |zscale|` clamped `[0,1]`).

- [ ] **Step 3: Restructure `exec_draw_index` in `gnm.cpp` for `PRIM_RECTLIST` & GPU VS submission**
  - Keep early skip ONLY for `prim == 17 && index_count == 3 && !tsharp_ptr && cb_mode >= 2` (`CB_ELIMINATE_FAST_CLEAR` / `CB_RESOLVE` / `CB_DECOMPRESS` / `CB_FMASK_DECOMPRESS`).
  - Move `set_render_targets` / `set_depth_target` BEFORE `draw_gcn_gpu_vs`, and enable `draw_gcn_gpu_vs` for `PRIM_TRILIST`, `PRIM_TRISTRIP`, `PRIM_TRIFAN`, `PRIM_QUADLIST` (`19`), `PRIM_QUADSTRIP` (`20`), `PRIM_POLYGON` (`21`), AND `PRIM_RECTLIST` (`17`, synthesizing the 4th vertex / triangle pair on GPU VS via a small `rectlist` quad-expansion vertex wrapper or vertex buffer upload when `prim == 17`).
  - For `PRIM_TRILIST` (`4`) with `base_vtx == 0`: upload raw 16-bit (`DXGI_FORMAT_R16_UINT`) or 32-bit (`DXGI_FORMAT_R32_UINT`) index buffers directly instead of rebuilding `s_gpu_idx` per triangle on CPU.
  - Keep the old `!tsharp_ptr` `clear()` / drop heuristic strictly as fallback ONLY when `draw_gcn_gpu_vs` and `draw_gcn` fail!

- [ ] **Step 4: Build (`.\build.ps1`) & run `orbis_gpu_tests.exe`**

Run: `powershell -NoProfile -ExecutionPolicy Bypass -File .\build.ps1 && .\build\orbis_gpu_tests.exe`
Expected: PASS (0 warnings, 0 errors, all unit tests pass).

- [ ] **Step 5: Commit Task 5**

```bash
git add src/gpu/gnm.h src/gpu/gnm.cpp src/gpu/render_backend.h src/gpu/backends/d3d12_backend.cpp tests/gpu_pipeline_tests.cpp
git commit -m "gpu(d3d12,gnm): add per-MRT blend, depth bias, clip/vport Z, GPU RECTLIST and 16-tex SRV tables"
```

---

### Task 6: Multi-Title Live Verification (`ORBIS_D3D12_DEBUG=1`) & Project Binary Delivery

**Files:**
- No code changes unless live testing reveals a specific pipeline bug (fix generically in the pipeline if any `GCN_*_FAIL` or `D3D12_IQ` error appears).

- [ ] **Step 1: Verify 2D/control regressions (`2048` and `Celeste` Prologue `frame_2950`)**

Run both with `ORBIS_D3D12_DEBUG=1`, `ORBIS_DUMP_FRAME`, and check:
- `2048` renders cleanly (`0` `D3D12_IQ` errors).
- `Celeste` (`frame_2950.bmp`) renders full-screen Prologue with `0` `D3D12_IQ` errors and `0` `ps_fail`.

- [ ] **Step 2: Verify 3D `RomJeu` titles (`Soul Hackers 2`, `Gravity Rush 2`, `Persona 4 Dancing`, `Catherine`, `Q.U.B.E. 2`, `P.T.`)**

Run each available 3D title for ~15–20s with `ORBIS_GCN_DEBUG=1` + `ORBIS_D3D12_DEBUG=1` + `ORBIS_DUMP_FRAME`, and inspect:
- `RENDER_STATS` (`ps_fail == 0`, `vs` GPU ratio vs fallback, `0` crashes).
- `[D3D12_IQ]` error count (`0` D3D12 validation errors).
- Visual check of dumped BMP frames via `read_file` to confirm 3D geometry, textures, shadows, and lighting render cleanly.

- [ ] **Step 3: Fix any generic pipeline issues surfaced during live multi-title verification (if any), re-run `.\build.ps1` + `orbis_gpu_tests.exe`, and copy final `orbis_emu.exe` to `E:\Antigravity\EmulateurPs4\build\orbis_emu.exe`**

Run:
```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File .\build.ps1
.\build\orbis_gpu_tests.exe
Copy-Item -Force ".\build\orbis_emu.exe" "E:\Antigravity\EmulateurPs4\build\orbis_emu.exe"
```
Expected: `exit 0`, all unit tests pass, `E:\Antigravity\EmulateurPs4\build\orbis_emu.exe` updated.
