# 📁 README Projet — orbis_emu

## 🎯 Objectif
Émulateur PS4 minimal en C++20 visant à faire tourner des jeux PS4 sur Windows.
**Priorité absolue :** Persona 4 Dancing All Night (UNDUB, CUSA12811)

---

## 🏗️ Architecture

```
orbis_emu/
├── src/
│   ├── main.cpp                  # Point d'entrée, ABI bridge, crash handler
│   ├── kernel/
│   │   ├── memory.cpp/.h         # Gestionnaire mémoire virtuelle
│   │   ├── syscalls.cpp/.h       # HLE syscalls + NID PS4
│   │   ├── syscalls_sce.cpp      # Syscalls Sony spécifiques
│   │   ├── display.cpp/.h        # Rendu fenêtre Win32
│   │   ├── d3d11_backend.cpp/.h  # Backend Direct3D 11
│   │   ├── gnm.cpp/.h            # GPU Graphics Not Msp (GCN)
│   │   ├── gcn_vm.cpp/.h         # GCN Virtual Machine (shaders)
│   │   └── videodec.cpp/.h       # Décodage vidéo (MF)
│   └── loader/
│       ├── loader.cpp/.h         # Chargeur ELF64 / PS4 SELF / PRX
│       ├── elf.h                 # Structures ELF PS4
│       └── nid.h                 # Résolution NIDs PS4
├── Launcher/
│   ├── main.py                   # GUI Tkinter (lanceur ROM)
│   └── launcher_config.json      # Config chemins
├── CMakeLists.txt
└── build/                        # Binaire compilé
```

---

## 🔧 Build

### Prérequis
- MinGW-W64 GCC 16+ (via WinLibs)
- CMake 3.20+

### Commandes
```powershell
cd "E:\projet garloulou emu ps4\orbis_emu"
mkdir build; cd build
cmake .. -G "MinGW Makefiles" -DCMAKE_BUILD_TYPE=Release
cmake --build . -j 6
```

> [!IMPORTANT]
> Le flag `-fno-asynchronous-unwind-tables` est requis pour GCC 16 avec MINGW.
> Bug : `.seh_handlerdata used outside of .seh_proc block`

---

## 🧩 Modules Clés

### Loader ELF/SELF/PRX
- Charge les fichiers `eboot.bin` (PS4 SELF signé) et `.prx`
- Gère la section `PT_SCE_DYNLIBDATA` propre à la PS4
- Résout les NIDs (identifiants de symboles chiffrés PS4)

### HLE Syscalls
- Émule les appels système FreeBSD/Orbis OS
- Résout les fonctions Sony (libkernel, libSceAudio, etc.) en stubs

### ABI Bridge
- Traduit l'ABI Windows x64 (RCX/RDX/R8) → SysV AMD64 PS4 (RDI/RSI/RDX)
- VEH (Vectored Exception Handler) pour restaurer FS_BASE automatiquement
- Émulation SSE4a (INSERTQ/EXTRQ — instructions AMD Jaguar PS4)

### Display / D3D11
- Rendu via Direct3D 11
- GCN VM pour les shaders GCN → HLSL

---

## 📊 État des Composants

| Composant | État | Notes |
|---|---|---|
| Loader SELF/ELF | ✅ Fonctionnel | Charge eboot.bin |
| PRX Dependencies | ✅ Fonctionnel | Résolution récursive |
| NID Resolution | 🟡 Partiel | Stubs pour non-implémentés |
| ABI Bridge | ✅ Fonctionnel | Win64 → SysV AMD64 |
| Mémoire Virtuelle | ✅ Fonctionnel | VirtualAlloc Win32 |
| TLS/TCB | 🟡 Partiel | PT_TLS basique |
| Syscalls libkernel | 🟡 Partiel | Voir syscalls.cpp |
| Syscalls SCE | 🟡 Partiel | Voir syscalls_sce.cpp |
| GPU/GCN | 🔴 Stub | Render path incomplet |
| Audio SCE | 🔴 Stub | Non implémenté |
| Input (DualShock) | 🔴 Stub | Non implémenté |

---

## 🔗 Liens
- [[Persona 4 Dancing All Night]] — Jeu cible principal
- [[03 - Debug & Logs/Sessions de Debug]] — Logs de session
- [[Architecture Technique]] — Détails code
