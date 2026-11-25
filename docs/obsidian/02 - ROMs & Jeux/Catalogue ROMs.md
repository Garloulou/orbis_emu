---
dernière_modif: 2026-11-25
---

# 📋 Catalogue ROMs PS4

## Jeux disponibles

| Jeu | Title ID | Chemin | Format | Statut |
|---|---|---|---|---|
| **Persona 4 Dancing All Night** (Undub) | CUSA12811 | `ROMS PS4\Persona 4 - Dancing All Night (Undub)\` | `.pkg` | 🔴 Test en cours |
| **Sonic Mania** | CUSA07023 | `ROMS PS4\Sonic Mania [CUSA07023]\` | `.pkg` | ⚪ Non testé |
| **Morbid: The Seven Acolytes** | CUSA20472 | `ROMS PS4\Morbid.The.Seven.Acolytes.v1.05.PS4-CUSA20472\` | `.pkg` | ⚪ Non testé |

---

## 📊 Priorités de Test

```
P0 — Persona 4 Dancing All Night  ← OBJECTIF PRINCIPAL
P1 — Sonic Mania                  ← Test de référence (jeu simple 2D)
P2 — Morbid: The Seven Acolytes   ← Test secondaire
```

> [!TIP]
> **Sonic Mania** est un excellent jeu de référence pour tester l'émulateur car c'est un jeu 2D relativement simple qui utilise moins de syscalls GPU complexes.

---

## 🔧 Extraction PKG

Tous les jeux sont en format `.pkg`. Procédure d'extraction :

### Option 1 : ps4-pkg-tool (Python)
```bash
python ps4_pkg_tool.py extract <fichier.pkg> <dossier_sortie>
```

### Option 2 : orbis-pub-chk
```bash
orbis-pub-chk -x <fichier.pkg>
```

### Résultat attendu
Après extraction, le dossier doit contenir :
- `eboot.bin` — exécutable principal
- `sce_sys/param.sfo` — métadonnées
- `sce_module/*.prx` — modules système

---

## 🔗 Fiches détaillées
- [[Persona 4 Dancing All Night]] — Fiche complète P4D
