#!/usr/bin/env python3
"""Orbis Emu - interface graphique (frontend) de l'emulateur PS4.

Pages : Bibliotheque (grille de jaquettes / liste), Modules systeme (installation
guidee des .sprx du firmware), Stockage (emplacements utilises par l'emulateur),
Parametres, Journal. Un assistant guide la premiere configuration.
"""
import json
import os
import queue
import re
import shutil
import struct
import subprocess
import sys
import threading
import time
import tkinter as tk
import zipfile
from pathlib import Path
from tkinter import filedialog, messagebox, ttk

APP_NAME = "Orbis Emu"
CONFIG_FILE = Path(os.environ.get("ORBIS_LAUNCHER_CONFIG") or Path(__file__).with_name("launcher_config.json"))
REPO_ROOT = Path(__file__).resolve().parent.parent
CUSA_RE = re.compile(r"((?:CUSA|NPXX|PCJS|PLJS|PCAS|PLAS)\d{5})", re.IGNORECASE)

# Sous-dossiers du dossier de stockage Orbis
STORAGE_LAYOUT = {
    "games_dir": ("games", "Jeux", "Jeux extraits (dossiers avec eboot.bin) et fichiers .pkg."),
    "pkg_cache": ("pkg_cache", "Cache PKG", "Jeux extraits automatiquement depuis les .pkg au lancement."),
    "user_dir": ("user", "Données utilisateur", "Sauvegardes et données de chaque jeu (un dossier par Title ID)."),
    "sysmodules_dir": ("sys_modules", "Modules système", "Modules .sprx déchiffrés du firmware PS4."),
    "logs_dir": ("logs", "Journaux", "Journaux de chaque session de jeu."),
}

# Modules systeme connus : (nom, description, recommande, toujours en HLE)
KNOWN_SYSMODULES = [
    # Utilises automatiquement (liste blanche de l'emulateur, mode "recommended")
    ("libSceNgs2", "Moteur audio : son de nombreux jeux (ex : Mega Man Legacy Collection)", True, False),
    ("libScePngDec", "Décodage d'images PNG", True, False),
    ("libSceJson", "Analyse JSON", True, False),
    ("libSceJson2", "Analyse JSON (v2)", True, False),
    ("libSceFont", "Rendu de polices", True, False),
    ("libSceFontFt", "Rendu de polices (FreeType)", True, False),
    ("libSceXml", "Analyse XML", True, False),
    ("libSceUlt", "Threads utilisateur légers", True, False),
    ("libSceCesCs", "Conversion d'encodages de caractères", False, False),
    ("libSceFreeTypeOt", "FreeType (OpenType)", False, False),
    ("libScePngEnc", "Encodage PNG", False, False),
    ("libSceJpegDec", "Décodage JPEG", False, False),
    ("libSceZlib", "Compression zlib", False, False),
    # Toujours emules (HLE) : services systeme, materiel
    ("libSceFiber", "Fibres : émulé (HLE)", False, True),
    ("libSceRtc", "Horloge : émulée (HLE)", False, True),
    ("libSceLibcInternal", "libc interne : émulée (HLE)", False, True),
    ("libkernel", "Noyau : toujours émulé (HLE)", False, True),
    ("libSceGnmDriver", "GPU : toujours émulé (HLE)", False, True),
    ("libSceVideoOut", "Sortie vidéo : toujours émulée (HLE)", False, True),
    ("libSceAudioOut", "Sortie audio : toujours émulée (HLE)", False, True),
    ("libSceAjm", "Décodeur audio matériel : toujours émulé (HLE)", False, True),
    ("libScePad", "Manette : toujours émulée (HLE)", False, True),
]
HLE_ONLY = {m[0].lower() for m in KNOWN_SYSMODULES if m[3]}


# ---------------------------------------------------------------------------
# Utilitaires
# ---------------------------------------------------------------------------
def format_size(num_bytes: float) -> str:
    if num_bytes <= 0:
        return "—"
    for unit in ("o", "Ko", "Mo", "Go"):
        if num_bytes < 1024.0:
            return f"{num_bytes:.1f} {unit}" if unit in ("Mo", "Go") else f"{int(num_bytes)} {unit}"
        num_bytes /= 1024.0
    return f"{num_bytes:.1f} To"


def dir_size(path: Path) -> int:
    total = 0
    try:
        for dp, _, files in os.walk(path):
            for f in files:
                try:
                    total += (Path(dp) / f).stat().st_size
                except OSError:
                    pass
    except OSError:
        pass
    return total


def parse_param_sfo(sfo_path: Path) -> dict[str, str]:
    """Metadonnees texte (TITLE, TITLE_ID, APP_VER...) d'un param.sfo PS4."""
    info: dict[str, str] = {}
    try:
        data = sfo_path.read_bytes()
        if len(data) < 20 or data[:4] != b"\x00PSF":
            return info
        _, _, key_table_off, data_table_off, num_entries = struct.unpack_from("<4sIIII", data, 0)
        for i in range(num_entries):
            entry_off = 20 + i * 16
            if entry_off + 16 > len(data):
                break
            key_off, fmt, data_len, _, data_off = struct.unpack_from("<HHIII", data, entry_off)
            k_start = key_table_off + key_off
            k_end = data.find(b"\x00", k_start)
            if k_end == -1:
                continue
            key = data[k_start:k_end].decode("utf-8", errors="ignore")
            if fmt == 0x0204:
                v_start = data_table_off + data_off
                raw_val = data[v_start: v_start + data_len].split(b"\x00", 1)[0]
                info[key] = raw_val.decode("utf-8", errors="ignore").strip()
    except Exception:
        pass
    return info


def clean_pkg_title(stem: str, title_id: str) -> str:
    name = stem
    if title_id:
        name = re.sub(rf"[_\-\[\(]*{re.escape(title_id)}[\]\)]*[_\-]*", " ", name, flags=re.IGNORECASE)
    name = re.sub(r"^[A-Z]{2}\d{4}-", "", name)
    name = re.sub(r"_\d{2}-[A-Z0-9]+-A\d+-V\d+$", "", name, flags=re.IGNORECASE)
    name = re.sub(r"\.v\d+\.\d+.*$", "", name, flags=re.IGNORECASE)
    name = name.replace("_", " ").replace(".", " ").strip(" -_")
    return re.sub(r"\s{2,}", " ", name) or stem


def module_file_status(path: Path) -> tuple[bool, str]:
    """(utilisable, description) d'un fichier .sprx / .prx."""
    try:
        with open(path, "rb") as f:
            head = f.read(0x20 + 0x20 * 64)
    except OSError as exc:
        return False, f"illisible ({exc})"
    if head[:4] == b"\x7fELF":
        return True, "ELF déchiffré"
    if head[:4] == b"\x4f\x15\x3d\x1d":
        nseg = struct.unpack_from("<H", head, 0x18)[0] if len(head) >= 0x1A else 0
        for i in range(min(nseg, 64)):
            off = 0x20 + i * 0x20
            if off + 8 > len(head):
                break
            flags = struct.unpack_from("<Q", head, off)[0]
            if flags & 0x2:
                return False, "SELF chiffré (à déchiffrer d'abord)"
        return True, "SELF déchiffré"
    return False, "format inconnu"


def default_storage_root() -> Path:
    docs = Path(os.environ.get("USERPROFILE", str(Path.home()))) / "Documents"
    return (docs if docs.is_dir() else Path.home()) / "OrbisEmu"


def find_emulator() -> str:
    exe = "orbis_emu.exe" if sys.platform == "win32" else "orbis_emu"
    for cand in (REPO_ROOT / "build" / exe, Path(__file__).resolve().parent / exe, Path.cwd() / exe,
                 REPO_ROOT / exe):
        if cand.is_file():
            return str(cand)
    return ""


def open_in_explorer(path: Path) -> None:
    try:
        path.mkdir(parents=True, exist_ok=True)
        if sys.platform == "win32":
            os.startfile(str(path))  # type: ignore[attr-defined]
        elif sys.platform == "darwin":
            subprocess.Popen(["open", str(path)])
        else:
            subprocess.Popen(["xdg-open", str(path)])
    except Exception as exc:
        messagebox.showerror(APP_NAME, f"Impossible d'ouvrir {path} :\n{exc}")


