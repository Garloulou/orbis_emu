# 🐛 Sessions de Debug

## 📋 Template Session

```markdown
### Session YYYY-MM-DD
**Jeu :** 
**Durée :** 
**État :** 

#### Log démarrage
\`\`\`
...
\`\`\`

#### Problèmes identifiés
- 

#### Actions effectuées
- 

#### Prochaines étapes
- 
```

---

## Session 2026-11-25 — Premier build

**Jeu :** —  
**Durée :** ~1h  
**État :** 🔄 Build en cours

### Problème Build : GCC 16 SEH regression

**Erreur :**
```
Error: .seh_handlerdata used outside of .seh_proc block
```

**Contexte :**
- MinGW-W64 GCC 16.2.0 (POSIX/UCRT/SEH)
- Affecte `syscalls.cpp` et `syscalls_sce.cpp`
- Bug connu GCC 16 avec lambdas imbriqués + SEH unwinding

**Tentatives de fix :**
| Fix | Résultat |
|---|---|
| `-fno-asynchronous-unwind-tables` | ❌ Crée `__gxx_personality_v0` undefined |
| `-fno-asynchronous-unwind-tables -fexceptions` | ❌ Même erreur |
| `-O1` | ❌ Même SEH error |
| `-fno-inline` | ❌ Quelques erreurs réduites mais toujours présentes |
| `-fno-exceptions` dans `CMakeLists.txt` | ✅ Build complet réussi sous MinGW GCC 16.2.0 |

---

## Session 2026-11-26 — Persona 4: Dancing All Night (CUSA12811)

**Jeu :** Persona 4: Dancing All Night (Undub, `CUSA12811`)  
**État :** 🟡 Boot, Vidéo H.264 NV12 et menus 2D à 60 FPS ; 3D en cours d'investigation

### Améliorations validées par test
1. **Timing & Input (`60 FPS` 2D/Vidéo)** : `timeBeginPeriod(1)` + cache à 2000 ms dans `poll_physical_gamepad` + hooks de test (`ORBIS_AUTO_PAD`, `ORBIS_DUMP_FRAME`/`ORBIS_DUMP_FRAMES`, `ORBIS_LOG_FRAME`).
2. **`GcnVm` (`src/kernel/gcn_vm.cpp`)** :
   - Fix `VOP1` `V_CVT_U32_F32` (`(f0 > 0.0f) ? static_cast<uint32_t>(f0) : 0U`).
   - Ajout `VOP3` `V_BFE_U32` (328), `V_BFE_I32` (329), `V_BFI_B32` (330) et `VOP2`-in-`VOP3` (`15,16,17,18,21,23,25` : `V_MIN_I32`, `V_MAX_I32`, `V_MIN_U32`, `V_MAX_U32`, `V_LSHR_B32`, `V_ASHR_I32`, `V_LSHL_B32`).
   - Résultat vérifié : le quad post-process `vs=0x10d0090300` est passé de `ndcX=[-1,-1]` à `ndcX=[-1,1], ndcY=[-1,1]`.
3. **UV `RECT_LIST` (`src/kernel/gnm.cpp`)** :
   - Pour `prim == 17` avec `tsharp_ptr != nullptr` et UVs identiques/dégénérés, synthèse `(x/w)*0.5f+0.5f, 0.5f-(y/w)*0.5f`.
   - Résultat vérifié : les passes post-process (`0x10d10c0000`, `0x10d00c0000`, `0x10d4410000`, `0x0`) reçoivent `uv0=(0,0) uv1=(0,2) uv2=(2,0)`.
4. **Masque couleur 4 bits `CB_TARGET_MASK` (`d3d11_backend.h/.cpp`, `gnm.cpp`)** :
   - Remplacement du booléen `color_write_en` par `uint32_t color_write_mask` (`CTX_CB_TARGET_MASK & 0xFU`) + clé `blend_cache` `(cw_mask << 13)`.
   - Résultat vérifié : les passes alpha-only (`cw=0x8`, `b0=0x60010000`) sur `0x1081c08000` préservent le RGB `(249, 54, 238)` au lieu de l'écraser en noir.
5. **Clear Depth sur `TRISTRIP` (`src/kernel/gnm.cpp`)** :
   - Gestion du clear P4D (`prim == 6 && index_count == 3 && !tsharp_ptr`).

