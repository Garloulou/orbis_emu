# Orbis Emu — Direction Artistique (Brand Guidelines)

Ce document définit l'identité visuelle officielle d'**Orbis Emu** (dépôt GitHub, interface CustomTkinter, Discord Rich Presence et documentation).

---

## 1. Logo & Bannière

| Asset | Fichier | Dimensions | Usage |
|---|---|---|---|
| **Icône / Logo carré** | [`orbis_logo.png`](orbis_logo.png) | `512 × 512` px (PNG) | Icône d'application, avatar GitHub, Discord Rich Presence (`orbis_logo`), favicon |
| **Bannière d'en-tête** | [`orbis_banner.png`](orbis_banner.png) | `1280 × 360` px (PNG) | En-tête du `README.md`, présentations, releases GitHub |

### Symbolique
- **Anneau orbital brisé (`#0070D1`)** : référence directe au nom *Orbis* (OS de la PlayStation 4) et à la continuité d'exécution.
- **Noyau géométrique scindé (`#E8ECF2` / `#1484E6`)** : évoque le prisme / la couche d'abstraction binaire (pont ABI Win64 ↔ System V AMD64 et traduction GCN → D3D11).

### Règles d'utilisation
- Conserver une marge de respiration minimale équivalente à `15 %` de la largeur du logo.
- Utiliser exclusivement sur fond sombre (`#111318` ou `#161920`).
- Ne pas ajouter d'effets 3D, d'ombres portées lourdes ou de dégradés néon autour du symbole.

---

## 2. Palette de couleurs

La palette s'inspire des émulateurs desktop modernes (RPCS3, DuckStation, PCSX2) : surfaces neutres très lisibles, bordures nettes de `1 px`, et un bleu PlayStation réservé aux actions principales et à l'état actif.

| Rôle | Hex | Aperçu | Usage |
|---|---|---|---|
| **Background (`BG`)** | `#111318` | `rgb(17, 19, 24)` | Fond principal de la fenêtre |
| **Sidebar (`SIDEBAR`)** | `#161920` | `rgb(22, 25, 32)` | Barre de navigation latérale |
| **Surface (`SURFACE`)** | `#1B1F28` | `rgb(27, 31, 40)` | Cartes de jeux, panneaux, champs de logs |
| **Surface Alt (`SURFACE_ALT`)** | `#232834` | `rgb(35, 40, 52)` | Boutons secondaires, états survolés |
| **Border (`BORDER`)** | `#2A303D` | `rgb(42, 48, 61)` | Bordures `1 px` des cartes et séparateurs |
| **Accent primaire (`PS_BLUE`)** | `#0070D1` | `rgb(0, 112, 209)` | Bouton *Lancer*, sélection active, anneau du logo |
| **Accent survol (`PS_BLUE_HOVER`)** | `#1484E6` | `rgb(20, 132, 230)` | État hover du bouton principal et facette droite du noyau |
| **Texte principal (`FG`)** | `#E8ECF2` | `rgb(232, 236, 242)` | Titres, libellés principaux |
| **Texte secondaire (`FG_DIM`)** | `#8E96A4` | `rgb(142, 150, 164)` | Métadonnées (`CUSA`, formats, chemins, descriptions) |
| **Succès (`GREEN`)** | `#22C55E` | `rgb(34, 197, 94)` | Modules valides, session active |
| **Avertissement (`YELLOW`)** | `#EAB308` | `rgb(234, 179, 8)` | Modules conservés en HLE |
| **Erreur / Stop (`RED`)** | `#DC2626` | `rgb(220, 38, 38)` | Bouton *Arrêter*, erreurs critiques |

---

## 3. Typographie & Composants UI

- **Interface** : `Segoe UI` (`22 px Bold` titres de page, `13 px` navigation/actions, `12 px Bold` titres de cartes, `10–11 px` métadonnées).
- **Journaux & code** : `Consolas` (`11 px`).
- **Rayons & bordures** :
  - Cartes et conteneurs : `corner_radius = 8`, `border_width = 1` (`2 px` `#0070D1` à la sélection).
  - Boutons et entrées : `corner_radius = 6`.
  - Navigation latérale : libellés textuels sobres sans émojis décoratifs.
