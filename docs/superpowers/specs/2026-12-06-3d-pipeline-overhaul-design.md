# Refonte complète du pipeline 3D (Approche A : HLSL + Direct3D 12)

**Date** : 2026-12-06  
**Branche** : `update_main_branch`  
**Portée** : `src/gpu/gnm.h`, `src/gpu/gnm.cpp`, `src/gpu/render_backend.h`, `src/gpu/backends/d3d12_backend.cpp`, `src/gpu/gcn/gcn_vs_translator.*`, `src/gpu/gcn/gcn_ps_translator.*`, `src/gpu/gcn/gcn_cs_translator.*`, `src/gpu/gcn/gcn_vm.*`.

---

## 1. Intention & Objectif

Rendre le pipeline graphique 3D (**PM4/Gnm → Traducteurs GCN VS/PS/CS → Direct3D 12**) complet, exact et performant de bout en bout, sans contournement par jeu.  
Un titre 3D ne doit plus retomber sur la VM CPU par manque d'opcodes, perdre ses ombres/textures/cubemaps/HDR, ou subir des erreurs de géométrie/blending/profondeur.

### Objectifs
1. **Exactitude ISA GCN (VS, PS, CS)** : corriger les décodages faux, lever les plafonds de slots/buffers, couvrir les instructions et lectures buffers manquantes dans VS et PS.
2. **Ressources & Textures D3D12 fidèles au matériel PS4** : supporter Cubemaps, `Texture2DArray`, `Texture3D`, chaînes de mipmaps BCn natives (`BC1..BC5`, `BC6H`, `BC7`), formats HDR natifs (`R16G16B16A16_FLOAT`, `R11G11B10_FLOAT`, `R32G32B32A32_FLOAT`, etc.) sans perte 8 bits, et `T#` multiples (> 8 textures).
3. **États rasterizer, blend, depth/stencil et géométrie GPU** : câbler les registres PS4 manquants (`CB_BLEND0..7`, `CB_TARGET_MASK`, `CB_BLEND_RGBA`, `PA_CL_CLIP_CNTL`, `PA_SU_POLY_OFFSET_*`, `PA_SC_VPORT_ZSCALE/ZOFFSET`, `FRONT_FACE`), exécuter `RECTLIST` et le maximum de primitives via le GPU VS, et réduire les reconstructions CPU d'index buffers.

### Hors périmètre (Non-goals)
- Pas de réécriture vers un compilateur SPIR-V / DXIL (Approche B écartée).
- Pas de Geometry Shaders (GS) ni Tessellation matérielle (HS/DS) dans cette refonte (hors besoin avéré).
- Pas de hacks spécifiques à un titre (`CUSA*`) dans le renderer.

---

## 2. Approches considérées

- **Approche A (Retenue)** : Durcir et compléter de façon systématique les traducteurs GCN→HLSL (`vs_5_0`, `ps_5_0`, `cs_5_0`) et `D3D12Backend` par chantiers incrémentaux testables. Garantit zéro régression sur la 2D/3D déjà fonctionnelle.
- **Approche B (Écartée)** : Remplacer les traducteurs HLSL par un front-end IR vers DXIL/SPIR-V. Trop coûteux et risqué pour l'existant.

---

## 3. Architecture & Chantiers

### Chantier 1 — Exactitude & Couverture des traducteurs GCN (VS / PS / CS)
1. **Correction des bugs ISA dans `gcn_vs_translator.cpp`** :
   - Aligner tous les opcodes `VOP3` (`0x140..0x171`) sur l'ISA GCN Sea Islands réelle (comme `gcn_ps_translator.cpp`) : `V_MAD_LEGACY_F32`, `V_MAD_F32`, `V_MAD_I32_I24`, `V_MAD_U32_U24`, `V_CUBEID/SC/TC/MA_F32`, `V_BFE_U32/I32`, `V_BFI_B32`, `V_FMA_F32`, `V_MIN3/MAX3/MED3`, `V_ALIGNBYTE_B32`, `V_MUL_LO_U32/I32`, `V_MUL_HI_U32/I32`.
   - Corriger les opérations `SOP2` 64 bits (dword haut du résultat pour `S_OR_B64`, `S_XOR_B64`, `S_ANDN2_B64`, `S_ORN2_B64`, `S_NAND_B64`, `S_NOR_B64`, `S_XNOR_B64`, `S_CSELECT_B64`, `S_LSHL/LSHR_B64`).
   - Passer `GCN_VS_MAX_SLOTS` et `GCN_PS_MAX_SLOTS` de `512` à `4096` (`uint4 S[1024]`, aligné sur `GCN_CS_MAX_SLOTS`).
   - Corriger l'assignation des VGPR système dans `VSMain` selon `SPI_SHADER_PGM_RSRC1_VS` (`VGPR_COMP_CNT`) : `v0 = vid`, `v1/v2` selon l'ABI GCN VS (et `BaseVertex` / `StartInstance` depuis `VGT_INDX_OFFSET` / user data si nécessaire).