### Découvertes & Tests complémentaires (2026-11-26)
- **Fix `CB_ELIMINATE_FAST_CLEAR` (`src/kernel/gnm.cpp`)** :
  - **Cause trouvée** : à la fin des draws sur `0x1081c08000`, P4D envoie un `RECT_LIST` (`prim=17`, `idx=3`, `!tsharp_ptr`) avec `CB_COLOR_CONTROL` en mode `>= 2` (`CB_ELIMINATE_FAST_CLEAR` / `RESOLVE` / `DECOMPRESS`). Notre handler le prenait pour un clear initial et effaçait le RT à `(0,0,0,1)`.
  - **Fix appliqué** : si `!tsharp_ptr && cb_mode >= 2` (`(CTX_CB_COLOR_CONTROL >> 4) & 0x7`), retour immédiat sans `clear()`.
  - **Vérification** : frame 1000 (`Main Menu`, **58 FPS**) et frame 1200 (`Story Mode popup`) rendues proprement sans wipe du RT.
- **Test Sonic Mania (`CUSA07023`)** :
  - PKG extrait (194 Mo) via `PkgTool.exe`.
  - ✅ **Corrigé & fonctionnel à 60 FPS** jusqu'à l'écran titre (`PRESS ANY BUTTON`) et transition menu (fixes : `sceLibcHeapGetTraceInfo`, DirectMemory `< 40 bits`, décodage `RGB565` `df=16` dynamique).
- **Test Odin Sphere Leifthrasir (`CUSA05262` — Atlus/Vanillaware)** :
  - ✅ Extraction `.pkg` et boot sans crash jusqu'à `Flip #60` (~19 FPS, barre de chargement affichée).
- **Test 13 Sentinels: Aegis Rim (`CUSA19620` — Atlus/Vanillaware)** :
  - ✅ Extraction `.pkg` (avec `--passcode 0000...`) et boot jusqu'à `Flip #1`, puis crash `eboot.bin+0x6c44a9` (`RAX = 0x0` lors de l'écriture PM4 `0xc0016900`). Stubs communs avec Odin Sphere : `8zLSfEfW5AU`, `j6RaAUlaLv0`.
- **Test SEGA Genesis Classics (`CUSA10828` — Unity)** :
  - ✅ Extraction `.pkg` (avec `--passcode 0000...`), chargement `PS4_Utilities.prx` & `GenesisEmuWrapper_ps4.prx`, puis crash `NetChat.prx+0x18a5` (`sceKernelDlsym` échoue sur `UnityPluginLoad`).
- **Test Morbid: The Seven Acolytes (`CUSA20472`)** :
  - ⚠️ `PkgTool.exe` échoue (`inode 0 is corrupt` — PKG retail chiffré ou corrompu).
- **Test Catherine: Full Body (`CUSA15036` — Atlus)** :
  - ✅ Extraction `.pkg` (13.12 Go, fallback `--passcode 0000...`), chargement `libSceFios2.prx` & `libc.prx`.
  - ✅ Ajout des stubs HLE **`libSceFont`** (`src/kernel/syscalls_sce.cpp`) : `sceFontMemoryInit`, `sceFontCreateLibraryWithEdition`, `sceFontOpenFontMemory`, `sceFontCreateRendererWithEdition`, `sceFontOpenFontInstance`, `sceFontGetHorizontalLayout` (2 args), `sceFontRenderSurfaceInit`, `sceFontRenderCharGlyphImage` (5 args, `metrics` en `R8`), etc.
  - ✅ **Résultat** : Catherine passe l'init `libSceFont`, lance `cvModelSetupThread`, `CriManaDecodeThread`, `CRI MPV Worker`, `Unlock Thread`, `FileSeqThread` et rend ses **10+ premières frames** (`Flip #1..#10`, `draws=18`, `frame_10.bmp` à 18 FPS), avant un `int 0x44` dans `libc.prx+0x21c44` (`SceLibc`).

---

## 📚 Références Debug PS4

### Codes d'erreur SCE courants
| Code | Nom | Description |
|---|---|---|
| `0x80020001` | `SCE_ERROR_ERRNO_EPERM` | Opération non permise |
| `0x80020002` | `SCE_ERROR_ERRNO_ENOENT` | Fichier introuvable |
| `0x80020009` | `SCE_ERROR_ERRNO_EBADF` | Mauvais descripteur fichier |
| `0x8002000D` | `SCE_ERROR_ERRNO_EACCES` | Accès refusé |
| `0x80020016` | `SCE_ERROR_ERRNO_EINVAL` | Argument invalide |

### Sections ELF PS4 spéciales
| Type | Description |
|---|---|
| `0x6FFFFF00` | `PT_SCE_DYNLIBDATA` — données bibliothèque dynamique |
| `0x70000001` | `PT_SCE_PROCPARAM` — paramètres processus |
| `0x70000002` | `PT_SCE_MODULE_PARAM` — paramètres module |
| `0x700000A4` | `PT_SCE_RELRO` — données read-only après relocation |

---

## 🔗 Liens
- [[Persona 4 Dancing All Night]] — Jeu cible
- [[Architecture Technique]] — Code source
