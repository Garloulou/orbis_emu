# 🧭 Roadmap pour continuer `orbis_emu` (focus P4D)

Ce document résume exactement où s'arrête la PR et comment **Garloulou** peut reprendre efficacement.

## 1. Résoudre le paradoxe `0x1081c08000` -> `(0, 0, 0, 255)`
- **Symptôme observé (frame 1380)** : après `verts=36` sur `0x1081c08000`, le centre vaut `(249, 54, 238, 255)`. Juste avant la passe `0x10d10c0000` qui échantillonne `0x1081c08000`, ce dernier lit `(0, 0, 0, 255)`.
- **Piste principale** : vérifier si un deuxième `submit()` dans la même frame déclenche `D3D11Backend::clear(0, 0, 0, 1, cz)` sur `0x1081c08000` (`m_cleared_rts_this_submit` est vidé à chaque `submit()` dans `gnm.cpp`), ou si `set_render_target` recrée la texture avec des dimensions différentes.

## 2. Exécuter les Compute Shaders (`IT_DISPATCH_DIRECT`) pour le skinning 3D
- **Constat** : P4D exécute `IT_DISPATCH_DIRECT` (`gnm.cpp`) avec principalement :
  - `0x10d0095200` (clear buffer)
  - `0x10d0094500` (skinning principal : lit un VB d'entrée 60B + matrices 48B/os et écrit un VB de sortie 40B)
  - `0x10d0093a00`
- **À faire dans `gcn_vm.cpp` & `gnm.cpp`** :
  1. Implémenter les écritures `MUBUF` `BUFFER_STORE_DWORD..DWORDX4` (`op` 28..31, notamment `op=31` `0xe07c201c` vu dans `0x10d0094500`).
  2. Ajouter `GcnVm::run_compute_shader(...)` et câbler `IT_DISPATCH_DIRECT` dans `gnm.cpp` avec l'initialisation des SGPR/VGPR (`tgid_x`, `tid_x` / `computeNumThreadX/Y/Z`).
  3. Vérifier que les meshes skinnés (`verts=1950..1404`) ne collapsent plus en `(0, 0, 0, 1)`.

## 3. Optimiser `GcnVm` pour tenir 60 FPS en 3D
- Actuellement le menu 3D tourne à ~22–37 FPS (`total_60f=1607–2715ms`) car les instructions GCN sont décodées à la volée pour chaque sommet sur CPU.
- **Solution recommandée** : pré-décoder chaque shader (`vs_pc` / `cs_pc`) en un `std::vector<DecodedInst>` mis en cache, et paralléliser l'exécution par lots de sommets / threadgroups sur un pool de threads.

## 4. Variables d'environnement utiles pour tester
- `ORBIS_AUTO_PAD=1` : simule des appuis manette pour naviguer automatiquement dans les menus.
- `ORBIS_LOG_FRAME=<N>` : active les logs détaillés GPU/GNM pour la frame `<N>`.
- `ORBIS_DUMP_FRAME=<N>` / `ORBIS_DUMP_PATH=<chemin.bmp>` (ou `ORBIS_DUMP_FRAMES=n1,n2`) : capture les frames en BMP sans fenêtre interactive.
