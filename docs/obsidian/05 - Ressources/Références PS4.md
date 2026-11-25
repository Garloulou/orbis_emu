# 📚 Références PS4 & Orbis OS

## 🔧 Conventions ABI & Architecture

- **CPU :** AMD Jaguar x86-64 (8 cœurs, SSE4a : `INSERTQ`, `EXTRQ`, `LZCNT`, `POPCNT`)
- **ABI Guest :** System V AMD64 (`RDI, RSI, RDX, RCX, R8, R9`)
- **ABI Host (Windows) :** Microsoft x64 (`RCX, RDX, R8, R9` + shadow space 32 octets)
- **TLS / TCB :** Pointé par `FS_BASE` (`wrfsbase` / `rdfsbase`)

---

## 📦 Formats de fichiers PS4

| Format | Extension | Description |
|---|---|---|
| **PKG** | `.pkg` | Archive chiffrée/fPKG contenant le jeu complet (`Sc0` + `Image0`) |
| **SELF** | `.bin`, `.prx`, `.self` | Signed ELF (header `0x4F153D1D` + segments ELF64) |
| **SFO** | `param.sfo` | Métadonnées du jeu (`TITLE`, `TITLE_ID`, `APP_VER`, etc.) |
| **PRX** | `.prx` | Bibliothèques dynamiques PS4 (`sce_module/`) |

---

## 🔑 NIDs (Name Identifiers)

Les symboles exportés/importés dans les binaires PS4 ne sont pas nommés en clair :
1. `SHA1(nom_symbole + suffixe_ps4)`
2. Les 8 premiers octets (little-endian `uint64_t`)
3. Encodés en Base64 custom PS4 (11 caractères + `#` + `lib_id` + `#` + `mod_id`)

---

## 🔗 Liens
- [[README Projet]] — Retour au projet
- [[Architecture Technique]] — Détails d'implémentation