2. **MUBUF / MTBUF & MIMG complets dans VS et PS** :
   - **VS** : supporter `BUFFER_LOAD_UBYTE/SBYTE/USHORT/SSHORT`, `BUFFER_LOAD_FORMAT_*` supplémentaires (`10_10_10_2`, `11_11_10_FLOAT`, `R16G16B16A16_*`, `R8G8_*`, `R32_*`), `MIMG` (`IMAGE_LOAD` / `IMAGE_SAMPLE_L` pour vertex textures / displacement), `S_GETPC_B64`, `V_READFIRSTLANE_B32`, et les boucles `S_CBRANCH_EXECZ/NZ` / `VCCZ/NZ`.
   - **PS** : ajouter le support `MUBUF` / `MTBUF` en lecture (`ByteAddressBuffer VB0..VB7` en `t8..t15` ou table dédiée) pour éliminer les échecs `"lecture/ecriture buffer vectorielle"` sur les shaders PBR/deferred modernes ; porter `GCN_PS_MAX_TEX` à `16` si nécessaire (ou table SRV étendue).
   - **PS `SV_IsFrontFace` & `VPOS` / `SPI_PS_INPUT_ENA`** : exposer `SV_IsFrontFace` lorsque `FRONT_FACE_ENA` est actif dans `SPI_PS_INPUT_ENA`, et mapper proprement les champs `PERSP_SAMPLE/CENTER/CENTROID`, `LINEAR_*`, `POS_X/Y/Z/W_FLOAT` dans les VGPR initiaux du PS.
   - **Factorisation** : partager les tables d'opcodes `VOP1`/`VOP2`/`VOPC`/`VOP3` communes dans un helper `gcn_isa_hlsl.h` pour éviter toute dérive future entre VS, PS et CS.

### Chantier 2 — Textures, Mipmaps, Cubemaps, 3D & Formats HDR (`gcn_vm` + `d3d12_backend`)
1. **Types de textures complets dans `resolve_tsharp` & `gcn_ps_translator`** :
   - Lire le champ `TYPE` du `T#` (`(ts[3] >> 28) & 0xFU`) : `2D` (`9`), `3D` (`10`), `CUBE` (`13`), `2D_ARRAY` (`12`), `1D` (`8`).
   - Créer les ressources D3D12 correspondantes (`Texture2D`, `Texture2DArray`, `TextureCube` / `TextureCubeArray`, `Texture3D`) avec le bon `DepthOrArraySize` (`(ts[4] & 0x1FFFU) + 1U` pour array/3D, `6` pour Cube) et la bonne `D3D12_SRV_DIMENSION_*`.
   - Aligner les déclarations HLSL de `gcn_ps_translator.cpp` (`TextureCube`, `Texture3D`, `Texture2DArray`, `Texture2D`) avec `T# TYPE` et `da` (`is_cube`, `is_3d`, `is_array`), et corriger le calcul de coordonnées `gcn_cubesc/tc/id/ma` ou `Sample(..., float3(dir))` pour Cubemap / 3D.
2. **Mipmaps natifs & Formats HDR natifs** :
   - Étendre `GcnVm::untile_bc_texture` pour supporter `BC6H` (`dfmt == 40`, `UF16`/`SF16` → `DXGI_FORMAT_BC6H_UF16` / `SF16`) et le détuilage multi-mips (`BASE_LEVEL .. LAST_LEVEL` depuis `ts[3]`) en respectant le padding PS4 par niveau de mip.
   - Ajouter un chemin direct d'untiling sans downgrade 8 bits pour les textures HDR/float non compressées : `R16G16B16A16_FLOAT`, `R16G16_FLOAT`, `R16_FLOAT`, `R32G32B32A32_FLOAT`, `R32G32_FLOAT`, `R32_FLOAT`, `R11G11B10_FLOAT`, `R10G10B10A2_UNORM`.
3. **Cache & invalidation** :
   - Inclure le format, `mip_count`, `array_size`/`depth` et `type` dans `CachedTex` pour éviter tout faux hit de cache si une adresse est réutilisée.
   - Gérer les snapshots de `DepthBuf` à la bonne taille (`w, h` mis à jour si le `db_z_base` est réalloué plus petit avec des dimensions différentes).