# ---------------------------------------------------------------------------
# Configuration
# ---------------------------------------------------------------------------
class Config:
    DEFAULTS = {
        "emu_path": "",
        "storage_root": "",
        "games_dir": "",
        "extra_game_dirs": [],
        "pkg_cache": "",
        "user_dir": "",
        "sysmodules_dir": "",
        "logs_dir": "",
        "sysmodules": False,
        "discord": True,
        "gcn_pipeline": True,
        "save_logs": True,
        "view": "grid",
        "first_run_done": False,
        "extra_pkgs": [],
    }

    def __init__(self) -> None:
        self.data: dict = dict(self.DEFAULTS)
        if CONFIG_FILE.exists():
            try:
                loaded = json.loads(CONFIG_FILE.read_text(encoding="utf-8-sig"))
                self.data.update(loaded)
                # Ancienne config du launcher : roms_dir -> dossier de jeux supplementaire
                old = loaded.get("roms_dir")
                if old and old not in self.data["extra_game_dirs"]:
                    self.data["extra_game_dirs"].append(old)
                    self.data.pop("roms_dir", None)
                    self.data["first_run_done"] = bool(loaded.get("emu_path"))
            except Exception:
                pass
        if not self.data.get("emu_path") or not Path(self.data["emu_path"]).is_file():
            self.data["emu_path"] = find_emulator() or self.data.get("emu_path", "")

    def __getitem__(self, k):
        return self.data.get(k, self.DEFAULTS.get(k))

    def __setitem__(self, k, v) -> None:
        self.data[k] = v

    def storage(self, key: str) -> Path:
        """Chemin effectif d'un emplacement (personnalise ou sous-dossier du stockage)."""
        custom = str(self.data.get(key) or "").strip()
        if custom:
            return Path(custom)
        root = Path(self.data.get("storage_root") or default_storage_root())
        return root / STORAGE_LAYOUT[key][0]

    def save(self) -> None:
        try:
            CONFIG_FILE.write_text(json.dumps(self.data, indent=2, ensure_ascii=False), encoding="utf-8")
        except Exception:
            pass


