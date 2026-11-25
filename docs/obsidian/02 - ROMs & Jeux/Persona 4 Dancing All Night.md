---
titre: Persona 4 Dancing All Night
title_id: CUSA12811
region: EU (Undub)
pkg: UNDUB_EP2475-CUSA12811_00-PERSONA4DEU00000-A0100-V0100.pkg
statut: 🟡 Menus & Vidéo 60 FPS OK / 3D Skinning & Post-Process en cours
priorité: P0
dernière_modif: 2026-11-26
---

# 🕹️ Persona 4 Dancing All Night (UNDUB)

## 📋 Infos ROM

| Champ | Valeur |
|---|---|
| **Title ID** | CUSA12811 |
| **Region** | Europe (Undub — voix JP, textes EN) |
| **Fichier PKG** | `UNDUB_EP2475-CUSA12811_00-PERSONA4DEU00000-A0100-V0100.pkg` |
| **Taille** | ~4.8 Go |
| **Chemin** | `E:\projet garloulou emu ps4\ROMS PS4\Persona 4 - Dancing All Night (Undub)\` |
| **Format** | `.pkg` → nécessite extraction `eboot.bin` |

---

## 🔑 Prérequis : Extraction du PKG

> [!WARNING]
> Le fichier `.pkg` doit être extrait pour obtenir `eboot.bin` et les modules `.prx`.
> L'émulateur attend un `eboot.bin` directement, pas un `.pkg`.

### Outils nécessaires
- **orbis-pub-chk** ou **PS4 PKG Tool** pour extraire
- Ou **PKG Viewer** (ps4-pkg-tool)

### Structure attendue après extraction
```
Persona 4 Dancing All Night/
├── eboot.bin              ← Exécutable principal (PS4 SELF)
├── sce_sys/
│   └── param.sfo          ← Métadonnées (TITLE_ID, SDK version...)
├── sce_module/
│   ├── libc.prx
│   ├── libSceAudio.prx
│   ├── libSceNpTrophy.prx
│   └── ...
└── ...
```

---

## 🎮 Spécificités Techniques du Jeu

| Aspect | Détails |
|---|---|
| **Genre** | Rythme / Dancing |
| **Moteur** | Personnalisé Atlus |
| **Résolution** | 1080p natif PS4 |
| **Audio** | Audio Atrac9 / SCE |
| **Vidéo** | H.264 / MPEG4-AVC |
| **Input** | DualShock 4 (R2/L2 dance inputs) |
| **SDK Version** | À déterminer (depuis param.sfo) |

### Modules PRX probables
- `libkernel.prx` — Kernel PS4
- `libc.prx` — C standard library
- `libSceAudio.prx` — Audio SCE
- `libSceAudiodec.prx` — Décodage audio
- `libSceNpTrophy.prx` — Trophées PSN
- `libSceSysUtil.prx` — Utilitaires système
- `libSceAtrac.prx` — Atrac9 (codec audio Sony)
- `libSceVideodec.prx` — Décodage vidéo
- `libSceGnm.prx` — GPU/GCN

---

## 🧪 Sessions de Test

### Session 1 — 2026-11-25 / 2026-11-26
- [x] Extraire le `.pkg` (`eboot.bin` + `sce_sys/` + `sce_module/`)
- [x] Résoudre le build GCC 16 (`-fno-exceptions` dans `CMakeLists.txt`)
- [x] Atteindre 60 FPS sur les écrans 2D & la lecture vidéo H.264 NV12
- [x] Corriger `GcnVm` (`V_CVT_U32_F32`, `V_BFE_U32/I32`, `V_BFI_B32`, `VOP2` entiers dans `VOP3`) pour les quads post-process
- [x] Implémenter la synthèse d'UV pour `RECT_LIST` (`prim == 17`) fullscreen et `CB_TARGET_MASK` 4 bits (`d3d11_backend`)
- [x] Ajouter le clear depth sur `TRISTRIP` (`prim == 6`, `index_count == 3`, `!tsharp_ptr`)
- [ ] Résoudre l'effacement/retour à `(0,0,0,255)` de `0x1081c08000` avant la passe `0x10d10c0000`
- [ ] Implémenter les Compute Shaders (`IT_DISPATCH_DIRECT` / `0x10d0094500` / `BUFFER_STORE_DWORDX4`) pour le skinning 3D
- [ ] Optimiser `GcnVm` (cache IR / multithreading) pour tenir 60 FPS constants en 3D

---

## 🐛 Problèmes Connus & Diagnostics

| # | Problème | Module | Statut |
|---|---|---|---|
| 1 | `0x1081c08000` a `(249,54,238,255)` après `verts=36`, mais lit `(0,0,0,255)` avant `0x10d10c0000` | `d3d11_backend.cpp` / `gnm.cpp` | 🔍 À tracer |
| 2 | Personnages 3D (`verts=1950..1404`) collapsés en `(0,0,0,1)` car skinning via Compute Shader (`0x10d0094500`) non exécuté | `gnm.cpp` / `gcn_vm.cpp` | 🔴 Bloquant 3D |
| 3 | Menu principal 3D à ~22–37 FPS (`total_60f=1607–2715ms`) à cause du décodage GCN par sommet sur CPU | `gcn_vm.cpp` | 🟡 À optimiser |

---

## 📌 Liens
- [[README Projet]] — Architecture émulateur
- [[03 - Debug & Logs/Sessions de Debug]] — Logs sessions
- [[Catalogue ROMs]] — Toutes les ROMs
