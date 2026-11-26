# 🎮 ORBIS EMU — Accueil

> Base de connaissances du projet **orbis_emu** — émulateur PS4 maison.
> **Objectif principal :** Faire tourner *Persona 4 Dancing All Night* parfaitement.

---

## 📌 Navigation rapide

| Dossier | Contenu |
|---|---|
| [[01 - Projet Emulateur/README Projet|📁 Projet Émulateur]] | Architecture, build, roadmap |
| [[02 - ROMs & Jeux/Persona 4 Dancing All Night|🕹️ Persona 4 Dancing]] | État, logs, problèmes |
| [[02 - ROMs & Jeux/Catalogue ROMs|📋 Catalogue ROMs]] | Toutes les ROMs disponibles |
| [[03 - Debug & Logs/Sessions de Debug|🐛 Debug & Logs]] | Logs de sessions, crashs |
| [[04 - Développement/Architecture Technique|⚙️ Architecture Technique]] | Code source, modules |
| [[05 - Ressources/Références PS4|📚 Références]] | Docs PS4, ABI, NIDs |

---

## 🚀 Statut Projet

```dataview
table statut, dernière_modif
from "02 - ROMs & Jeux"
sort file.name asc
```

---

## ⚡ Dernières actions

- [ ] Build orbis_emu (MinGW / CMake)
- [ ] Tester Persona 4 Dancing (`.pkg` → `eboot.bin`)
- [ ] Identifier les stubs/syscalls manquants
- [ ] Implémenter les fonctions critiques pour P4D

---

*Vault créé le 2026-11-25 | orbis_emu MVP*