# ---------------------------------------------------------------------------
# Application
# ---------------------------------------------------------------------------
class OrbisApp:
    BG = "#0b0f19"
    SIDEBAR = "#0e1424"
    SURFACE = "#131a2a"
    SURFACE_ALT = "#1a2338"
    BORDER = "#24304a"
    FG = "#e6edf7"
    FG_DIM = "#8b9bb4"
    PS_BLUE = "#0070d1"
    PS_BLUE_HOVER = "#1a88ea"
    CYAN = "#38bdf8"
    GREEN = "#34d399"
    YELLOW = "#fbbf24"
    RED = "#ef4444"

    def __init__(self, root: tk.Tk) -> None:
        self.root = root
        self.cfg = Config()
        self.root.title(f"{APP_NAME} — Émulateur PlayStation 4")
        self.root.geometry("1240x780")
        self.root.minsize(980, 620)

        self.process: subprocess.Popen | None = None
        self.log_queue: queue.Queue[str] = queue.Queue()
        self.games: list[dict] = []
        self.selected: dict | None = None
        self.images: dict[str, tk.PhotoImage] = {}
        self.card_widgets: list[tuple[tk.Frame, dict]] = []
        self.log_file = None
        self.run_started = 0.0

        self.search_var = tk.StringVar()
        self.status_var = tk.StringVar(value="Prêt.")
        self.run_var = tk.StringVar(value="")

        self._setup_style()
        self._build_shell()
        self._build_pages()
        self.show_page("library")

        self.search_var.trace_add("write", lambda *_: self._render_library())
        self.root.protocol("WM_DELETE_WINDOW", self._on_close)
        self.root.bind("<F5>", lambda _: self.scan_games())
        self._poll_logs()

        if not self.cfg["first_run_done"]:
            self.root.after(300, self.run_wizard)
        else:
            self.root.after(100, self.scan_games)

    # ------------------------------------------------------------------ style
    def _setup_style(self) -> None:
        self.root.configure(bg=self.BG)
        s = ttk.Style(self.root)
        s.theme_use("clam")
        s.configure(".", background=self.BG, foreground=self.FG, fieldbackground=self.SURFACE, bordercolor=self.BORDER,
                    font=("Segoe UI", 9))
        s.configure("TFrame", background=self.BG)
        s.configure("Card.TFrame", background=self.SURFACE)
        s.configure("Side.TFrame", background=self.SIDEBAR)
        s.configure("TLabel", background=self.BG, foreground=self.FG)
        s.configure("Card.TLabel", background=self.SURFACE, foreground=self.FG)
        s.configure("Dim.TLabel", background=self.SURFACE, foreground=self.FG_DIM)
        s.configure("DimBg.TLabel", background=self.BG, foreground=self.FG_DIM)
        s.configure("H1.TLabel", background=self.BG, foreground="#ffffff", font=("Segoe UI", 18, "bold"))
        s.configure("H2.TLabel", background=self.SURFACE, foreground="#ffffff", font=("Segoe UI", 11, "bold"))
        s.configure("Logo.TLabel", background=self.SIDEBAR, foreground="#ffffff", font=("Segoe UI", 16, "bold"))
        s.configure("LogoSub.TLabel", background=self.SIDEBAR, foreground=self.CYAN, font=("Segoe UI", 8))
        s.configure("Status.TLabel", background=self.SIDEBAR, foreground=self.FG_DIM)
        s.configure("TEntry", fieldbackground=self.BG, foreground=self.FG, insertcolor=self.FG, padding=(8, 5))
        s.configure("TButton", background=self.SURFACE_ALT, foreground=self.FG, padding=(12, 6), focusthickness=0)
        s.map("TButton", background=[("disabled", "#222b3e"), ("active", "#263350")],
              foreground=[("disabled", "#5a6882")])
        s.configure("Accent.TButton", background=self.PS_BLUE, foreground="#ffffff", font=("Segoe UI", 9, "bold"))
        s.map("Accent.TButton", background=[("disabled", "#222b3e"), ("active", self.PS_BLUE_HOVER)])
        s.configure("Danger.TButton", background=self.RED, foreground="#ffffff", font=("Segoe UI", 9, "bold"))
        s.map("Danger.TButton", background=[("disabled", "#222b3e"), ("active", "#dc2626")])
        s.configure("Nav.TButton", background=self.SIDEBAR, foreground=self.FG_DIM, anchor="w", padding=(18, 10),
                    font=("Segoe UI", 10), borderwidth=0)
        s.map("Nav.TButton", background=[("active", "#17203a")], foreground=[("active", "#ffffff")])
        s.configure("NavOn.TButton", background="#17203a", foreground="#ffffff", anchor="w", padding=(18, 10),
                    font=("Segoe UI", 10, "bold"), borderwidth=0)
        s.configure("TCheckbutton", background=self.SURFACE, foreground=self.FG)
        s.map("TCheckbutton", background=[("active", self.SURFACE)])
        s.configure("Treeview", background=self.SURFACE, foreground=self.FG, fieldbackground=self.SURFACE, rowheight=28)
        s.configure("Treeview.Heading", background=self.SURFACE_ALT, foreground=self.CYAN, font=("Segoe UI", 9, "bold"))
        s.map("Treeview", background=[("selected", self.PS_BLUE)], foreground=[("selected", "#ffffff")])
        s.configure("Vertical.TScrollbar", background=self.SURFACE_ALT, troughcolor=self.BG, arrowcolor=self.FG_DIM)
        s.configure("Horizontal.TProgressbar", background=self.PS_BLUE, troughcolor=self.SURFACE_ALT)

    # ------------------------------------------------------------------ squelette
    def _build_shell(self) -> None:
        side = ttk.Frame(self.root, style="Side.TFrame", width=210)
        side.pack(side=tk.LEFT, fill=tk.Y)
        side.pack_propagate(False)
        ttk.Label(side, text="ORBIS EMU", style="Logo.TLabel").pack(anchor="w", padx=18, pady=(18, 0))
        ttk.Label(side, text="Émulateur PlayStation 4", style="LogoSub.TLabel").pack(anchor="w", padx=18, pady=(0, 18))

        self.nav_buttons: dict[str, ttk.Button] = {}
        for key, label in (("library", "🎮  Bibliothèque"), ("sysmodules", "🧩  Modules système"),
                           ("storage", "💾  Stockage"), ("settings", "⚙  Paramètres"), ("log", "📜  Journal")):
            b = ttk.Button(side, text=label, style="Nav.TButton", command=lambda k=key: self.show_page(k))
            b.pack(fill=tk.X)
            self.nav_buttons[key] = b

        ttk.Frame(side, style="Side.TFrame").pack(fill=tk.BOTH, expand=True)
        ttk.Button(side, text="✨  Assistant", style="Nav.TButton", command=self.run_wizard).pack(fill=tk.X)
        ttk.Label(side, textvariable=self.run_var, style="Status.TLabel", wraplength=180).pack(anchor="w", padx=18, pady=(6, 4))
        ttk.Label(side, textvariable=self.status_var, style="Status.TLabel", wraplength=180).pack(anchor="w", padx=18, pady=(0, 14))

        self.main = ttk.Frame(self.root)
        self.main.pack(side=tk.LEFT, fill=tk.BOTH, expand=True)

    def _build_pages(self) -> None:
        self.pages: dict[str, ttk.Frame] = {}
        for key, builder in (("library", self._build_library), ("sysmodules", self._build_sysmodules),
                             ("storage", self._build_storage), ("settings", self._build_settings),
                             ("log", self._build_log)):
            frame = ttk.Frame(self.main, padding=(22, 16))
            builder(frame)
            self.pages[key] = frame

    def show_page(self, key: str) -> None:
        for k, f in self.pages.items():
            f.pack_forget()
            self.nav_buttons[k].configure(style="Nav.TButton")
        self.pages[key].pack(fill=tk.BOTH, expand=True)
        self.nav_buttons[key].configure(style="NavOn.TButton")
        if key == "sysmodules":
            self.refresh_sysmodules()
        elif key == "storage":
            self.refresh_storage()

    # ------------------------------------------------------------------ bibliotheque
    def _build_library(self, page: ttk.Frame) -> None:
        top = ttk.Frame(page)
        top.pack(fill=tk.X)
        ttk.Label(top, text="Bibliothèque", style="H1.TLabel").pack(side=tk.LEFT)
        self.count_lbl = ttk.Label(top, text="", style="DimBg.TLabel")
        self.count_lbl.pack(side=tk.LEFT, padx=12, pady=(8, 0))

        bar = ttk.Frame(page)
        bar.pack(fill=tk.X, pady=(12, 10))
        self.btn_play = ttk.Button(bar, text="▶  Jouer", style="Accent.TButton", command=self.launch_selected)
        self.btn_play.pack(side=tk.LEFT)
        self.btn_stop = ttk.Button(bar, text="■  Arrêter", style="Danger.TButton", command=self.stop_process,
                                   state=tk.DISABLED)
        self.btn_stop.pack(side=tk.LEFT, padx=(8, 0))
        ttk.Button(bar, text="➕  Ajouter un jeu / PKG…", command=self.add_game_files).pack(side=tk.LEFT, padx=(16, 0))
        ttk.Button(bar, text="📁  Ajouter un dossier…", command=self.add_game_dir).pack(side=tk.LEFT, padx=(8, 0))
        ttk.Button(bar, text="↻", width=3, command=self.scan_games).pack(side=tk.LEFT, padx=(8, 0))

        self.view_btn = ttk.Button(bar, text="☰ Liste" if self.cfg["view"] == "grid" else "▦ Grille",
                                   command=self.toggle_view)
        self.view_btn.pack(side=tk.RIGHT)
        ttk.Entry(bar, textvariable=self.search_var, width=28).pack(side=tk.RIGHT, padx=(0, 8))
        ttk.Label(bar, text="🔎", style="DimBg.TLabel").pack(side=tk.RIGHT, padx=(0, 4))

        self.lib_area = ttk.Frame(page, style="Card.TFrame")
        self.lib_area.pack(fill=tk.BOTH, expand=True)

        # Grille (canvas defilant)
        self.grid_canvas = tk.Canvas(self.lib_area, bg=self.SURFACE, highlightthickness=0)
        self.grid_scroll = ttk.Scrollbar(self.lib_area, orient=tk.VERTICAL, command=self.grid_canvas.yview)
        self.grid_canvas.configure(yscrollcommand=self.grid_scroll.set)
        self.grid_inner = tk.Frame(self.grid_canvas, bg=self.SURFACE)
        self.grid_window = self.grid_canvas.create_window((0, 0), window=self.grid_inner, anchor="nw")
        self.grid_inner.bind("<Configure>", lambda e: self.grid_canvas.configure(scrollregion=self.grid_canvas.bbox("all")))
        self.grid_canvas.bind("<Configure>", self._on_grid_resize)
        self.grid_canvas.bind_all("<MouseWheel>", self._on_mousewheel)

        # Liste
        cols = ("title_id", "title", "type", "version", "size", "path")
        self.tree = ttk.Treeview(self.lib_area, columns=cols, show="headings", selectmode="browse")
        for c, t, w in (("title_id", "Title ID", 100), ("title", "Jeu", 300), ("type", "Format", 90),
                        ("version", "Version", 70), ("size", "Taille", 90), ("path", "Emplacement", 420)):
            self.tree.heading(c, text=t)
            self.tree.column(c, width=w, anchor="w" if c in ("title", "path") else "center",
                             stretch=c in ("title", "path"))
        self.tree.bind("<<TreeviewSelect>>", self._on_tree_select)
        self.tree.bind("<Double-1>", lambda _: self.launch_selected())
        self.tree.bind("<Button-3>", self._on_tree_menu)

        self.empty_lbl = tk.Label(self.lib_area, bg=self.SURFACE, fg=self.FG_DIM, font=("Segoe UI", 11), justify="center",
                                  text="Aucun jeu trouvé.\n\nAjoute un dossier de jeux (eboot.bin) ou des fichiers .pkg\n"
                                       "avec les boutons ci-dessus, ou lance l'assistant de configuration.")
        self._last_cols = 0

    def _on_mousewheel(self, e) -> None:
        if self.pages["library"].winfo_ismapped() and self.cfg["view"] == "grid":
            self.grid_canvas.yview_scroll(int(-e.delta / 120), "units")

    def _on_grid_resize(self, e) -> None:
        self.grid_canvas.itemconfigure(self.grid_window, width=e.width)
        cols = max(1, (e.width - 8) // 192)
        if cols != self._last_cols:
            self._last_cols = cols
            self._layout_cards()

    def toggle_view(self) -> None:
        self.cfg["view"] = "list" if self.cfg["view"] == "grid" else "grid"
        self.view_btn.configure(text="☰ Liste" if self.cfg["view"] == "grid" else "▦ Grille")
        self.cfg.save()
        self._render_library()

    def game_dirs(self) -> list[Path]:
        dirs = [self.cfg.storage("games_dir"), self.cfg.storage("pkg_cache")]
        dirs += [Path(d) for d in self.cfg["extra_game_dirs"]]
        out, seen = [], set()
        for d in dirs:
            key = str(d).lower()
            if key not in seen and d.is_dir():
                seen.add(key)
                out.append(d)
        return out

    def scan_games(self) -> None:
        self.status_var.set("Recherche des jeux…")
        dirs = self.game_dirs()
        extra_pkgs = [Path(p) for p in self.cfg["extra_pkgs"] if Path(p).is_file()]

        def work() -> None:
            found, seen = [], set()
            for base in dirs:
                for dirpath, dirnames, filenames in os.walk(base):
                    dirnames[:] = [d for d in dirnames if d.lower() not in {"sce_module", "sce_sys", ".git", "_emu_vfs"}]
                    cur = Path(dirpath)
                    for fname in filenames:
                        low = fname.lower()
                        if low == "eboot.bin" or low.endswith(".pkg") or low.endswith(".elf") or low.endswith(".self"):
                            p = cur / fname
                            if str(p).lower() not in seen:
                                seen.add(str(p).lower())
                                found.append(self._describe(p))
            for p in extra_pkgs:
                if str(p).lower() not in seen:
                    seen.add(str(p).lower())
                    found.append(self._describe(p))
            found.sort(key=lambda g: (g["title"].lower(), g["type"]))
            self.log_queue.put(("__SCAN_DONE__", found))  # type: ignore[arg-type]

        threading.Thread(target=work, daemon=True).start()

    def _describe(self, p: Path) -> dict:
        ext = p.suffix.lower()
        try:
            size = p.stat().st_size if ext == ".pkg" else 0
        except OSError:
            size = 0
        g = {"path": str(p), "type": "", "title": p.stem, "title_id": "", "version": "", "icon": "", "size": size,
             "root": str(p.parent)}
        if ext == ".pkg":
            m = CUSA_RE.search(p.name) or CUSA_RE.search(p.parent.name)
            g["title_id"] = m.group(1).upper() if m else ""
            g["title"] = clean_pkg_title(p.stem, g["title_id"])
            g["type"] = "PKG"
        else:
            sfo = parse_param_sfo(p.parent / "sce_sys" / "param.sfo")
            g["title_id"] = sfo.get("TITLE_ID", "")
            if not g["title_id"]:
                m = CUSA_RE.search(str(p.parent))
                g["title_id"] = m.group(1).upper() if m else ""
            g["title"] = sfo.get("TITLE") or (p.parent.name if p.name.lower() == "eboot.bin" else p.stem)
            g["version"] = sfo.get("APP_VER", "")
            g["type"] = "Jeu" if p.name.lower() == "eboot.bin" else ext.lstrip(".").upper()
            icon = p.parent / "sce_sys" / "icon0.png"
            if icon.is_file():
                g["icon"] = str(icon)
        return g

    def _filtered(self) -> list[dict]:
        q = self.search_var.get().strip().lower()
        return [g for g in self.games if not q or q in g["title"].lower() or q in g["title_id"].lower()]

    def _render_library(self) -> None:
        games = self._filtered()
        self.count_lbl.configure(text=f"{len(games)} jeu(x)")
        for w in (self.grid_canvas, self.grid_scroll, self.tree, self.empty_lbl):
            w.pack_forget()
        if not games:
            self.empty_lbl.pack(fill=tk.BOTH, expand=True)
            return
        if self.cfg["view"] == "grid":
            self.grid_scroll.pack(side=tk.RIGHT, fill=tk.Y)
            self.grid_canvas.pack(side=tk.LEFT, fill=tk.BOTH, expand=True)
            self._build_cards(games)
        else:
            self.tree.pack(fill=tk.BOTH, expand=True)
            self.tree.delete(*self.tree.get_children())
            for i, g in enumerate(games):
                self.tree.insert("", tk.END, iid=str(i), values=(g["title_id"] or "—", g["title"], g["type"],
                                                                 g["version"] or "—", format_size(g["size"]), g["path"]))
            self._tree_games = games

    def _icon_for(self, g: dict) -> tk.PhotoImage | None:
        path = g.get("icon")
        if not path:
            return None
        if path not in self.images:
            try:
                img = tk.PhotoImage(file=path)
                f = max(1, img.width() // 168)
                self.images[path] = img.subsample(f, f) if f > 1 else img
            except Exception:
                self.images[path] = None  # type: ignore[assignment]
        return self.images[path]

    def _build_cards(self, games: list[dict]) -> None:
        for w in self.grid_inner.winfo_children():
            w.destroy()
        self.card_widgets = []
        for g in games:
            card = tk.Frame(self.grid_inner, bg=self.SURFACE_ALT, width=180, height=254, highlightthickness=2,
                            highlightbackground=self.SURFACE_ALT, cursor="hand2")
            card.pack_propagate(False)
            img = self._icon_for(g)
            if img is not None:
                art = tk.Label(card, image=img, bg=self.SURFACE_ALT)
            else:
                letters = "".join(w[0] for w in g["title"].split()[:2]).upper() or "?"
                art = tk.Label(card, text=letters, bg="#1f2b47", fg=self.CYAN, font=("Segoe UI", 34, "bold"),
                               width=6, height=3)
            art.pack(pady=(6, 4))
            title = g["title"] if len(g["title"]) <= 44 else g["title"][:42] + "…"
            name = tk.Label(card, text=title, bg=self.SURFACE_ALT, fg=self.FG, font=("Segoe UI", 9, "bold"),
                            wraplength=164, justify="center")
            name.pack(padx=6)
            sub = tk.Label(card, text=f"{g['title_id'] or 'Homebrew'} • {g['type']}", bg=self.SURFACE_ALT,
                           fg=self.FG_DIM, font=("Segoe UI", 8))
            sub.pack(side=tk.BOTTOM, pady=(0, 6))
            for w in (card, art, name, sub):
                w.bind("<Button-1>", lambda _e, gg=g: self._select(gg))
                w.bind("<Double-1>", lambda _e, gg=g: (self._select(gg), self.launch_selected()))
                w.bind("<Button-3>", lambda e, gg=g: (self._select(gg), self._game_menu(e)))
            self.card_widgets.append((card, g))
        self._layout_cards()

    def _layout_cards(self) -> None:
        cols = max(1, self._last_cols or 4)
        for i, (card, _) in enumerate(self.card_widgets):
            card.grid(row=i // cols, column=i % cols, padx=8, pady=8, sticky="n")

    def _select(self, g: dict) -> None:
        self.selected = g
        for card, gg in self.card_widgets:
            card.configure(highlightbackground=self.PS_BLUE if gg is g else self.SURFACE_ALT)
        self.status_var.set(f"{g['title']}  ({g['title_id'] or 'Homebrew'})")

    def _on_tree_select(self, _e=None) -> None:
        sel = self.tree.selection()
        if sel:
            self._select(self._tree_games[int(sel[0])])

    def _on_tree_menu(self, e) -> None:
        row = self.tree.identify_row(e.y)
        if row:
            self.tree.selection_set(row)
            self._on_tree_select()
            self._game_menu(e)

    def _game_menu(self, e) -> None:
        g = self.selected
        if not g:
            return
        m = tk.Menu(self.root, tearoff=0, bg=self.SURFACE, fg=self.FG, activebackground=self.PS_BLUE)
        m.add_command(label="▶  Jouer", command=self.launch_selected)
        m.add_separator()
        m.add_command(label="Ouvrir le dossier du jeu", command=lambda: open_in_explorer(Path(g["root"])))
        if g["title_id"]:
            m.add_command(label="Ouvrir les sauvegardes",
                          command=lambda: open_in_explorer(self.cfg.storage("user_dir") / g["title_id"]))
        m.add_command(label="Copier le chemin", command=lambda: (self.root.clipboard_clear(),
                                                                 self.root.clipboard_append(g["path"])))
        if g["path"] in self.cfg["extra_pkgs"]:
            m.add_command(label="Retirer de la bibliothèque", command=lambda: self._remove_pkg(g))
        m.tk_popup(e.x_root, e.y_root)

    def _remove_pkg(self, g: dict) -> None:
        self.cfg["extra_pkgs"] = [p for p in self.cfg["extra_pkgs"] if p != g["path"]]
        self.cfg.save()
        self.scan_games()

    def add_game_files(self) -> None:
        paths = filedialog.askopenfilenames(
            title="Ajouter des jeux PS4",
            filetypes=[("Jeux PS4", "*.pkg *.bin *.elf *.self"), ("Packages PS4", "*.pkg"), ("Tous", "*.*")])
        if not paths:
            return
        copy = messagebox.askyesno(APP_NAME, "Copier ces fichiers dans le dossier « Jeux » du stockage Orbis ?\n\n"
                                             "Oui : copie (le fichier d'origine reste en place).\n"
                                             "Non : simple référence vers l'emplacement actuel.")
        for p in paths:
            p = Path(p)
            if p.name.lower() == "eboot.bin":
                d = str(p.parent)
                if d not in self.cfg["extra_game_dirs"]:
                    self.cfg["extra_game_dirs"].append(d)
            elif copy:
                dest = self.cfg.storage("games_dir")
                dest.mkdir(parents=True, exist_ok=True)
                self._copy_with_progress([(p, dest / p.name)], "Copie des jeux…")
            elif str(p) not in self.cfg["extra_pkgs"]:
                self.cfg["extra_pkgs"].append(str(p))
        self.cfg.save()
        self.scan_games()

    def add_game_dir(self) -> None:
        d = filedialog.askdirectory(title="Dossier contenant des jeux PS4 (eboot.bin / .pkg)")
        if d and d not in self.cfg["extra_game_dirs"]:
            self.cfg["extra_game_dirs"].append(d)
            self.cfg.save()
            self.scan_games()

    # ------------------------------------------------------------------ lancement
    def emu_env(self) -> dict[str, str]:
        env = dict(os.environ)
        env["ORBIS_PKG_CACHE"] = str(self.cfg.storage("pkg_cache"))
        env["ORBIS_USER_DIR"] = str(self.cfg.storage("user_dir"))
        env["ORBIS_SYSMODULES"] = "1" if self.cfg["sysmodules"] else "0"
        env["ORBIS_SYSMODULES_DIR"] = str(self.cfg.storage("sysmodules_dir"))
        env["ORBIS_DISCORD"] = "1" if self.cfg["discord"] else "0"
        if not self.cfg["gcn_pipeline"]:
            env["ORBIS_GCN_PS"] = "0"
        for key in ("pkg_cache", "user_dir"):
            self.cfg.storage(key).mkdir(parents=True, exist_ok=True)
        return env

    def launch_selected(self) -> None:
        if not self.selected:
            messagebox.showinfo(APP_NAME, "Sélectionne d'abord un jeu dans la bibliothèque.")
            return
        self.run_game(self.selected)

    def run_game(self, g: dict) -> None:
        if self.process and self.process.poll() is None:
            messagebox.showwarning(APP_NAME, "Un jeu est déjà en cours. Arrête-le d'abord.")
            return
        emu = Path(self.cfg["emu_path"] or "")
        if not emu.is_file():
            if messagebox.askyesno(APP_NAME, "L'émulateur (orbis_emu.exe) est introuvable.\n\n"
                                             "Ouvrir les paramètres pour le choisir ?"):
                self.show_page("settings")
            return
        env = self.emu_env()
        self.clear_log()
        self.append_log(f"[{APP_NAME}] Lancement : {g['title']} ({g['path']})\n" + "=" * 72 + "\n")
        if self.cfg["save_logs"]:
            try:
                ld = self.cfg.storage("logs_dir")
                ld.mkdir(parents=True, exist_ok=True)
                safe = re.sub(r"[^A-Za-z0-9_.-]+", "_", g["title_id"] or g["title"])[:40]
                self.log_file = open(ld / f"{safe}_{time.strftime('%Y%m%d_%H%M%S')}.log", "w", encoding="utf-8")
            except OSError:
                self.log_file = None
        try:
            self.process = subprocess.Popen([str(emu), g["path"]], cwd=str(emu.parent), env=env,
                                            stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True,
                                            encoding="utf-8", errors="replace", bufsize=1)
        except Exception as exc:
            messagebox.showerror(APP_NAME, f"Impossible de lancer l'émulateur :\n{exc}")
            return
        self.run_started = time.time()
        self.running_title = g["title"]
        self.btn_play.configure(state=tk.DISABLED)
        self.btn_stop.configure(state=tk.NORMAL)

        def worker() -> None:
            try:
                assert self.process and self.process.stdout
                for line in self.process.stdout:
                    self.log_queue.put(line)
                code = self.process.wait()
                self.log_queue.put(f"\n[{APP_NAME}] Fin de l'émulation (code {code}).\n")
            except Exception as exc:
                self.log_queue.put(f"\n[{APP_NAME}][ERREUR] {exc}\n")
            finally:
                self.log_queue.put("__PROCESS_DONE__")

        threading.Thread(target=worker, daemon=True).start()

    def stop_process(self) -> None:
        if self.process and self.process.poll() is None:
            self.process.terminate()

    def _poll_logs(self) -> None:
        try:
            for _ in range(400):
                msg = self.log_queue.get_nowait()
                if isinstance(msg, tuple) and msg[0] == "__SCAN_DONE__":
                    self.games = msg[1]
                    self._render_library()
                    self.status_var.set(f"{len(self.games)} jeu(x) dans la bibliothèque.")
                elif msg == "__PROCESS_DONE__":
                    self.btn_play.configure(state=tk.NORMAL)
                    self.btn_stop.configure(state=tk.DISABLED)
                    self.run_var.set("")
                    if self.log_file:
                        self.log_file.close()
                        self.log_file = None
                else:
                    self.append_log(msg)
                    if self.log_file:
                        self.log_file.write(msg)
        except queue.Empty:
            pass
        if self.process and self.process.poll() is None:
            el = int(time.time() - self.run_started)
            self.run_var.set(f"▶ {getattr(self, 'running_title', '')}\n{el // 60:02d}:{el % 60:02d}")
        self.root.after(50, self._poll_logs)

    # ------------------------------------------------------------------ modules systeme
    def _build_sysmodules(self, page: ttk.Frame) -> None:
        ttk.Label(page, text="Modules système PS4", style="H1.TLabel").pack(anchor="w")
        ttk.Label(page, style="DimBg.TLabel", wraplength=900, justify="left",
                  text="Certains jeux fonctionnent mieux avec les vraies librairies du firmware PS4 (ex : audio "
                       "libSceNgs2 : sans lui, Mega Man Legacy Collection est muet). Elles doivent provenir de TA "
                       "console et être DÉCHIFFRÉES. Sélectionne le dossier de ton dump, les fichiers .sprx ou "
                       "l'archive .zip : Orbis vérifie et installe tout. Seuls les modules « recommandés » "
                       "remplacent l'émulation ; les autres restent émulés (plus stable).").pack(anchor="w", pady=(4, 12))

        bar = ttk.Frame(page)
        bar.pack(fill=tk.X, pady=(0, 10))
        ttk.Button(bar, text="📁  Installer depuis un dossier…", style="Accent.TButton",
                   command=self.install_sysmodules_dir).pack(side=tk.LEFT)
        ttk.Button(bar, text="📦  Installer des fichiers / un .zip…", command=self.install_sysmodules_files).pack(side=tk.LEFT, padx=8)
        ttk.Button(bar, text="Ouvrir le dossier", command=lambda: open_in_explorer(self.cfg.storage("sysmodules_dir"))
                   ).pack(side=tk.LEFT)
        self.sm_enabled = tk.BooleanVar(value=bool(self.cfg["sysmodules"]))
        cb_frame = ttk.Frame(bar, style="Card.TFrame", padding=(10, 4))
        cb_frame.pack(side=tk.RIGHT)
        ttk.Checkbutton(cb_frame, text="Utiliser les modules installés", variable=self.sm_enabled,
                        command=self._toggle_sysmodules).pack()

        frame = ttk.Frame(page, style="Card.TFrame")
        frame.pack(fill=tk.BOTH, expand=True)
        cols = ("module", "statut", "fichier", "role")
        self.sm_tree = ttk.Treeview(frame, columns=cols, show="headings")
        for c, t, w in (("module", "Module", 170), ("statut", "Statut", 170), ("fichier", "Fichier", 190),
                        ("role", "Rôle", 380)):
            self.sm_tree.heading(c, text=t)
            self.sm_tree.column(c, width=w, anchor="w")
        self.sm_tree.tag_configure("ok", foreground=self.GREEN)
        self.sm_tree.tag_configure("missing", foreground=self.FG_DIM)
        self.sm_tree.tag_configure("bad", foreground=self.RED)
        self.sm_tree.tag_configure("hle", foreground=self.YELLOW)
        sb = ttk.Scrollbar(frame, orient=tk.VERTICAL, command=self.sm_tree.yview)
        self.sm_tree.configure(yscrollcommand=sb.set)
        self.sm_tree.pack(side=tk.LEFT, fill=tk.BOTH, expand=True)
        sb.pack(side=tk.RIGHT, fill=tk.Y)
        self.sm_summary = ttk.Label(page, style="DimBg.TLabel")
        self.sm_summary.pack(anchor="w", pady=(8, 0))

    def _toggle_sysmodules(self) -> None:
        self.cfg["sysmodules"] = bool(self.sm_enabled.get())
        self.cfg.save()

    def refresh_sysmodules(self) -> None:
        d = self.cfg.storage("sysmodules_dir")
        files: dict[str, Path] = {}
        if d.is_dir():
            for p in d.iterdir():
                if p.suffix.lower() in (".sprx", ".prx"):
                    files[p.stem.lower()] = p
        self.sm_tree.delete(*self.sm_tree.get_children())
        known = {m[0].lower() for m in KNOWN_SYSMODULES}
        installed = usable = 0
        rows = []
        for name, role, rec, hle in KNOWN_SYSMODULES:
            p = files.get(name.lower())
            if p:
                ok, why = module_file_status(p)
                installed += 1
                if hle:
                    st, tag = "Installé • reste en HLE", "hle"
                elif ok:
                    st, tag = f"✔ Installé ({why})", "ok"
                    usable += 1
                else:
                    st, tag = f"✖ {why}", "bad"
                rows.append((name, st, p.name, role, tag))
            else:
                st = "Recommandé • absent" if rec else ("Émulé (HLE)" if hle else "Absent")
                rows.append((name, st, "—", role, "hle" if hle else "missing"))
        for key, p in sorted(files.items()):
            if key not in known:
                ok, why = module_file_status(p)
                installed += 1
                usable += ok
                rows.append((p.stem, f"✔ {why}" if ok else f"✖ {why}", p.name, "Autre module", "ok" if ok else "bad"))
        for r in rows:
            self.sm_tree.insert("", tk.END, values=r[:4], tags=(r[4],))
        state = "activés" if self.cfg["sysmodules"] else "désactivés (coche la case pour les utiliser)"
        self.sm_summary.configure(text=f"{installed} module(s) installé(s), {usable} utilisable(s) • Modules {state} • {d}")

    def install_sysmodules_dir(self) -> None:
        src = filedialog.askdirectory(title="Dossier du dump firmware (ou dossier contenant des .sprx)")
        if src:
            self._install_modules([p for p in Path(src).rglob("*") if p.suffix.lower() in (".sprx", ".prx")])

    def install_sysmodules_files(self) -> None:
        paths = filedialog.askopenfilenames(title="Modules système PS4 (.sprx, .prx ou archive .zip)",
                                            filetypes=[("Modules PS4 / archive", "*.sprx *.prx *.zip"), ("Tous", "*.*")])
        if not paths:
            return
        files = [Path(p) for p in paths if Path(p).suffix.lower() in (".sprx", ".prx")]
        tmp_dirs = set()
        for z in (Path(p) for p in paths if Path(p).suffix.lower() == ".zip"):
            extracted = self._extract_zip_modules(z)
            tmp_dirs.update(p.parent for p in extracted)
            files += extracted
        try:
            self._install_modules(files)
        finally:
            for d in tmp_dirs:
                shutil.rmtree(d, ignore_errors=True)

    def _extract_zip_modules(self, zpath: Path) -> list[Path]:
        """Extrait les .sprx/.prx d'une archive (ex : 11.00_sys_modules.zip) dans un dossier temporaire."""
        import tempfile
        tmp = Path(tempfile.mkdtemp(prefix="orbis_sysmod_"))
        out: list[Path] = []
        try:
            with zipfile.ZipFile(zpath) as z:
                members = [m for m in z.infolist() if m.filename.lower().endswith((".sprx", ".prx")) and not m.is_dir()]
                win = tk.Toplevel(self.root, bg=self.BG, padx=20, pady=16)
                win.title("Lecture de l'archive…")
                win.transient(self.root)
                ttk.Label(win, text=f"Extraction de {zpath.name}").pack(anchor="w")
                bar = ttk.Progressbar(win, length=420, maximum=max(1, len(members)))
                bar.pack(pady=(8, 0))
                for i, m in enumerate(members):
                    name = Path(m.filename).name  # a plat, sans chemins (pas de ../)
                    dst = tmp / name
                    with z.open(m) as src, open(dst, "wb") as f:
                        shutil.copyfileobj(src, f)
                    out.append(dst)
                    if i % 8 == 0:
                        bar["value"] = i + 1
                        win.update()
                win.destroy()
        except (OSError, zipfile.BadZipFile) as exc:
            messagebox.showerror(APP_NAME, f"Archive illisible :\n{exc}")
        return out

    def _install_modules(self, files: list[Path]) -> None:
        if not files:
            messagebox.showinfo(APP_NAME, "Aucun fichier .sprx / .prx trouvé à cet endroit.")
            return
        dest = self.cfg.storage("sysmodules_dir")
        dest.mkdir(parents=True, exist_ok=True)
        good, bad = [], []
        for p in files:
            ok, why = module_file_status(p)
            (good if ok else bad).append((p, why))
        jobs = [(p, dest / p.name) for p, _ in good]
        if jobs:
            self._copy_with_progress(jobs, "Installation des modules système…")
        self.cfg["sysmodules"] = True
        self.sm_enabled.set(True)
        self.cfg.save()
        self.refresh_sysmodules()
        msg = f"{len(good)} module(s) installé(s) dans :\n{dest}"
        if bad:
            msg += f"\n\n{len(bad)} fichier(s) ignoré(s) :\n" + "\n".join(f"• {p.name} : {w}" for p, w in bad[:12])
            if len(bad) > 12:
                msg += f"\n… et {len(bad) - 12} autre(s)"
        messagebox.showinfo(APP_NAME, msg)

    def _copy_with_progress(self, jobs: list[tuple[Path, Path]], title: str) -> None:
        win = tk.Toplevel(self.root, bg=self.BG, padx=20, pady=16)
        win.title(title)
        win.transient(self.root)
        win.grab_set()
        ttk.Label(win, text=title).pack(anchor="w")
        lbl = ttk.Label(win, text="", style="DimBg.TLabel", width=60)
        lbl.pack(anchor="w", pady=(6, 6))
        bar = ttk.Progressbar(win, length=420, maximum=max(1, len(jobs)))
        bar.pack()
        for i, (src, dst) in enumerate(jobs):
            lbl.configure(text=src.name)
            win.update()
            try:
                if src.resolve() != dst.resolve():
                    shutil.copy2(src, dst)
            except OSError as exc:
                self.append_log(f"[{APP_NAME}] Copie impossible {src} : {exc}\n")
            bar["value"] = i + 1
        win.destroy()

    # ------------------------------------------------------------------ stockage
    def _build_storage(self, page: ttk.Frame) -> None:
        ttk.Label(page, text="Stockage", style="H1.TLabel").pack(anchor="w")
        ttk.Label(page, style="DimBg.TLabel", wraplength=900, justify="left",
                  text="Choisis où Orbis range ses fichiers. Par défaut, tout est regroupé dans un seul dossier ; "
                       "chaque emplacement peut aussi être placé ailleurs (ex : les jeux sur un autre disque).").pack(
            anchor="w", pady=(4, 12))
        rootc = ttk.Frame(page, style="Card.TFrame", padding=14)
        rootc.pack(fill=tk.X)
        rootc.columnconfigure(1, weight=1)
        ttk.Label(rootc, text="Dossier Orbis", style="H2.TLabel").grid(row=0, column=0, sticky="w", padx=(0, 12))
        self.root_var = tk.StringVar()
        ttk.Entry(rootc, textvariable=self.root_var, state="readonly").grid(row=0, column=1, sticky="ew")
        ttk.Button(rootc, text="Changer…", command=self._choose_storage_root).grid(row=0, column=2, padx=(8, 0))
        ttk.Button(rootc, text="Ouvrir", command=lambda: open_in_explorer(Path(self.root_var.get()))).grid(
            row=0, column=3, padx=(8, 0))

        self.storage_rows: dict[str, tuple[tk.StringVar, ttk.Label]] = {}
        grid = ttk.Frame(page, style="Card.TFrame", padding=14)
        grid.pack(fill=tk.X, pady=(12, 0))
        grid.columnconfigure(1, weight=1)
        for r, (key, (_, label, desc)) in enumerate(STORAGE_LAYOUT.items()):
            ttk.Label(grid, text=label, style="Card.TLabel", font=("Segoe UI", 10, "bold")).grid(
                row=r * 2, column=0, sticky="w", padx=(0, 12), pady=(8, 0))
            var = tk.StringVar()
            ttk.Entry(grid, textvariable=var, state="readonly").grid(row=r * 2, column=1, sticky="ew", pady=(8, 0))
            size_lbl = ttk.Label(grid, text="", style="Dim.TLabel", width=12, anchor="e")
            size_lbl.grid(row=r * 2, column=2, padx=8, pady=(8, 0))
            ttk.Button(grid, text="Changer…", command=lambda k=key: self._choose_storage(k)).grid(
                row=r * 2, column=3, pady=(8, 0))
            ttk.Button(grid, text="Ouvrir", command=lambda k=key: open_in_explorer(self.cfg.storage(k))).grid(
                row=r * 2, column=4, padx=(6, 0), pady=(8, 0))
            ttk.Button(grid, text="Défaut", command=lambda k=key: self._reset_storage(k)).grid(
                row=r * 2, column=5, padx=(6, 0), pady=(8, 0))
            ttk.Label(grid, text=desc, style="Dim.TLabel").grid(row=r * 2 + 1, column=1, sticky="w")
            self.storage_rows[key] = (var, size_lbl)

        extra = ttk.Frame(page, style="Card.TFrame", padding=14)
        extra.pack(fill=tk.BOTH, expand=True, pady=(12, 0))
        ttk.Label(extra, text="Autres dossiers de jeux", style="H2.TLabel").pack(anchor="w")
        self.extra_list = tk.Listbox(extra, bg=self.BG, fg=self.FG, selectbackground=self.PS_BLUE, height=4,
                                     relief=tk.FLAT, highlightthickness=0, font=("Segoe UI", 9))
        self.extra_list.pack(fill=tk.BOTH, expand=True, pady=6)
        eb = ttk.Frame(extra, style="Card.TFrame")
        eb.pack(fill=tk.X)
        ttk.Button(eb, text="Ajouter…", command=lambda: (self.add_game_dir(), self.refresh_storage())).pack(side=tk.LEFT)
        ttk.Button(eb, text="Retirer", command=self._remove_extra_dir).pack(side=tk.LEFT, padx=8)

    def refresh_storage(self) -> None:
        self.root_var.set(str(Path(self.cfg["storage_root"] or default_storage_root())))
        for key, (var, size_lbl) in self.storage_rows.items():
            p = self.cfg.storage(key)
            var.set(str(p) + ("" if self.cfg[key] else "   (dans le dossier Orbis)"))
            size_lbl.configure(text="…")

            def measure(pp=p, lbl=size_lbl) -> None:
                s = dir_size(pp) if pp.is_dir() else 0
                self.root.after(0, lambda: lbl.configure(text=format_size(s) if s else "vide"))

            threading.Thread(target=measure, daemon=True).start()
        self.extra_list.delete(0, tk.END)
        for d in self.cfg["extra_game_dirs"]:
            self.extra_list.insert(tk.END, d)

    def _choose_storage_root(self) -> None:
        d = filedialog.askdirectory(title="Dossier principal d'Orbis Emu")
        if d:
            self.cfg["storage_root"] = d
            for key in STORAGE_LAYOUT:
                self.cfg.storage(key).mkdir(parents=True, exist_ok=True) if not self.cfg[key] else None
            self.cfg.save()
            self.refresh_storage()
            self.scan_games()

    def _choose_storage(self, key: str) -> None:
        d = filedialog.askdirectory(title=f"Emplacement : {STORAGE_LAYOUT[key][1]}")
        if d:
            old = self.cfg.storage(key)
            self.cfg[key] = d
            new = self.cfg.storage(key)
            if old.is_dir() and any(old.iterdir()) and old.resolve() != new.resolve():
                if messagebox.askyesno(APP_NAME, f"Déplacer le contenu actuel vers le nouvel emplacement ?\n\n{old}\n→ {new}"):
                    self._move_tree(old, new)
            self.cfg.save()
            self.refresh_storage()
            if key in ("games_dir", "pkg_cache"):
                self.scan_games()

    def _reset_storage(self, key: str) -> None:
        self.cfg[key] = ""
        self.cfg.save()
        self.refresh_storage()

    def _move_tree(self, old: Path, new: Path) -> None:
        new.mkdir(parents=True, exist_ok=True)
        jobs = [(p, new / p.relative_to(old)) for p in old.rglob("*") if p.is_file()]
        for _, dst in jobs:
            dst.parent.mkdir(parents=True, exist_ok=True)
        self._copy_with_progress(jobs, "Déplacement des fichiers…")
        try:
            shutil.rmtree(old)
        except OSError as exc:
            messagebox.showwarning(APP_NAME, f"Copie terminée, mais l'ancien dossier n'a pas pu être supprimé :\n{exc}")

    def _remove_extra_dir(self) -> None:
        sel = self.extra_list.curselection()
        if sel:
            d = self.extra_list.get(sel[0])
            self.cfg["extra_game_dirs"] = [x for x in self.cfg["extra_game_dirs"] if x != d]
            self.cfg.save()
            self.refresh_storage()
            self.scan_games()

    # ------------------------------------------------------------------ parametres
    def _build_settings(self, page: ttk.Frame) -> None:
        ttk.Label(page, text="Paramètres", style="H1.TLabel").pack(anchor="w", pady=(0, 12))
        c = ttk.Frame(page, style="Card.TFrame", padding=14)
        c.pack(fill=tk.X)
        c.columnconfigure(1, weight=1)
        ttk.Label(c, text="Émulateur", style="H2.TLabel").grid(row=0, column=0, sticky="w", padx=(0, 12))
        self.emu_var = tk.StringVar(value=self.cfg["emu_path"])
        ttk.Entry(c, textvariable=self.emu_var).grid(row=0, column=1, sticky="ew")
        ttk.Button(c, text="Parcourir…", command=self._browse_emu).grid(row=0, column=2, padx=(8, 0))
        ttk.Button(c, text="Détecter", command=self._detect_emu).grid(row=0, column=3, padx=(8, 0))
        self.emu_state = ttk.Label(c, style="Dim.TLabel")
        self.emu_state.grid(row=1, column=1, sticky="w", pady=(4, 0))
        self._update_emu_state()

        opts = ttk.Frame(page, style="Card.TFrame", padding=14)
        opts.pack(fill=tk.X, pady=(12, 0))
        ttk.Label(opts, text="Options", style="H2.TLabel").pack(anchor="w", pady=(0, 6))
        self.opt_vars = {}
        for key, text, hint in (
                ("gcn_pipeline", "Pipeline graphique GCN (shaders traduits)", "Recommandé. Décocher pour l'ancien rendu."),
                ("sysmodules", "Utiliser les modules système installés", "Voir la page Modules système."),
                ("discord", "Discord Rich Presence", "Affiche le jeu en cours sur ton profil Discord."),
                ("save_logs", "Enregistrer les journaux de jeu", "Dans le dossier Journaux du stockage.")):
            v = tk.BooleanVar(value=bool(self.cfg[key]))
            self.opt_vars[key] = v
            row = ttk.Frame(opts, style="Card.TFrame")
            row.pack(fill=tk.X, pady=2)
            ttk.Checkbutton(row, text=text, variable=v, command=lambda k=key: self._set_opt(k)).pack(side=tk.LEFT)
            ttk.Label(row, text="  " + hint, style="Dim.TLabel").pack(side=tk.LEFT)

        info = ttk.Frame(page, style="Card.TFrame", padding=14)
        info.pack(fill=tk.X, pady=(12, 0))
        ttk.Label(info, text="Avancé", style="H2.TLabel").pack(anchor="w")
        ttk.Label(info, style="Dim.TLabel", wraplength=880, justify="left",
                  text="Les autres réglages (application Discord, textes de la présence, modules à forcer en HLE…) "
                       "se trouvent dans orbis_emu.ini, à côté de orbis_emu.exe.").pack(anchor="w", pady=(4, 6))
        ttk.Button(info, text="Ouvrir orbis_emu.ini", command=self._open_ini).pack(anchor="w")

    def _set_opt(self, key: str) -> None:
        self.cfg[key] = bool(self.opt_vars[key].get())
        if key == "sysmodules":
            self.sm_enabled.set(self.cfg[key])
        self.cfg.save()

    def _browse_emu(self) -> None:
        p = filedialog.askopenfilename(title="orbis_emu.exe", filetypes=[("Exécutable", "*.exe"), ("Tous", "*.*")])
        if p:
            self.emu_var.set(p)
            self.cfg["emu_path"] = p
            self.cfg.save()
            self._update_emu_state()

    def _detect_emu(self) -> None:
        p = find_emulator()
        if p:
            self.emu_var.set(p)
            self.cfg["emu_path"] = p
            self.cfg.save()
        self._update_emu_state()

    def _update_emu_state(self) -> None:
        p = Path(self.cfg["emu_path"] or "")
        if p.is_file():
            self.emu_state.configure(text=f"✔ Trouvé ({format_size(p.stat().st_size)}, modifié le "
                                          f"{time.strftime('%d/%m/%Y %H:%M', time.localtime(p.stat().st_mtime))})")
        else:
            self.emu_state.configure(text="✖ Introuvable : compile avec build.bat puis clique sur « Détecter ».")

    def _open_ini(self) -> None:
        emu = Path(self.cfg["emu_path"] or "")
        if not emu.is_file():
            messagebox.showinfo(APP_NAME, "Choisis d'abord l'émulateur.")
            return
        ini = emu.parent / "orbis_emu.ini"
        if not ini.exists():
            example = REPO_ROOT / "orbis_emu.ini.example"
            try:
                shutil.copy(example, ini) if example.exists() else ini.write_text("# Orbis Emu\n", encoding="utf-8")
            except OSError as exc:
                messagebox.showerror(APP_NAME, str(exc))
                return
        if sys.platform == "win32":
            os.startfile(str(ini))  # type: ignore[attr-defined]

    # ------------------------------------------------------------------ journal
    def _build_log(self, page: ttk.Frame) -> None:
        top = ttk.Frame(page)
        top.pack(fill=tk.X)
        ttk.Label(top, text="Journal", style="H1.TLabel").pack(side=tk.LEFT)
        ttk.Button(top, text="Effacer", command=self.clear_log).pack(side=tk.RIGHT)
        ttk.Button(top, text="Dossier des journaux", command=lambda: open_in_explorer(self.cfg.storage("logs_dir"))
                   ).pack(side=tk.RIGHT, padx=8)
        frame = ttk.Frame(page, style="Card.TFrame")
        frame.pack(fill=tk.BOTH, expand=True, pady=(12, 0))
        self.log_text = tk.Text(frame, bg="#080b12", fg="#cbd5e1", insertbackground=self.FG,
                                font=("Consolas", 9), relief=tk.FLAT, padx=8, pady=6, state=tk.DISABLED, wrap=tk.NONE)
        for tag, col in (("err", "#f87171"), ("warn", self.YELLOW), ("ok", self.GREEN), ("info", self.CYAN)):
            self.log_text.tag_configure(tag, foreground=col)
        sy = ttk.Scrollbar(frame, orient=tk.VERTICAL, command=self.log_text.yview)
        self.log_text.configure(yscrollcommand=sy.set)
        self.log_text.pack(side=tk.LEFT, fill=tk.BOTH, expand=True)
        sy.pack(side=tk.RIGHT, fill=tk.Y)

    def append_log(self, text: str) -> None:
        low = text.lower()
        tag = ("err" if ("erreur" in low or "crash" in low or "exception" in low) else
               "warn" if ("non resolu" in low or "stub" in low) else
               "info" if ("[pkg]" in low or "[sysmodules]" in low or "[discord" in low or "[config]" in low) else
               "ok" if ("succes" in low or "initialise" in low) else None)
        self.log_text.configure(state=tk.NORMAL)
        self.log_text.insert(tk.END, text, tag) if tag else self.log_text.insert(tk.END, text)
        if int(self.log_text.index("end-1c").split(".")[0]) > 20000:
            self.log_text.delete("1.0", "2000.0")
        self.log_text.see(tk.END)
        self.log_text.configure(state=tk.DISABLED)

    def clear_log(self) -> None:
        self.log_text.configure(state=tk.NORMAL)
        self.log_text.delete("1.0", tk.END)
        self.log_text.configure(state=tk.DISABLED)

    # ------------------------------------------------------------------ assistant
    def run_wizard(self) -> None:
        Wizard(self)

    def _on_close(self) -> None:
        self.stop_process()
        self.cfg.save()
        self.root.destroy()


# ---------------------------------------------------------------------------
# Assistant de premiere configuration
# ---------------------------------------------------------------------------
class Wizard:
    def __init__(self, app: OrbisApp) -> None:
        self.app = app
        self.cfg = app.cfg
        self.win = tk.Toplevel(app.root, bg=app.BG)
        self.win.title(f"{APP_NAME} — Assistant de configuration")
        self.win.geometry("720x480")
        self.win.resizable(False, False)
        self.win.transient(app.root)
        self.win.grab_set()
        self.step = 0
        self.emu = tk.StringVar(value=self.cfg["emu_path"] or find_emulator())
        self.root_dir = tk.StringVar(value=self.cfg["storage_root"] or str(default_storage_root()))
        self.games_extra = tk.StringVar(value=(self.cfg["extra_game_dirs"] or [""])[0])

        self.header = ttk.Label(self.win, style="H1.TLabel")
        self.header.pack(anchor="w", padx=28, pady=(22, 2))
        self.steps_lbl = ttk.Label(self.win, style="DimBg.TLabel")
        self.steps_lbl.pack(anchor="w", padx=28)
        self.body = ttk.Frame(self.win, style="Card.TFrame", padding=20)
        self.body.pack(fill=tk.BOTH, expand=True, padx=28, pady=14)
        nav = ttk.Frame(self.win)
        nav.pack(fill=tk.X, padx=28, pady=(0, 20))
        self.btn_back = ttk.Button(nav, text="◀ Précédent", command=lambda: self.go(-1))
        self.btn_back.pack(side=tk.LEFT)
        self.btn_next = ttk.Button(nav, text="Suivant ▶", style="Accent.TButton", command=lambda: self.go(1))
        self.btn_next.pack(side=tk.RIGHT)
        ttk.Button(nav, text="Passer", command=self.finish).pack(side=tk.RIGHT, padx=8)
        self.pages = [self.p_welcome, self.p_emu, self.p_storage, self.p_games, self.p_modules, self.p_done]
        self.render()

    def clear(self) -> None:
        for w in self.body.winfo_children():
            w.destroy()

    def text(self, t: str) -> None:
        ttk.Label(self.body, text=t, style="Card.TLabel", wraplength=620, justify="left", font=("Segoe UI", 10)).pack(
            anchor="w", pady=(0, 12))

    def path_row(self, var: tk.StringVar, kind: str) -> None:
        row = ttk.Frame(self.body, style="Card.TFrame")
        row.pack(fill=tk.X)
        ttk.Entry(row, textvariable=var).pack(side=tk.LEFT, fill=tk.X, expand=True)

        def browse() -> None:
            p = (filedialog.askopenfilename(parent=self.win, filetypes=[("Exécutable", "*.exe"), ("Tous", "*.*")])
                 if kind == "file" else filedialog.askdirectory(parent=self.win))
            if p:
                var.set(p)
                self.render()

        ttk.Button(row, text="Parcourir…", command=browse).pack(side=tk.LEFT, padx=(8, 0))

    def render(self) -> None:
        self.clear()
        self.steps_lbl.configure(text=f"Étape {self.step + 1} sur {len(self.pages)}")
        self.btn_back.configure(state=tk.NORMAL if self.step > 0 else tk.DISABLED)
        self.btn_next.configure(text="Terminer ✔" if self.step == len(self.pages) - 1 else "Suivant ▶")
        self.pages[self.step]()

    def go(self, d: int) -> None:
        if d > 0 and self.step == len(self.pages) - 1:
            self.finish()
            return
        self.step = max(0, min(len(self.pages) - 1, self.step + d))
        self.render()

    def p_welcome(self) -> None:
        self.header.configure(text="Bienvenue dans Orbis Emu 👋")
        self.text("Cet assistant va te guider en quelques étapes :\n\n"
                  "  1.  Trouver l'émulateur (orbis_emu.exe)\n"
                  "  2.  Choisir où Orbis range ses fichiers (jeux, sauvegardes, cache)\n"
                  "  3.  Ajouter tes jeux\n"
                  "  4.  Installer les modules système PS4 (facultatif)\n\n"
                  "Tu pourras tout modifier plus tard dans Stockage et Paramètres, ou relancer cet assistant.")

    def p_emu(self) -> None:
        self.header.configure(text="Émulateur")
        self.text("Orbis a besoin de orbis_emu.exe. S'il n'existe pas encore, double-clique sur build.bat "
                  "à la racine du projet pour le compiler, puis reviens ici.")
        self.path_row(self.emu, "file")
        ok = Path(self.emu.get()).is_file()
        ttk.Label(self.body, text="✔ Émulateur trouvé" if ok else "✖ Introuvable pour l'instant",
                  style="Card.TLabel", foreground=self.app.GREEN if ok else self.app.YELLOW).pack(anchor="w", pady=8)
        ttk.Button(self.body, text="Détecter automatiquement",
                   command=lambda: (self.emu.set(find_emulator()), self.render())).pack(anchor="w")

    def p_storage(self) -> None:
        self.header.configure(text="Stockage")
        self.text("Choisis le dossier principal d'Orbis. Les sous-dossiers suivants y seront créés :")
        for _, (sub, label, desc) in STORAGE_LAYOUT.items():
            ttk.Label(self.body, text=f"   • {sub}\\  —  {label} : {desc}", style="Dim.TLabel").pack(anchor="w")
        ttk.Label(self.body, text="", style="Card.TLabel").pack()
        self.path_row(self.root_dir, "dir")

    def p_games(self) -> None:
        self.header.configure(text="Tes jeux")
        games = Path(self.root_dir.get()) / "games"
        self.text(f"Mets tes jeux dans :\n   {games}\n\n"
                  "Formats : dossier extrait (contenant eboot.bin) ou fichier .pkg (extrait automatiquement au "
                  "premier lancement).\n\nTu as déjà un dossier de jeux ailleurs ? Ajoute-le ici (facultatif) :")
        self.path_row(self.games_extra, "dir")
        ttk.Button(self.body, text="Ouvrir le dossier games", command=lambda: open_in_explorer(games)).pack(
            anchor="w", pady=10)

    def p_modules(self) -> None:
        self.header.configure(text="Modules système PS4 (facultatif)")
        self.text("Certains jeux ont besoin des vraies librairies de la PS4 (ex : audio libSceNgs2). "
                  "Elles viennent d'un dump de TA console et doivent être déchiffrées.\n\n"
                  "Sélectionne simplement le dossier du dump : Orbis garde ce qui est utile et vérifie chaque fichier. "
                  "Tu peux aussi le faire plus tard depuis la page « Modules système ».")
        self._apply_storage()
        ttk.Button(self.body, text="📁  Installer les modules maintenant…", style="Accent.TButton",
                   command=self.app.install_sysmodules_dir).pack(anchor="w")

    def p_done(self) -> None:
        self.header.configure(text="C'est prêt ✔")
        self._apply_storage()
        emu_ok = Path(self.emu.get()).is_file()
        self.text("Récapitulatif :\n\n"
                  f"   Émulateur : {'✔ ' + self.emu.get() if emu_ok else '✖ à configurer (Paramètres)'}\n"
                  f"   Dossier Orbis : {self.root_dir.get()}\n"
                  f"   Modules système : {'activés' if self.cfg['sysmodules'] else 'non installés (facultatif)'}\n\n"
                  "Clique sur « Terminer » : la bibliothèque va se remplir. Double-clique sur un jeu pour y jouer !")

    def _apply_storage(self) -> None:
        self.cfg["emu_path"] = self.emu.get().strip()
        self.cfg["storage_root"] = self.root_dir.get().strip()
        for key in STORAGE_LAYOUT:
            if not self.cfg[key]:
                try:
                    self.cfg.storage(key).mkdir(parents=True, exist_ok=True)
                except OSError:
                    pass
        extra = self.games_extra.get().strip()
        if extra and Path(extra).is_dir() and extra not in self.cfg["extra_game_dirs"]:
            self.cfg["extra_game_dirs"].append(extra)
        self.cfg.save()

    def finish(self) -> None:
        self._apply_storage()
        self.cfg["first_run_done"] = True
        self.cfg.save()
        self.app.emu_var.set(self.cfg["emu_path"])
        self.app._update_emu_state()
        self.win.destroy()
        self.app.scan_games()


def main() -> None:
    root = tk.Tk()
    try:
        root.tk.call("tk", "scaling", 1.25)
    except tk.TclError:
        pass
    OrbisApp(root)
    root.mainloop()


if __name__ == "__main__":
    main()
