<div align="center">

# 🎮 orbis_emu

**Émulateur PlayStation 4 (Orbis OS / x86-64 / AMD GCN) expérimental en C++20 pour Windows**

[![C++20](https://img.shields.io/badge/C%2B%2B-20-00599C?style=for-the-badge&logo=cplusplus&logoColor=white)](https://isocpp.org/)
[![Platform](https://img.shields.io/badge/Platform-Windows%20x64-0078D6?style=for-the-badge&logo=windows&logoColor=white)](https://www.microsoft.com/windows)
[![Direct3D 11](https://img.shields.io/badge/Renderer-Direct3D%2011-107C10?style=for-the-badge)](https://learn.microsoft.com/windows/win32/direct3d11/atoc-dx-graphics-direct3d-11)
[![License](https://img.shields.io/badge/Status-Active%20Development-89b4fa?style=for-the-badge)](https://github.com/Garloulou/orbis_emu)

*Exécution native x86-64 via pont ABI Windows ↔ System V AMD64, chargeur SELF/PRX, couche HLE Orbis OS, processeur de commandes PM4/GNM, VM shaders AMD GCN et backend Direct3D 11.*

</div>

---

## 📖 À propos du projet

**orbis_emu** est un émulateur PlayStation 4 léger écrit en **C++20** ciblant Windows x64.  
Plutôt que d'émuler le processeur AMD Jaguar instruction par instruction, il exécute le code x86-64 natif des binaires PS4 (`eboot.bin` / `.elf` / `.prx`) directement sur le CPU hôte grâce à un **pont ABI (Microsoft x64 ↔ System V AMD64)**, un gestionnaire de mémoire virtuelle PS4 (DirectMemory jusqu'à 6 Go, FlexibleMemory, TLS/FS_BASE via VEH), et une couche **HLE (High-Level Emulation)** pour les bibliothèques Orbis OS (`libkernel`, `libSceGnmDriver`, `libSceVideoOut`, `libScePad`, `libSceAudioOut`, `libSceVideodec`, `libSceFont`, etc.).

Côté GPU, **orbis_emu** intègre un processeur de paquets **PM4 / GNM**, une machine virtuelle **AMD GCN (`GcnVm`)** capable d'exécuter les vertex, pixel et compute shaders (avec dé-tiling textures BC1–BC7, RGB565, NV12), et un backend de rendu **Direct3D 11** avec VSync 60 FPS.

---

## ✨ Fonctionnalités principales

| Composant | Implémentation |
|---|---|
| **Chargeur ELF / SELF / PRX** | Chargement `eboot.bin` (PS4 SELF), résolution récursive des `.prx`, relocations dynamiques, résolution de NIDs SHA-1 |
| **Pont ABI & Mémoire** | Trampoline `Win64 → SysV AMD64`, gestionnaire VEH (`FS_BASE` / SSE4a), pile 8 Mo, `DirectMemory` 6 Go (`< 40 bits`) |
| **Support direct `.pkg`** | Extraction automatique & mise en cache via `PkgTool.exe` (avec fallback `--passcode 0000...`) |
| **GPU GNM & GCN VM** | Décodage PM4, `VOP1/VOP2/VOP3/SOP2/SMRD/MUBUF/MIMG/EXP`, compute shaders (`IT_DISPATCH_DIRECT`), synthèse UV `RECT_LIST` |
| **Backend Direct3D 11** | Render targets multiples, `CB_TARGET_MASK` 4 bits, alpha blending, depth/stencil, textures BC1/2/3/4/5/7, `RGB565`, NV12 |
| **Vidéo & Audio** | Décodage H.264 NV12 via Windows Media Foundation (`libSceVideodec`), sortie audio XAudio2/WASAPI |
| **Launcher GUI & CLI** | Interface Python sombre (`Launcher/main.py`) avec scan `.pkg`/`eboot.bin` + logs colorés, et script `LancéLauncher.bat` |

---

## 🏗️ Architecture

```mermaid
flowchart LR
    PKG[".pkg / eboot.bin / .elf"] --> LDR["ElfLoader (SELF & PRX)"]
    LDR --> MEM["VirtualMemoryManager (6 Go DirectMem)"]
    LDR --> SYM["SyscallManager & HLE NIDs"]
    MEM --> ABI["ABI Bridge (Win64 ↔ SysV) + VEH"]
    ABI --> GUEST["Code Guest PS4 x86-64"]
    GUEST --> SYM
    SYM --> GNM["GNM / PM4 Processor"]
    GNM --> VM["GCN VM (VS / PS / CS + Untiling)"]
    VM --> D3D["Direct3D 11 Backend (60 FPS)"]
    SYM --> VID["Media Foundation (H.264 NV12)"]
    VID --> D3D
```

---

## 🛠️ Compiler depuis les sources (Windows)

### Prérequis
- **Compilateur :** MinGW-W64 GCC (testé avec **GCC 16.2.0** `x86_64-ucrt-posix-seh`, WinLibs)
- **CMake** ≥ 3.16
- **Python 3.10+** *(optionnel, uniquement pour le Launcher GUI)*
- **PkgTool.exe** *(optionnel, pour le lancement direct des `.pkg`)*

### Compilation
```powershell
git clone https://github.com/Garloulou/orbis_emu.git
cd orbis_emu
cmake -B build -G "MinGW Makefiles"
cmake --build build -j
```

> 💡 `CMakeLists.txt` active `-fno-exceptions` afin de garantir une compilation propre sous MinGW GCC 16 (contournement SEH).

---

## 🚀 Utilisation

### 1. Via le Launcher (recommandé)
- **Double-cliquez sur `LancéLauncher.bat`** pour accéder au menu interactif, ou glissez-déposez directement un `.pkg` / `eboot.bin` dessus.
- Ou lancez directement l'interface graphique :
  ```powershell
  python Launcher\main.py
  ```

### 2. En ligne de commande
```powershell
# Lancer un jeu déjà extrait
.\build\orbis_emu.exe "chemin\vers\uroot\eboot.bin"

# Ou lancer directement un fichier .pkg (extraction auto en cache dans build\pkg_cache\)
.\build\orbis_emu.exe "chemin\vers\jeu.pkg"
```

### Variables d'environnement utiles (debug & test)
| Variable | Description |
|---|---|
| `ORBIS_AUTO_PAD` | Simule des entrées manette automatiques (ex: `"520-535:right,560-575:cross"`) |
| `ORBIS_DUMP_FRAME` / `ORBIS_DUMP_FRAMES` | Exporte une ou plusieurs frames en `.bmp` (ex: `"60,300,600"`) |
| `ORBIS_DUMP_DIR` / `ORBIS_DUMP_PATH` | Dossier ou fichier cible pour les captures `.bmp` |
| `ORBIS_LOG_FRAME` | Active les logs détaillés GNM / D3D11 pour la frame `<N>` |
| `ORBIS_PKGTOOL` / `ORBIS_PKG_CACHE` | Chemin personnalisé vers `PkgTool.exe` et le cache `.pkg` |

---

## 🎮 État de compatibilité (tests observés)

| Jeu | Title ID | Statut | Notes |
|---|---|---|---|
| **Sonic Mania** | `CUSA07023` | 🟢 **60 FPS (Menus)** | Logos (59 FPS), intro animée & écran titre `PRESS ANY BUTTON` (60–61 FPS), transition menu |
| **Persona 4: Dancing All Night** | `CUSA12811` | 🟡 **Menus & Vidéo OK** | Dialogue réseau, logo CRIWARE, vidéo H.264 1080p couleur, menu principal (`~14–35 FPS`, skinning CS & opti `GcnVm` en cours) |
| **Persona 5: Dancing in Starlight** | `CUSA12813` | 🟡 **Boot & Logos OK** | Boot sans crash jusqu'à `Flip #300+`, logo CRIWARE (~35 FPS) |
| **Odin Sphere Leifthrasir** | `CUSA05262` | 🟡 **Boot & Chargement OK** | Boot sans crash jusqu'à `Flip #120+`, audio & threads CRI actifs |
| **Catherine: Full Body** | `CUSA15036` | 🟠 **Premières frames** | Passe `libSceFont` et rend `Flip #1..#10` (~18 FPS) avant un `int 0x44` dans `libc.prx` |
| **13 Sentinels: Aegis Rim** | `CUSA19620` | 🟠 **Boot jusqu'à `Flip #1`** | Crash ensuite sur pointeur PM4 nul (`eboot.bin+0x6c44a9`) |

---

## 📚 Documentation interne

Un coffre **Obsidian** complet documentant l'architecture, les sessions de debug, les fiches de jeux et la roadmap technique est disponible dans [`docs/obsidian/`](docs/obsidian/).

---

## ⚖️ Avertissement légal

Ce projet est développé uniquement à des fins éducatives et de recherche technique. Aucun fichier système propriétaire, clé de chiffrement ou ROM commerciale n'est inclus dans ce dépôt. Vous devez utiliser vos propres sauvegardes légales de jeux et modules système.
