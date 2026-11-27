<div align="center">

<img src="docs/branding/orbis_banner.png" alt="Orbis Emu — Experimental PlayStation 4 Emulator" width="100%" />

<br />

[![C++20](https://img.shields.io/badge/C%2B%2B-20-0070D1?style=flat-square&logo=cplusplus&logoColor=white)](https://isocpp.org/)
[![Platform](https://img.shields.io/badge/Platform-Windows%20x64-1B1F28?style=flat-square&logo=windows&logoColor=white)](https://www.microsoft.com/windows)
[![Renderer](https://img.shields.io/badge/Renderer-Direct3D%2011%20%2B%20GCN%20HLSL-1B1F28?style=flat-square)](https://learn.microsoft.com/windows/win32/direct3d11/atoc-dx-graphics-direct3d-11)
[![Launcher](https://img.shields.io/badge/Launcher-CustomTkinter-1B1F28?style=flat-square&logo=python&logoColor=white)](Launcher/main.py)

*Émulateur PlayStation 4 (Orbis OS / x86-64 / AMD GCN) expérimental pour Windows x64.*

</div>

---

## Présentation

**Orbis Emu** est un émulateur PlayStation 4 léger écrit en **C++20** pour Windows x64.  
Plutôt que d'émuler le processeur AMD Jaguar instruction par instruction, il exécute directement le code x86-64 natif des binaires PS4 (`eboot.bin`, `.elf`, `.prx`) sur le processeur hôte via un **pont ABI (Windows x64 ↔ System V AMD64)**, un gestionnaire de mémoire virtuelle PS4 (`DirectMemory` / `FlexibleMemory`, `FS_BASE` via VEH) et une couche **HLE** des librairies Orbis OS (`libkernel`, `libSceGnmDriver`, `libSceVideoOut`, `libScePad`, `libSceAudioOut`, `libSceVideodec`, `libSceNp*`, `libSceNet*`, etc.), complétée par le chargement optionnel de modules système `.sprx` déchiffrés.

Côté graphique, Orbis Emu intègre un processeur de commandes **PM4 / GNM**, une machine virtuelle **AMD GCN (`GcnVm`)** pour les shaders et un **traducteur de pixel shaders GCN → HLSL (`ps_5_0`)** exécuté sur **Direct3D 11**.

---

## Fonctionnalités principales

| Composant | Implémentation |
|---|---|
| **Chargeur ELF / SELF / PRX** | Chargement `eboot.bin` (SELF PS4), résolution récursive des `.prx`, relocations dynamiques, résolution des NIDs SHA-1 |
| **Modules système (LLE optionnel)** | Liste blanche de `.sprx` firmware déchiffrés (`libSceNgs2`, `libSceFont`, `libScePngDec`, `libSceJson`, `libSceXml`, `libSceUlt`, etc.) configurable via `orbis_emu.ini` |
| **Pont ABI & Mémoire** | Trampoline `Win64 ↔ SysV AMD64`, gestionnaire VEH (`FS_BASE` / SSE4a), `DirectMemory` et `FlexibleMemory` |
| **Support `.pkg` & cache** | Extraction et mise en cache via `PkgTool.exe` (avec fallback `--passcode 0000...` et support des patchs) |
| **GPU GNM, GCN VM & HLSL** | Décodage PM4, traduction GCN → HLSL (`ps_5_0`), `VOP1/VOP2/VOP3/SOP2/SMRD/MUBUF/MIMG/EXP`, compute shaders |
| **Backend Direct3D 11** | Render targets multiples (avec snapshot GPU en auto-échantillonnage), dé-tiling BC1–BC7 / `RGB565` / NV12, VSync 60 FPS |
| **Audio & Vidéo** | Sortie `libSceAudioOut` via Windows `waveOut` (mono/stéréo/7.1 downmix), décodage H.264 NV12 via Windows Media Foundation (`libSceVideodec`) |
| **Interface CustomTkinter** | Launcher desktop ([`Launcher/main.py`](Launcher/main.py)) avec jaquettes via API (Steam + Wikipedia), progression d'extraction `.pkg` en direct, installateur guidé des dépendances/`PkgTool` et gestionnaire de stockage |
| **Discord Rich Presence** | Intégration native via pipe `discord-ipc-0` avec affichage du titre, `Title ID`, FPS et jaquette automatique |

---

## Architecture

```mermaid
flowchart LR
    PKG[".pkg / eboot.bin / .elf"] --> LDR["ElfLoader (SELF & PRX)"]
    LDR --> MEM["VirtualMemoryManager"]
    LDR --> SYM["SyscallManager (HLE + LLE optionnel)"]
    MEM --> ABI["ABI Bridge (Win64 ↔ SysV) + VEH"]
    ABI --> GUEST["Code PS4 x86-64 natif"]
    GUEST --> SYM
    SYM --> GNM["Processeur PM4 / GNM"]
    GNM --> VM["GcnVm + Traducteur GCN → HLSL"]
    VM --> D3D["Backend Direct3D 11 (60 FPS)"]
    SYM --> VID["Media Foundation (H.264 NV12)"]
    SYM --> AUD["waveOut (AudioOut)"]
    VID --> D3D
```

---

## Compilation (Windows)

### Prérequis
- **Compilateur :** MinGW-W64 GCC (testé avec **GCC 16.2.0** `x86_64-ucrt-posix-seh`, WinLibs)
- **CMake** ≥ 3.16
- **Python 3.10+** *(pour le Launcher graphique — `customtkinter` et `pillow` peuvent être installés automatiquement au premier lancement)*
- **PkgTool.exe** *(optionnel pour lancer des `.pkg` directement ; téléchargeable automatiquement depuis le Launcher)*

### Build
```powershell
git clone https://github.com/Garloulou/orbis_emu.git
cd orbis_emu
cmake -B build -G "MinGW Makefiles"
cmake --build build --parallel 8
```
Les scripts [`build.bat`](build.bat) et [`build.ps1`](build.ps1) sont également disponibles à la racine.

---

## Utilisation

### 1. Via l'interface graphique (recommandé)
Double-cliquez sur [`Orbis.bat`](Orbis.bat) (ou [`LancéLauncher.bat`](LancéLauncher.bat)), ou lancez directement :
```powershell
python Launcher\main.py
```

### 2. En ligne de commande
```powershell
# Lancer un jeu déjà extrait
.\build\orbis_emu.exe "chemin\vers\uroot\eboot.bin"

# Lancer directement un fichier .pkg (extraction automatique dans pkg_cache)
.\build\orbis_emu.exe "chemin\vers\jeu.pkg"
```

### Configuration (`orbis_emu.ini`) & Variables de debug
Copiez [`orbis_emu.ini.example`](orbis_emu.ini.example) en `orbis_emu.ini` à côté de `orbis_emu.exe` pour régler le stockage (`pkg_cache`, `user_dir`, `sysmodules_dir`), les modules système (`sysmodules = 1`) ou la présence Discord (`discord = 1`, `discord_app_id`, `discord_cover`).

| Variable d'environnement | Description |
|---|---|
| `ORBIS_AUTO_PAD` | Injecte des entrées manette automatiques (ex : `"700-720:cross,850-870:cross"`) |
| `ORBIS_DUMP_FRAME` / `ORBIS_DUMP_FRAMES` | Exporte une ou plusieurs frames en `.bmp` (ex : `"300,600"`) |
| `ORBIS_DUMP_RT` | Exporte les render targets hors écran d'une frame donnée |
| `ORBIS_LOG_FRAME` / `ORBIS_GCN_DEBUG` | Active les logs détaillés GNM / D3D11 / shaders sur une frame |
| `ORBIS_TRACE_WAIT` | Trace les attentes bloquantes des threads (`EventFlag`, `Cond`, `Sema`) |
| `ORBIS_PKGTOOL` / `ORBIS_PKG_CACHE` | Chemins personnalisés pour `PkgTool.exe` et le cache `.pkg` |

---

## État de compatibilité (tests observés)

| Jeu | Title ID | Statut | Notes |
|---|---|---|---|
| **Morbid: The Seven Acolytes** | `CUSA20472` | **En jeu (~48 FPS)** | Menus, dialogues et rendu en jeu fonctionnels (polices et render targets corrigés) |
| **Sonic Mania** | `CUSA07023` | **Menus (~60 FPS)** | Logos, intro et écran titre fonctionnels (sensible selon les builds) |
| **JoJo's Bizarre Adventure: Eyes of Heaven** | `CUSA04909` | **Menus (~30 FPS)** | Logos, messages PSN/sauvegarde et `MODE SELECT` visibles ; fond de menu noir et blocage après `MODE SELECT` en cours d'analyse |
| **Persona 4: Dancing All Night** | `CUSA12811` | **Menus & Vidéo** | Vidéo H.264 1080p et menu principal fonctionnels |
| **Odin Sphere Leifthrasir** | `CUSA05262` | **Boot (60 FPS)** | Atteint `Flip #240+`, bannière affichée avec artefacts de pitch/scanlines |
| **Persona 5: Dancing in Starlight** | `CUSA12813` | **Boot & Logos** | Boot sans crash jusqu'à `Flip #300+` |
| **13 Sentinels: Aegis Rim** | `CUSA19620` | **Boot** | Atteint `Flip #180` mais n'émet que 2 draws (RT vide, blit en coordonnées pixels) |
| **Catherine: Full Body** | `CUSA15036` | **Premières frames** | Crash dans `FileSeqThread` (`libc.prx+0x2786d`) après accès `/savedata0/SYSTEM.DAT` |
| **SEGA Genesis Classics** | `CUSA10828` | **Crash thread réseau** | Crash dans `NetChatRecv` (`NetChat.prx+0x1ac0`) |

---

## Documentation & Identité visuelle

- **Direction Artistique :** [`docs/branding/DA.md`](docs/branding/DA.md) (logo, bannière, palette `#111318` / `#0070D1`, typographie)
- **Notes techniques (Obsidian) :** [`docs/obsidian/`](docs/obsidian/)

---

## Avertissement légal

Ce projet est développé uniquement à des fins éducatives et de recherche technique. Aucun fichier système propriétaire, clé de chiffrement ou jeu commercial n'est inclus dans ce dépôt. Vous devez utiliser vos propres sauvegardes légales de jeux et modules système.
