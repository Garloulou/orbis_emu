---
titre: Sonic Mania
title_id: CUSA07023
region: US
pkg: UP0177-CUSA07023_00-SONICMANIA000000-A0100-V0101.pkg
statut: 🟢 Boot & Écran Titre 60 FPS OK
priorité: P1
dernière_modif: 2026-11-26
---

# 🦔 Sonic Mania (CUSA07023)

## 📋 Infos ROM

| Champ | Valeur |
|---|---|
| **Title ID** | CUSA07023 |
| **Moteur** | Retro Engine v5 (RSDKv5) |
| **Rendu** | Framebuffer logiciel 512×256 (`RGB565` / `df=16`, tiling linéaire `tile=8`) affiché via quad D3D11 |
| **Statut** | 🟢 Logos, animation d'intro, écran titre (`PRESS ANY BUTTON`) et transition menu à **60 FPS** |

## 🔧 Correctifs appliqués (2026-11-26)
1. **`sceLibcHeapGetTraceInfo` (`src/kernel/syscalls.cpp`)** : remplissage des slots `+0x10` et `+0x18` de la structure `0x20` octets avec des pointeurs valides (`libc.prx+0x64325` écrit à `*rsi = 0` même quand le trace est désactivé).
2. **`sceKernelGetSanitizerNewReplaceExternal` / `MallocReplaceExternal` (`src/kernel/syscalls_sce.cpp`)** : même garde-fou sur la structure `0x20` octets.
3. **DirectMemory < 40 bits (`src/kernel/memory.cpp`)** : lorsque `is_direct && !fixed`, `allocate_aligned` sonde sous `0xF000000000ULL` (`< 40 bits`) pour éviter la troncature des pointeurs GPU 40-bit sur Windows (`0x1b280000000` → `0xb282840000`).
4. **Format texture `RGB565` (`df=16`) + scan `USER_DATA_PS` (`gnm.cpp`, `gcn_vm.cpp`, `d3d11_backend.cpp`)** :
   - Ajout de `df == 16` (`IMG_DATA_FORMAT_5_6_5`) dans `is_supported_tsharp` et décodage `RGB565` + `dst_sel` dans `GcnVm::get_decoded_texture`.
   - Scan des `T#` inline sur `USER_DATA_PS[off..off+7]` (`off=0..8`).
   - Marquage de `df=16` linéaire (`tile=8/31`) comme texture dynamique pour mise à jour chaque frame.
