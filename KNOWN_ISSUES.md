# Problèmes connus & Limitations d'OrbisEmu — État après correctifs

Ce document recense l'état vérifié d'OrbisEmu (Windows x86-64, backend GPU unique Direct3D 12) après résolution des problèmes listés précédemment.

> **Périmètre retenu** : les backends obsolètes **OpenGL** et **Direct3D 11**, le support **PSVR** (`libSceHmd` / `libSceVrTracker`) et les services **PSN en ligne** ont été retirés du projet. Les trophées hors-ligne (`NpToolkit` / `Trophy::Request`) sont conservés en mode local.

---

## 1. Exécution CPU, Mémoire & Noyau (`libkernel`) — Résolus

- **Allocation mémoire non-fixe & `FlexibleMemory` (`CUSA04943`, `CUSA37521`)** :
  - [`src/core/memory.cpp`](file:///e:/Antigravity/EmulateurPs4/src/core/memory.cpp) et [`src/core/memory.h`](file:///e:/Antigravity/EmulateurPs4/src/core/memory.h) placent `PROBE_RANGE_START = 0x8000000000ULL .. 0xF000000000ULL` et sondent `PROBE_RANGE` pour toute allocation `!fixed`, évitant les collisions `MAP_FIXED` (`0x10_0000_0000`, `0x30_0000_0000`, `0x40_0000_0000`) et respectant `base + capacity <= 0xFB_FFFF_FFFF` (`LIBC_HEAP_INIT_FAILURE` corrigé).
- **`sceKernelBatchMap` / `sceKernelBatchMap2` (`CUSA04682`)** :
  - Implémentés dans [`src/hle/libkernel/memory.cpp`](file:///e:/Antigravity/EmulateurPs4/src/hle/libkernel/memory.cpp) ; le contournement `2SKEx6bSq-4` dans [`src/hle/libs/misc/sce_stubfix.cpp`](file:///e:/Antigravity/EmulateurPs4/src/hle/libs/misc/sce_stubfix.cpp) a été supprimé.
- **VFS & POSIX (`fcntl`, `ioctl`)** :
  - [`src/hle/libkernel/vfs.cpp`](file:///e:/Antigravity/EmulateurPs4/src/hle/libkernel/vfs.cpp) implémente `hle_fcntl` (`F_DUPFD`, `F_DUPFD_CLOEXEC`, `F_GETFD`, `F_SETFD`, `F_GETFL`, `F_SETFL`, `EBADF`) et `hle_ioctl` (`FIONREAD`, `FIONBIO`), avec nettoyage des flags dans `hle_close`.
- **Threads POSIX (`pthread`)** :
  - [`src/hle/libkernel/pthread.cpp`](file:///e:/Antigravity/EmulateurPs4/src/hle/libkernel/pthread.cpp) implémente la pile LIFO `pthread_cleanup_push` / `pop` (exécutée sur `pthread_exit` / retour) et l'affinité CPU réelle via `SetThreadAffinityMask`.
  - [`src/hle/libkernel/pthread_sync.cpp`](file:///e:/Antigravity/EmulateurPs4/src/hle/libkernel/pthread_sync.cpp) implémente `pthread_barrierattr_*`, `pthread_barrier_init/wait/destroy` et `scePthreadBarrier*`.

---

## 2. Graphismes / GPU (`D3D12`, `Gnm`, `GCN`) — Résolus

- **Backend unique Direct3D 12** :
  - `d3d11_backend.*` et `opengl_backend.*` ont été supprimés ; [`src/gpu/backends/d3d12_backend.cpp`](file:///e:/Antigravity/EmulateurPs4/src/gpu/backends/d3d12_backend.cpp) et [`src/gpu/render_backend.h`](file:///e:/Antigravity/EmulateurPs4/src/gpu/render_backend.h) ne maintiennent plus que D3D12.
- **Multiple Render Targets (MRT 0..7)** :
  - Étendus à **8 cibles de rendu (`CB_COLOR0..CB_COLOR7`)** dans `d3d12_backend.cpp`, `gnm.cpp` et `gcn_ps_translator.cpp` (`target <= 7`), avec garde anti-aléa SRV/RTV sur auto-rendu.
- **Compute Shaders GPU (`cs_5_0`) & `gcn_vm` fallback** :
  - Traducteur GPU complet ajouté dans [`src/gpu/gcn/gcn_cs_translator.h`](file:///e:/Antigravity/EmulateurPs4/src/gpu/gcn/gcn_cs_translator.h) et [`src/gpu/gcn/gcn_cs_translator.cpp`](file:///e:/Antigravity/EmulateurPs4/src/gpu/gcn/gcn_cs_translator.cpp) (`SALU`, `SMRD`, `VALU`, `MUBUF`/`MTBUF`, `DS` LDS, `S_BARRIER`) + `D3D12Backend::dispatch_compute(...)`, utilisé par `IT_DISPATCH_DIRECT` et `IT_DISPATCH_INDIRECT`.
  - Bug des pointeurs de sortie CS dans [`src/gpu/gcn/gcn_vm.cpp`](file:///e:/Antigravity/EmulateurPs4/src/gpu/gcn/gcn_vm.cpp) corrigé via `gcn_is_writable_ptr` (au lieu de la plage figée `[0x100000000, 0x2000000000)`), et garde-fou CPU relevé à `4194304` invocations.
- **Primitives, PM4 & Pixel/Vertex Shaders** :
  - [`src/gpu/gnm.cpp`](file:///e:/Antigravity/EmulateurPs4/src/gpu/gnm.cpp) gère `POINTLIST` (`1`), `LINELIST` (`2`) et `LINESTRIP` (`3`) (expansion en quads), ainsi que `IT_EVENT_WRITE` (`0x46`), `IT_SET_PREDICATION` et `IT_DISPATCH_INDIRECT` (`0x16`). `skip(prim=15)` sur `CUSA12811` est ramené à `skip(prim=0)`.
  - [`src/gpu/gcn/gcn_ps_translator.cpp`](file:///e:/Antigravity/EmulateurPs4/src/gpu/gcn/gcn_ps_translator.cpp) gère les branches structurées `S_CBRANCH_EXECNZ` ; `gcn_vs_translator.cpp` couvre les opcodes Sea Islands `VOP2` et `SMRD`.
- **Limitations restantes** :
  - Pas de Geometry Shaders (GS) ni Tessellation (HS/DS) matériels (non rencontrés sur les titres cibles testés).

---

## 3. Audio, Vidéo, Entrées & Réseau/Trophées

- **`libSceNgs2` (`CUSA04943`)** :
  - Implémenté dans [`src/hle/libs/media/sce_audio.cpp`](file:///e:/Antigravity/EmulateurPs4/src/hle/libs/media/sce_audio.cpp) (`System*`, `Rack*` incluant `cLV4aiT9JpA`, `Voice*`, `ParseWaveformData`).
- **Manette DualShock 4 native (`sce_pad.cpp`)** :
  - [`src/hle/libs/input/sce_pad.cpp`](file:///e:/Antigravity/EmulateurPs4/src/hle/libs/input/sce_pad.cpp) intègre un backend Windows HID natif (`Ds4HidManager` via `hid.dll` / `setupapi.dll` : gyroscope, accéléromètre, pavé tactile multi-touch, barre lumineuse et vibrations) avec repli automatique XInput / clavier.
- **Trophées / NpToolkit hors-ligne (`CUSA05289`)** :
  - [`src/hle/libs/network/sce_nptoolkit.cpp`](file:///e:/Antigravity/EmulateurPs4/src/hle/libs/network/sce_nptoolkit.cpp) suit les requêtes `Trophy::Request` localement (retourne `0`) tout en rejetant proprement les requêtes réseau PSN (`0x80550006`).
- **Limitations mineures conservées** :
  - Entrée micro (`sceAudioInOpen`) et décodeur matériel `sceAjm` en sortie silence propre.

---

## 4. Build & Vérification des ROMs cibles

- **Build** : compilation complète (`cmake --build --clean-first`) à **0 avertissement** et **0 erreur** sous MinGW GCC (`-Wall -Wextra`).
- **Logs** : [`src/common/log.cpp`](file:///e:/Antigravity/EmulateurPs4/src/common/log.cpp) vide désormais le flux console (`std::fflush`) à chaque ligne émise.
- **Tests exécutés après le dernier build** :
  - Homebrews (`2048` à 60 FPS / Frame #180, `flappybird`) : actifs, `0` erreur stderr, `0` échec shader.
  - `uroot` (*Catherine: Full Body*) : actif à ~55–60 FPS (Flip #300), `0` erreur, `0` échec shader, `skip(prim=0)`.
  - `CUSA12811` : actif (Flip #300, `draws=124`, `ps=116/0/0ms`), `0` erreur, `0` échec shader, `skip(prim=0)`.
  - `CUSA13285`, `CUSA04943`, `CUSA04682`, `CUSA05289`, `CUSA37521` : tous actifs sans crash ni erreur stderr (`err=0`, `sh_fail=0`).