### Chantier 3 — États D3D12 complets & Soumission Géométrique (`gnm` + `d3d12_backend`)
1. **Blend indépendant par MRT & Blend Factor** :
   - Étendre `PsoKey` pour stocker les 8 `RenderTargetBlend` (`CB_BLEND0..7_CONTROL`), `CB_TARGET_MASK` (`4 bits × 8 RT`) et `CB_SHADER_MASK` (`4 bits × 8 RT`).
   - Activer `IndependentBlendEnable = TRUE` dans `get_pso` lorsque les MRT 1..7 diffèrent de RT0.
   - Lire `CTX_CB_BLEND_RED/GREEN/BLUE/ALPHA` (`0x105..0x108`) et les passer via `OMSetBlendFactor` au lieu de `{1,1,1,1}`.
2. **Rasterizer, Clip & Viewport complets** :
   - Câbler `PA_CL_CLIP_CNTL` (`DX_CLIP_SPACE_DEF`, `ZCLIP_NEAR_DISABLE`/`ZCLIP_FAR_DISABLE` → `DepthClipEnable`).
   - Câbler `PA_SU_POLY_OFFSET_DB_FMT_CNTL` / `PA_SU_POLY_OFFSET_CLAMP` / `FRONT_SCALE` / `FRONT_OFFSET` pour les ombres (`DepthBias`, `SlopeScaledDepthBias`, `DepthBiasClamp`).
   - Câbler `PA_SC_VPORT_ZSCALE_0` / `ZOFFSET_0` vers `vp.MinDepth` / `vp.MaxDepth` (gère aussi correctement les projections Reversed-Z / demi-plages).
   - Câbler `PA_SU_SC_MODE_CNTL` (`POLY_MODE` wireframe/point si demandé, `PROVOKING_VTX_LAST`, `FACE` front-ccw même sans culling pour `SV_IsFrontFace`).
3. **Soumission GPU de `RECTLIST` & Index Buffers** :
   - Gérer `PRIM_RECTLIST` (`17`) et `QUADLIST` (`19`) sur le chemin `draw_gcn_gpu_vs` (via expansion d'index en triangle list `0,1,2, 1,3,2` pour `QUADLIST` / synthèse du 4e sommet ou passe dédiée pour `RECTLIST`).
   - **Règle validée pour `PRIM_RECTLIST`** : ne conserver le skip matériel anticipé que pour `cb_mode >= 2` (`CB_ELIMINATE_FAST_CLEAR` / `CB_RESOLVE` / `CB_DECOMPRESS` / `CB_FMASK_DECOMPRESS`). Tous les autres `PRIM_RECTLIST` (y compris `index_count == 3` sans `tsharp_ptr`, clears colorés, éclairage différé, fondus et passes depth-only `CB_DISABLE`) passent d'abord par `draw_gcn_gpu_vs` + PS GPU ; l'ancienne heuristique `clear()`/drop ne sert que de repli si la traduction VS ou PS échoue.
   - Pour `PRIM_TRILIST` (`4`) indexé 16 bits ou 32 bits, uploader directement le buffer d'indices brut sans boucle CPU par triangle quand `base_vtx == 0`, et garder `s_gpu_idx` pour `TRISTRIP`/`TRIFAN`/`base_vtx != 0`.
   - Étendre la table SRV de `D3D12Backend` (`kTableSize = 16` pour PS et VS afin d'accueillir jusqu'à `16` textures PS + `8` buffers VS/PS sans collision de registres).

---

## 4. Décisions laissées à l'implémentation
- Organisation exacte des helpers partagés (`gcn_isa_hlsl.h`) et choix des bornes de cache/anneaux GPU (`kSrvRingPerFrame`, `kUploadRingBytes`) tant que `PsoKey` reste sans padding implicite (`static_assert(sizeof(PsoKey) == ...)`).
- Découpage des commits par chantier (Chantier 1 → build & test ; Chantier 2 → build & test ; Chantier 3 → build & test).

---

## 5. Stratégie de vérification
- **Build sans régression** : `.\build.ps1` (`GNU 16.2.0`, `-Wall -Wextra`, 0 erreur, 0 avertissement) après chaque chantier.
- **Validation multi-titres** (frames + dumps BMP + compteurs `GCN_VS_FAIL` / `GCN_PS_FAIL` / `GCN_CS_FAIL` = 0, `D3D12_IQ` = 0 erreur avec `ORBIS_D3D12_DEBUG=1`) :
  - 2D / contrôle régression : `2048`, `Celeste` (`frame_2950`).
  - 3D représentatifs dans `RomJeu` : `Soul Hackers 2`, `Gravity Rush 2`, `Persona 4 Dancing` / `Persona 3 Dancing`, `Catherine`, `Q.U.B.E. 2`, `Hollow Knight`, `P.T.`.
