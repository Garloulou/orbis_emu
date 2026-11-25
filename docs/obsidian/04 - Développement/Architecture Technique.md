# ⚙️ Architecture Technique — orbis_emu

## 🗺️ Vue d'ensemble

```mermaid
flowchart TD
    A["eboot.bin / .elf"] --> B["ElfLoader"]
    B --> C["LoadedModule"]
    C --> D["VirtualMemoryManager"]
    C --> E["SyscallManager"]
    B --> F["PRX Dependencies"]
    F --> E
    E --> G["HLE Stubs"]
    E --> H["TLS/TCB Manager"]
    D --> I["ABI Bridge (thunk)"]
    I --> J["Guest PS4 Code"]
    J --> G
    G --> K["Display / D3D11"]
    G --> L["GNM / GCN VM"]
    G --> M["Audio (stub)"]
    K --> N["Fenêtre Win32"]
```

---

## 📦 Modules

### `src/main.cpp`
- Point d'entrée
- Crash handler VEH Windows
- Émulation SSE4a (INSERTQ/EXTRQ — instructions AMD Jaguar)
- Construction de la stack PS4 + auxv
- ABI Bridge Win64 → SysV AMD64

### `src/loader/loader.cpp`
Chargeur ELF64 / PS4 SELF / PRX

**Formats supportés :**
- ELF64 standard (`.elf`)
- PS4 SELF signé (magic `0x4F153D1D`) — `eboot.bin`
- PS4 PRX (modules partagés)

**Pipeline de chargement :**
1. Lecture et déchiffrement partiel du SELF header
2. Extraction des segments `PT_LOAD`, `PT_SCE_DYNLIBDATA`
3. Parsing section dynamique (`PT_DYNAMIC`)
4. Résolution des dépendances PRX récursives
5. Application des relocations (RELA, JMPREL)
6. Résolution des NIDs → adresses HLE

### `src/kernel/syscalls.cpp`
HLE (High-Level Emulation) des syscalls FreeBSD/Orbis OS

**Catégories de syscalls :**
| ID | Nom | État |
|---|---|---|
| 1 | `exit` | ✅ |
| 20 | `getpid` | ✅ |
| 59 | `execve` | ✅ |
| 97 | `socket` | 🟡 Stub |
| 146 | `writev` | ✅ |
| 147 | `readv` | ✅ |
| ... | ... | ... |

### `src/kernel/memory.cpp`
Gestionnaire de mémoire virtuelle

- `VirtualAlloc`/`VirtualFree` Windows sous-jacent
- Nommage des régions mémoire (debug)
- `align_up` / `align_down` helpers

### `src/kernel/d3d11_backend.cpp`
Backend Direct3D 11

- Création du swap chain
- Gestion des render targets
- Présentation des frames GPU

### `src/kernel/gnm.cpp`
GNM (Graphics Not Msp) — API GPU PS4

- Émulation des commandes GCN
- Dispatch draw calls

### `src/kernel/gcn_vm.cpp`
GCN Virtual Machine

- Interprétation/transpilation des shaders GCN → HLSL

---

## 🔐 ABI Bridge

Le PS4 utilise **SysV AMD64** (Linux/FreeBSD) :
- Arguments : `RDI, RSI, RDX, RCX, R8, R9`
- Retour : `RAX`

Windows utilise **Microsoft x64** :
- Arguments : `RCX, RDX, R8, R9` (stack pour les autres)

Le thunk assembleur traduit à l'appel de `_start` :
```asm
mov rsp, rdx   ; stack_top (arg 2 Win64) → RSP guest
mov rdi, r8    ; args_ptr (arg 3 Win64) → RDI guest
xor rsi, rsi   ; cleanup = NULL
xor rdx, rdx   ; envp = NULL
call rcx       ; entry_point (arg 1 Win64)
```

---

## 🧵 TLS / TCB

Le PS4 (FreeBSD) utilise FS_BASE comme pointeur vers le TCB (Thread Control Block).

**Problème Windows :** Windows utilise aussi FS pour son propre TEB.

**Solution :**
- Allocation d'un bloc TCB personnalisé
- `wrfsbase` / `rdfsbase` pour basculer entre TCB PS4 et TEB Windows
- VEH intercepte les `EXCEPTION_ACCESS_VIOLATION` → restaure FS_BASE automatiquement

---

## 🎯 NID Resolution

Les PS4 encodent les symboles en **NIDs** (hashes SHA256 tronqués encodés en base64 custom).

Exemple :
```
"aBcDeFgHiJk" (base64 PS4) → uint64_t NID → adresse HLE
```

Algorithme :
1. Décodage base64 PS4 → 64-bit NID
2. Lookup dans la table HLE (`SyscallManager::resolve`)
3. Si trouvé → adresse HLE, sinon → stub générique

---

## 🔗 Liens
- [[README Projet]] — Vue projet
- [[03 - Debug & Logs/Sessions de Debug]] — Sessions de debug
