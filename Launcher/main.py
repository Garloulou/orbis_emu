#!/usr/bin/env python3
"""Orbis Emu - Interface graphique de l'emulateur PS4."""
from __future__ import annotations

import hashlib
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
import urllib.parse
import urllib.request
import zipfile
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path
from tkinter import filedialog, messagebox, ttk

APP_NAME = "Orbis Emu"
CONFIG_FILE = Path(os.environ.get("ORBIS_LAUNCHER_CONFIG") or Path(__file__).with_name("launcher_config.json"))
REPO_ROOT = Path(__file__).resolve().parent.parent
CUSA_RE = re.compile(r"((?:CUSA|NPXX|PCJS|PLJS|PCAS|PLAS)\d{5})", re.IGNORECASE)

KNOWN_TITLES: dict[str, str] = {
    "CUSA04909": "JoJo's Bizarre Adventure: Eyes of Heaven",
    "CUSA04897": "JoJo's Bizarre Adventure: Eyes of Heaven",
    "CUSA20472": "Morbid: The Seven Acolytes",
    "CUSA07023": "Sonic Mania",
    "CUSA12811": "Persona 4: Dancing All Night",
    "CUSA12813": "Persona 5: Dancing in Starlight",
    "CUSA05262": "Odin Sphere Leifthrasir",
    "CUSA19620": "13 Sentinels: Aegis Rim",
    "CUSA15036": "Catherine: Full Body",
    "CUSA10828": "SEGA Genesis Classics",
    "CUSA01127": "P.T.",
}

STORAGE_LAYOUT = {
    "games_dir": ("games", "Jeux", "Jeux extraits (dossiers avec eboot.bin) et fichiers .pkg."),
    "pkg_cache": ("pkg_cache", "Cache PKG", "Jeux extraits automatiquement depuis les .pkg."),
    "user_dir": ("user", "Données utilisateur", "Sauvegardes et données de chaque jeu (par Title ID)."),
    "sysmodules_dir": ("sys_modules", "Modules système", "Modules .sprx déchiffrés du firmware PS4."),
    "logs_dir": ("logs", "Journaux", "Journaux de chaque session de jeu."),
}

KNOWN_SYSMODULES = [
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
    ("libSceJpegDec", "Décodage JPEG", True if False else False, False),
    ("libSceZlib", "Compression zlib", False, False),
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
# Verification / installation des dependances Python au demarrage
# ---------------------------------------------------------------------------
def _install_packages_ui(packages: list[str]) -> bool:
    win = tk.Tk()
    win.title(f"{APP_NAME} — Installation des dépendances")
    win.geometry("520x260")
    win.configure(bg="#111318")
    win.resizable(False, False)

    tk.Label(win, text=f"Installation de {', '.join(packages)}…", bg="#111318", fg="#e8ecf2",
             font=("Segoe UI", 10, "bold")).pack(anchor="w", padx=16, pady=(14, 6))
    log = tk.Text(win, bg="#181b22", fg="#c8d0dc", font=("Consolas", 9), relief=tk.FLAT, height=9)
    log.pack(fill=tk.BOTH, expand=True, padx=16, pady=(0, 8))
    bar = ttk.Progressbar(win, mode="indeterminate")
    bar.pack(fill=tk.X, padx=16, pady=(0, 14))
    bar.start(12)

    q: queue.Queue[str | bool] = queue.Queue()
    ok_res = [False]

    def worker() -> None:
        try:
            proc = subprocess.Popen(
                [sys.executable, "-m", "pip", "install", "--upgrade", *packages],
                stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True,
                encoding="utf-8", errors="replace",
            )
            assert proc.stdout
            for line in proc.stdout:
                q.put(line)
            q.put(proc.wait() == 0)
        except Exception as exc:
            q.put(f"Erreur : {exc}\n")
            q.put(False)

    def poll() -> None:
        try:
            while True:
                item = q.get_nowait()
                if isinstance(item, bool):
                    ok_res[0] = item
                    bar.stop()
                    win.destroy()
                    return
                log.insert(tk.END, item)
                log.see(tk.END)
        except queue.Empty:
            pass
        win.after(60, poll)

    threading.Thread(target=worker, daemon=True).start()
    win.after(60, poll)
    win.mainloop()
    return ok_res[0]


def ensure_dependencies() -> bool:
    missing: list[str] = []
    for mod, pkg in (("customtkinter", "customtkinter"), ("PIL", "pillow")):
        try:
            __import__(mod)
        except ImportError:
            missing.append(pkg)
    if not missing:
        return True

    probe = tk.Tk()
    probe.withdraw()
    ans = messagebox.askyesno(
        APP_NAME,
        "L'interface moderne et le chargement des jaquettes nécessitent les paquets Python suivants :\n\n"
        f"  • {', '.join(missing)}\n\n"
        "Voulez-vous les installer automatiquement maintenant ?",
    )
    probe.destroy()
    if not ans:
        if "customtkinter" in missing:
            probe2 = tk.Tk()
            probe2.withdraw()
            messagebox.showinfo(APP_NAME, "customtkinter est requis pour lancer l'interface graphique.\n"
                                          "Installez-le avec : pip install customtkinter pillow")
            probe2.destroy()
            return False
        return True

    if not _install_packages_ui(missing):
        probe2 = tk.Tk()
        probe2.withdraw()
        messagebox.showerror(APP_NAME, f"L'installation de {', '.join(missing)} a échoué.\n"
                                       f"Essayez manuellement : pip install {' '.join(missing)}")
        probe2.destroy()
        return False
    return True


if not ensure_dependencies():
    sys.exit(1)

import customtkinter as ctk  # noqa: E402
from PIL import Image, ImageOps  # noqa: E402

ctk.set_appearance_mode("dark")
ctk.set_default_color_theme("blue")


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
    if title_id and title_id in KNOWN_TITLES:
        return KNOWN_TITLES[title_id]
    s = re.sub(r"\[[^\]]*\]", " ", stem)
    if title_id:
        s = re.sub(re.escape(title_id), " ", s, flags=re.IGNORECASE)
    s = re.sub(r"\b(PS4|EUR|USA|JPN|DUPLEX|CUSA\d{5}|v?\d+\.\d+|5\.05\+|Game|Undub)\b", " ", s, flags=re.IGNORECASE)
    s = re.sub(r"[._-]+", " ", s)
    s = re.sub(r"\s+", " ", s).strip()
    return s or stem


def module_file_status(path: Path) -> tuple[bool, str]:
    try:
        with path.open("rb") as f:
            hdr = f.read(16)
    except OSError as exc:
        return False, f"illisible ({exc})"
    if len(hdr) < 4:
        return False, "fichier trop petit"
    if hdr[:4] == b"\x7fELF":
        return True, "ELF déchiffré"
    if hdr[:4] in (b"\x4f\x15\x3d\x1d", b"\x54\x14\xf5\xee"):
        return False, "SELF chiffré (doit être déchiffré depuis une PS4)"
    return False, f"format inconnu ({hdr[:4].hex()})"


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


def find_pkgtool(emu_path: str = "") -> Path | None:
    env_pt = os.environ.get("ORBIS_PKGTOOL", "").strip()
    if env_pt and Path(env_pt).is_file():
        return Path(env_pt)
    cands: list[Path] = []
    if emu_path:
        ed = Path(emu_path).parent
        cands += [ed / "PkgTool.exe", ed / "tools" / "PkgTool" / "PkgTool.exe",
                  ed.parent / "tools" / "PkgTool" / "PkgTool.exe",
                  ed.parent.parent / "tools" / "PkgTool" / "PkgTool.exe"]
    cands += [REPO_ROOT / "tools" / "PkgTool" / "PkgTool.exe",
              REPO_ROOT.parent / "tools" / "PkgTool" / "PkgTool.exe"]
    for c in cands:
        if c.is_file():
            return c
    which = shutil.which("PkgTool.exe")
    return Path(which) if which else None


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
# API Jaquettes (Steam Store + Wikipedia REST fallback + cache disque)
# ---------------------------------------------------------------------------
def _http_get_json(url: str, timeout: float = 4.0) -> dict | None:
    req = urllib.request.Request(url, headers={"User-Agent": "OrbisEmu/1.0"})
    try:
        with urllib.request.urlopen(req, timeout=timeout) as resp:
            return json.loads(resp.read().decode("utf-8", errors="ignore"))
    except Exception:
        return None


def _fetch_cover_bytes(title: str) -> bytes | None:
    if not title or title.startswith("PS4 "):
        return None
    img_url = ""
    # 1) Steam Store API
    sdata = _http_get_json(
        f"https://store.steampowered.com/api/storesearch/?term={urllib.parse.quote(title)}&l=english&cc=US"
    )
    if sdata and sdata.get("items"):
        app_id = sdata["items"][0].get("id")
        if app_id:
            img_url = f"https://shared.akamai.steamstatic.com/store_item_assets/steam/apps/{app_id}/library_600x900.jpg"
            try:
                req = urllib.request.Request(img_url, headers={"User-Agent": "OrbisEmu/1.0"})
                with urllib.request.urlopen(req, timeout=4.0) as r:
                    return r.read()
            except Exception:
                img_url = f"https://shared.akamai.steamstatic.com/store_item_assets/steam/apps/{app_id}/header.jpg"

    # 2) Wikipedia REST API fallback (exclusivites PS4)
    if not img_url:
        wtitle = urllib.parse.quote(title.replace(" ", "_"))
        wdata = _http_get_json(f"https://en.wikipedia.org/api/rest_v1/page/summary/{wtitle}")
        if wdata:
            thumb = (wdata.get("thumbnail") or {}).get("source", "")
            if thumb:
                img_url = thumb.split("?", 1)[0]

    if not img_url:
        return None
    try:
        req = urllib.request.Request(img_url, headers={"User-Agent": "OrbisEmu/1.0"})
        with urllib.request.urlopen(req, timeout=5.0) as r:
            return r.read()
    except Exception:
        return None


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
        "debug_hle": False,
        "debug_wait": False,
        "debug_pm4": False,
        "debug_gcn": False,
        "debug_3d": False,
        "debug_tex": False,
        "debug_d3d12": False,
        "dump_frame": "",
        "view": "grid",
        "first_run_done": False,
        "extra_pkgs": [],
        "game_configs": {},
    }

    def __init__(self) -> None:
        self.data: dict = dict(self.DEFAULTS)
        if CONFIG_FILE.exists():
            try:
                loaded = json.loads(CONFIG_FILE.read_text(encoding="utf-8-sig"))
                self.data.update(loaded)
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
# Application principale (CustomTkinter)
# ---------------------------------------------------------------------------
class OrbisApp:
    BG = "#111318"
    SIDEBAR = "#161920"
    SURFACE = "#1b1f28"
    SURFACE_ALT = "#232834"
    BORDER = "#2a303d"
    FG = "#e8ecf2"
    FG_DIM = "#8e96a4"
    PS_BLUE = "#0070d1"
    PS_BLUE_HOVER = "#1484e6"
    GREEN = "#22c55e"
    YELLOW = "#eab308"
    RED = "#dc2626"

    def __init__(self, root: ctk.CTk) -> None:
        self.root = root
        self.cfg = Config()
        self.root.title(f"{APP_NAME} — Émulateur PlayStation 4")
        self.root.geometry("1260x790")
        self.root.minsize(980, 620)
        self.root.configure(fg_color=self.BG)

        self.process: subprocess.Popen | None = None
        self.log_queue: queue.Queue = queue.Queue()
        self.games: list[dict] = []
        self.selected: dict | None = None
        self.ctk_images: dict[str, ctk.CTkImage] = {}
        self.card_widgets: list[tuple[ctk.CTkFrame, dict, ctk.CTkLabel]] = []
        self.cover_pool = ThreadPoolExecutor(max_workers=3)
        self.cover_inflight: set[str] = set()
        self.log_file = None
        self.run_started = 0.0
        self._last_cols = 4
        self._tree_games: list[dict] = []

        self.search_var = tk.StringVar()
        self.status_var = tk.StringVar(value="Prêt.")
        self.run_var = tk.StringVar(value="")

        self._setup_ttk_style()
        self._build_shell()
        self._build_pages()
        self.show_page("library")

        self.search_var.trace_add("write", lambda *_: self._render_library())
        self.root.protocol("WM_DELETE_WINDOW", self._on_close)
        self.root.bind("<F5>", lambda _: self.scan_games())
        self._poll_logs()

        if not self.cfg["first_run_done"]:
            self.root.after(250, self.run_wizard)
        else:
            self.root.after(100, self.scan_games)

    def _setup_ttk_style(self) -> None:
        s = ttk.Style(self.root)
        s.theme_use("clam")
        s.configure("Treeview", background=self.SURFACE, foreground=self.FG, fieldbackground=self.SURFACE,
                    borderwidth=0, rowheight=30, font=("Segoe UI", 10))
        s.configure("Treeview.Heading", background=self.SURFACE_ALT, foreground=self.FG,
                    font=("Segoe UI", 10, "bold"), relief="flat")
        s.map("Treeview", background=[("selected", self.PS_BLUE)], foreground=[("selected", "#ffffff")])

    # ------------------------------------------------------------------ shell
    def _build_shell(self) -> None:
        side = ctk.CTkFrame(self.root, fg_color=self.SIDEBAR, width=216, corner_radius=0,
                            border_width=1, border_color=self.BORDER)
        side.pack(side=tk.LEFT, fill=tk.Y)
        side.pack_propagate(False)

        hdr = ctk.CTkFrame(side, fg_color="transparent")
        hdr.pack(fill=tk.X, padx=18, pady=(20, 18))
        ctk.CTkLabel(hdr, text="ORBIS EMU", text_color="#ffffff",
                     font=ctk.CTkFont("Segoe UI", 18, "bold")).pack(anchor="w")
        ctk.CTkLabel(hdr, text="PlayStation 4 Emulator", text_color=self.FG_DIM,
                     font=ctk.CTkFont("Segoe UI", 11)).pack(anchor="w")

        self.nav_buttons: dict[str, ctk.CTkButton] = {}
        for key, label in (("library", "Bibliothèque"), ("sysmodules", "Modules système"),
                           ("storage", "Stockage"), ("settings", "Paramètres"), ("log", "Journal")):
            b = ctk.CTkButton(
                side, text=label, anchor="w", height=38, corner_radius=6,
                fg_color="transparent", hover_color=self.SURFACE_ALT,
                text_color=self.FG_DIM, font=ctk.CTkFont("Segoe UI", 13),
                command=lambda k=key: self.show_page(k),
            )
            b.pack(fill=tk.X, padx=10, pady=2)
            self.nav_buttons[key] = b

        ctk.CTkFrame(side, fg_color="transparent").pack(fill=tk.BOTH, expand=True)

        ctk.CTkButton(
            side, text="Assistant de configuration", anchor="w", height=34, corner_radius=6,
            fg_color="transparent", hover_color=self.SURFACE_ALT,
            text_color=self.FG_DIM, font=ctk.CTkFont("Segoe UI", 12),
            command=self.run_wizard,
        ).pack(fill=tk.X, padx=10, pady=(0, 8))

        foot = ctk.CTkFrame(side, fg_color=self.SURFACE, corner_radius=6, border_width=1, border_color=self.BORDER)
        foot.pack(fill=tk.X, padx=10, pady=(0, 12))
        ctk.CTkLabel(foot, textvariable=self.run_var, text_color=self.GREEN,
                     font=ctk.CTkFont("Segoe UI", 11, "bold"), justify="left", wraplength=176).pack(
            anchor="w", padx=10, pady=(6, 0))
        ctk.CTkLabel(foot, textvariable=self.status_var, text_color=self.FG_DIM,
                     font=ctk.CTkFont("Segoe UI", 11), justify="left", wraplength=176).pack(
            anchor="w", padx=10, pady=(2, 8))

        self.main = ctk.CTkFrame(self.root, fg_color=self.BG, corner_radius=0)
        self.main.pack(side=tk.LEFT, fill=tk.BOTH, expand=True)

    def _build_pages(self) -> None:
        self.pages: dict[str, ctk.CTkFrame] = {}
        for key, builder in (("library", self._build_library), ("sysmodules", self._build_sysmodules),
                             ("storage", self._build_storage), ("settings", self._build_settings),
                             ("log", self._build_log)):
            frame = ctk.CTkFrame(self.main, fg_color=self.BG, corner_radius=0)
            builder(frame)
            self.pages[key] = frame

    def show_page(self, key: str) -> None:
        for k, f in self.pages.items():
            f.pack_forget()
            self.nav_buttons[k].configure(fg_color="transparent", text_color=self.FG_DIM,
                                          font=ctk.CTkFont("Segoe UI", 13))
        self.pages[key].pack(fill=tk.BOTH, expand=True, padx=24, pady=18)
        self.nav_buttons[key].configure(fg_color=self.SURFACE_ALT, text_color="#ffffff",
                                        font=ctk.CTkFont("Segoe UI", 13, "bold"))
        if key == "sysmodules":
            self.refresh_sysmodules()
        elif key == "storage":
            self.refresh_storage()

    # ------------------------------------------------------------------ bibliotheque
    def _build_library(self, page: ctk.CTkFrame) -> None:
        top = ctk.CTkFrame(page, fg_color="transparent")
        top.pack(fill=tk.X)
        ctk.CTkLabel(top, text="Bibliothèque", text_color="#ffffff",
                     font=ctk.CTkFont("Segoe UI", 22, "bold")).pack(side=tk.LEFT)

        act = ctk.CTkFrame(top, fg_color="transparent")
        act.pack(side=tk.RIGHT)
        self.btn_stop = ctk.CTkButton(act, text="Arrêter", width=88, height=34, corner_radius=6,
                                      fg_color=self.RED, hover_color="#b91c1c", state="disabled",
                                      command=self.stop_process)
        self.btn_stop.pack(side=tk.RIGHT, padx=(8, 0))
        self.btn_play = ctk.CTkButton(act, text="Lancer", width=110, height=34, corner_radius=6,
                                      fg_color=self.PS_BLUE, hover_color=self.PS_BLUE_HOVER,
                                      font=ctk.CTkFont("Segoe UI", 13, "bold"),
                                      state="disabled", command=self.launch_selected)
        self.btn_play.pack(side=tk.RIGHT)
        self.btn_game_cfg = ctk.CTkButton(act, text="Paramètres du jeu", width=140, height=34, corner_radius=6,
                                          fg_color=self.SURFACE_ALT, hover_color="#2c3342",
                                          state="disabled", command=self.open_game_settings)
        self.btn_game_cfg.pack(side=tk.RIGHT, padx=(0, 8))

        bar = ctk.CTkFrame(page, fg_color="transparent")
        bar.pack(fill=tk.X, pady=(14, 10))
        ctk.CTkEntry(bar, textvariable=self.search_var, placeholder_text="Rechercher un jeu ou CUSA…",
                     width=260, height=34, fg_color=self.SURFACE, border_color=self.BORDER).pack(side=tk.LEFT)
        self.view_btn = ctk.CTkButton(bar, text="Liste" if self.cfg["view"] == "grid" else "Grille",
                                      width=80, height=34, fg_color=self.SURFACE_ALT, hover_color="#2c3342",
                                      command=self.toggle_view)
        self.view_btn.pack(side=tk.LEFT, padx=8)
        ctk.CTkButton(bar, text="+ Ajouter PKG / ELF", width=140, height=34,
                      fg_color=self.SURFACE_ALT, hover_color="#2c3342",
                      command=self.add_game_files).pack(side=tk.LEFT)
        ctk.CTkButton(bar, text="+ Dossier", width=96, height=34,
                      fg_color=self.SURFACE_ALT, hover_color="#2c3342",
                      command=self.add_game_dir).pack(side=tk.LEFT, padx=8)
        ctk.CTkButton(bar, text="Actualiser", width=96, height=34,
                      fg_color=self.SURFACE_ALT, hover_color="#2c3342",
                      command=self.scan_games).pack(side=tk.LEFT)

        self.lib_host = ctk.CTkFrame(page, fg_color=self.BG, corner_radius=0)
        self.lib_host.pack(fill=tk.BOTH, expand=True)

        self.grid_scroll = ctk.CTkScrollableFrame(self.lib_host, fg_color=self.BG, corner_radius=0)
        self.grid_scroll.bind("<Configure>", self._on_grid_resize)

        self.list_frame = ctk.CTkFrame(self.lib_host, fg_color=self.SURFACE, corner_radius=8,
                                       border_width=1, border_color=self.BORDER)
        cols = ("title", "id", "type", "ver", "size", "path")
        self.tree = ttk.Treeview(self.list_frame, columns=cols, show="headings")
        for c, t, w in (("title", "Titre", 270), ("id", "Title ID", 105), ("type", "Format", 75),
                        ("ver", "Version", 75), ("size", "Taille", 95), ("path", "Emplacement", 390)):
            self.tree.heading(c, text=t)
            self.tree.column(c, width=w, anchor="w")
        sb2 = ttk.Scrollbar(self.list_frame, orient=tk.VERTICAL, command=self.tree.yview)
        self.tree.configure(yscrollcommand=sb2.set)
        self.tree.pack(side=tk.LEFT, fill=tk.BOTH, expand=True, padx=2, pady=2)
        sb2.pack(side=tk.RIGHT, fill=tk.Y)
        self.tree.bind("<<TreeviewSelect>>", self._on_tree_select)
        self.tree.bind("<Double-1>", lambda _e: self.launch_selected())
        self.tree.bind("<Button-3>", self._on_tree_menu)

        self.empty_lbl = ctk.CTkLabel(
            self.lib_host, text="Aucun jeu trouvé.\n\nCliquez sur « + Ajouter PKG / ELF » ou « + Dossier ».",
            text_color=self.FG_DIM, font=ctk.CTkFont("Segoe UI", 14), justify="center",
        )

    def _on_grid_resize(self, e) -> None:
        cols = max(1, (e.width - 24) // 196)
        if cols != self._last_cols:
            self._last_cols = cols
            self._layout_cards()

    def toggle_view(self) -> None:
        self.cfg["view"] = "list" if self.cfg["view"] == "grid" else "grid"
        self.view_btn.configure(text="Liste" if self.cfg["view"] == "grid" else "Grille")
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
                    dirnames[:] = [d for d in dirnames if d.lower() not in {"sce_module", "sce_sys", ".git", "_emu_vfs", "_covers"}]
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
            self.log_queue.put(("__SCAN_DONE__", found))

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
            cached_icon = self.cfg.storage("pkg_cache") / p.stem / "uroot" / "sce_sys" / "icon0.png"
            if cached_icon.is_file():
                g["icon"] = str(cached_icon)
        else:
            sfo = parse_param_sfo(p.parent / "sce_sys" / "param.sfo")
            g["title_id"] = sfo.get("TITLE_ID", "")
            if not g["title_id"]:
                m = CUSA_RE.search(str(p.parent))
                g["title_id"] = m.group(1).upper() if m else ""
            g["title"] = KNOWN_TITLES.get(g["title_id"]) or sfo.get("TITLE") or (
                p.parent.name if p.name.lower() == "eboot.bin" else p.stem)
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
        self.grid_scroll.pack_forget()
        self.list_frame.pack_forget()
        self.empty_lbl.pack_forget()
        if not games:
            self.empty_lbl.pack(expand=True)
            return
        if self.cfg["view"] == "grid":
            self.grid_scroll.pack(fill=tk.BOTH, expand=True)
            self._build_cards(games)
        else:
            self.list_frame.pack(fill=tk.BOTH, expand=True)
            self.tree.delete(*self.tree.get_children())
            for i, g in enumerate(games):
                self.tree.insert("", tk.END, iid=str(i), values=(g["title"], g["title_id"] or "—", g["type"],
                                                                 g["version"] or "—", format_size(g["size"]), g["path"]))
            self._tree_games = games

    def _cover_cache_path(self, g: dict) -> Path:
        cdir = self.cfg.storage("pkg_cache") / "_covers"
        key = re.sub(r"[^A-Za-z0-9_.-]+", "_", g["title_id"] or g["title"])[:48]
        return cdir / f"{key}.jpg"

    def _load_ctk_image(self, path: Path) -> ctk.CTkImage | None:
        key = str(path)
        if key in self.ctk_images:
            return self.ctk_images[key]
        try:
            with Image.open(path) as im:
                rgb = im.convert("RGB")
                fitted = ImageOps.fit(rgb, (162, 188), method=Image.Resampling.LANCZOS)
                cimg = ctk.CTkImage(light_image=fitted, dark_image=fitted, size=(162, 188))
                self.ctk_images[key] = cimg
                return cimg
        except Exception:
            return None

    def _request_cover_async(self, g: dict, art_lbl: ctk.CTkLabel) -> None:
        cache_file = self._cover_cache_path(g)
        if cache_file.is_file():
            img = self._load_ctk_image(cache_file)
            if img is not None:
                art_lbl.configure(image=img, text="")
                return
        local_icon = Path(g["icon"]) if g.get("icon") else None
        if local_icon and local_icon.is_file():
            img = self._load_ctk_image(local_icon)
            if img is not None:
                art_lbl.configure(image=img, text="")

        key = str(cache_file)
        if key in self.cover_inflight:
            return
        self.cover_inflight.add(key)

        def fetch() -> None:
            data = _fetch_cover_bytes(g["title"])
            if data:
                try:
                    cache_file.parent.mkdir(parents=True, exist_ok=True)
                    cache_file.write_bytes(data)
                except OSError:
                    pass
            self.root.after(0, lambda: self._apply_fetched_cover(cache_file, art_lbl, key))

        self.cover_pool.submit(fetch)

    def _apply_fetched_cover(self, cache_file: Path, art_lbl: ctk.CTkLabel, key: str) -> None:
        self.cover_inflight.discard(key)
        if not cache_file.is_file() or not art_lbl.winfo_exists():
            return
        img = self._load_ctk_image(cache_file)
        if img is not None:
            art_lbl.configure(image=img, text="")

    def _build_cards(self, games: list[dict]) -> None:
        for w in self.grid_scroll.winfo_children():
            w.destroy()
        self.card_widgets = []
        for g in games:
            card = ctk.CTkFrame(self.grid_scroll, fg_color=self.SURFACE, width=180, height=262,
                                corner_radius=8, border_width=1, border_color=self.BORDER, cursor="hand2")
            card.pack_propagate(False)

            letters = "".join(w[0] for w in g["title"].split()[:2]).upper() or "?"
            art = ctk.CTkLabel(card, text=letters, width=162, height=188, fg_color=self.SURFACE_ALT,
                               text_color=self.FG_DIM, corner_radius=6,
                               font=ctk.CTkFont("Segoe UI", 28, "bold"))
            art.pack(pady=(9, 6))
            self._request_cover_async(g, art)

            title = g["title"] if len(g["title"]) <= 36 else g["title"][:34] + "…"
            name = ctk.CTkLabel(card, text=title, text_color=self.FG, font=ctk.CTkFont("Segoe UI", 12, "bold"),
                                wraplength=160, justify="center")
            name.pack(padx=8)
            sub = ctk.CTkLabel(card, text=f"{g['title_id'] or 'Homebrew'} • {g['type']}",
                               text_color=self.FG_DIM, font=ctk.CTkFont("Segoe UI", 10))
            sub.pack(side=tk.BOTTOM, pady=(0, 8))

            for w in (card, art, name, sub):
                w.bind("<Button-1>", lambda _e, gg=g: self._select(gg))
                w.bind("<Double-1>", lambda _e, gg=g: (self._select(gg), self.launch_selected()))
                w.bind("<Button-3>", lambda e, gg=g: (self._select(gg), self._game_menu(e)))
            self.card_widgets.append((card, g, art))
        self._layout_cards()

    def _layout_cards(self) -> None:
        cols = max(1, self._last_cols or 4)
        for i, (card, _, _) in enumerate(self.card_widgets):
            card.grid(row=i // cols, column=i % cols, padx=8, pady=8, sticky="n")

    def _select(self, g: dict) -> None:
        self.selected = g
        self.btn_play.configure(state="normal" if not (self.process and self.process.poll() is None) else "disabled")
        self.btn_game_cfg.configure(state="normal")
        for card, gg, _ in self.card_widgets:
            sel = (gg["path"] == g["path"])
            card.configure(border_color=self.PS_BLUE if sel else self.BORDER, border_width=2 if sel else 1)

    def _on_tree_select(self, _e=None) -> None:
        sel = self.tree.selection()
        if sel and int(sel[0]) < len(self._tree_games):
            self._select(self._tree_games[int(sel[0])])

    def _on_tree_menu(self, e) -> None:
        iid = self.tree.identify_row(e.y)
        if iid:
            self.tree.selection_set(iid)
            self._select(self._tree_games[int(iid)])
            self._game_menu(e)

    def _game_menu(self, e) -> None:
        if not self.selected:
            return
        g = self.selected
        m = tk.Menu(self.root, tearoff=0, bg=self.SURFACE_ALT, fg=self.FG,
                    activebackground=self.PS_BLUE, activeforeground="#ffffff", relief=tk.FLAT)
        m.add_command(label="Lancer", command=self.launch_selected)
        m.add_command(label="Paramètres du jeu…", command=lambda: self.open_game_settings(g))
        m.add_command(label="Ouvrir le dossier du jeu", command=lambda: open_in_explorer(Path(g["root"])))
        if g["title_id"]:
            m.add_command(label="Ouvrir les sauvegardes",
                          command=lambda: open_in_explorer(self.cfg.storage("user_dir") / g["title_id"]))
        if g["path"] in self.cfg["extra_pkgs"]:
            m.add_separator()
            m.add_command(label="Retirer de la liste", command=lambda: self._remove_pkg(g))
        m.tk_popup(e.x_root, e.y_root)

    def _remove_pkg(self, g: dict) -> None:
        self.cfg["extra_pkgs"] = [p for p in self.cfg["extra_pkgs"] if p != g["path"]]
        self.cfg.save()
        self.scan_games()

    def open_game_settings(self, g: dict | None = None) -> None:
        g = g or self.selected
        if not g:
            return
        gcfg = self._get_game_cfg(g)
        ov: dict[str, str] = dict(gcfg.get("sysmodule_overrides") or {})

        win = ctk.CTkToplevel(self.root)
        win.title(f"Paramètres — {g['title']}")
        win.geometry("760x600")
        win.minsize(680, 500)
        win.configure(fg_color=self.BG)
        win.transient(self.root)
        win.grab_set()

        hdr = ctk.CTkFrame(win, fg_color="transparent")
        hdr.pack(fill=tk.X, padx=18, pady=(14, 8))
        ctk.CTkLabel(hdr, text=g["title"], text_color="#ffffff",
                     font=ctk.CTkFont("Segoe UI", 18, "bold")).pack(anchor="w")
        ctk.CTkLabel(hdr, text=f"{self._game_key(g)} • {self._game_ini_path(g)}",
                     text_color=self.FG_DIM, font=ctk.CTkFont("Segoe UI", 11)).pack(anchor="w")

        tabs = ctk.CTkTabview(win, fg_color=self.SURFACE, segmented_button_selected_color=self.PS_BLUE)
        tabs.pack(fill=tk.BOTH, expand=True, padx=18, pady=(4, 10))
        tab_gen = tabs.add("Général")
        tab_sm = tabs.add("Sysmodules")

        # --- Onglet General ---
        tri_map = {"default": "Défaut (global)", "1": "Activé", "0": "Désactivé"}
        tri_inv = {v: k for k, v in tri_map.items()}
        gen_vars: dict[str, tk.StringVar] = {}
        gen_items = (
            ("sysmodules", "Modules système PS4 (.sprx)", "Active ou désactive les sysmodules pour ce jeu."),
            ("gcn_pipeline", "Pipeline GPU GCN (HLSL)", "Compile les shaders PS4 en HLSL."),
            ("discord", "Discord Rich Presence", "Affiche le jeu sur Discord."),
            ("debug_hle", "Debug HLE (ORBIS_LOG_HLE)", "Journalise les appels HLE / VFS / SaveData."),
            ("debug_wait", "Debug attentes (ORBIS_TRACE_WAIT)", "Trace les attentes et blocages."),
            ("debug_pm4", "Debug PM4 GPU (ORBIS_LOG_PM4)", "Trace les paquets PM4 dans pm4.log."),
            ("debug_gcn", "Debug shaders GCN (ORBIS_GCN_DEBUG)", "Exporte HLSL (debug/fail/all) et infos draw."),
            ("debug_3d", "Stats rendu 3D (ORBIS_LOG_3D)", "Affiche RENDER_STATS et profilage à chaque frame."),
            ("debug_tex", "Debug textures (ORBIS_LOG_TEX)", "Journalise le décodage et re-hachage des T#."),
            ("debug_d3d12", "Couche debug D3D12 (ORBIS_D3D12_DEBUG)", "Active la validation Direct3D 12."),
        )
        for key, label, hint in gen_items:
            row = ctk.CTkFrame(tab_gen, fg_color="transparent")
            row.pack(fill=tk.X, padx=12, pady=6)
            left = ctk.CTkFrame(row, fg_color="transparent")
            left.pack(side=tk.LEFT, fill=tk.X, expand=True)
            ctk.CTkLabel(left, text=label, text_color=self.FG, font=ctk.CTkFont("Segoe UI", 13, "bold")).pack(anchor="w")
            ctk.CTkLabel(left, text=hint, text_color=self.FG_DIM, font=ctk.CTkFont("Segoe UI", 11)).pack(anchor="w")
            v = tk.StringVar(value=tri_map.get(gcfg.get(key, "default"), "Défaut (global)"))
            gen_vars[key] = v
            ctk.CTkOptionMenu(row, values=list(tri_map.values()), variable=v, width=160,
                              fg_color=self.SURFACE_ALT, button_color=self.PS_BLUE).pack(side=tk.RIGHT)

        # --- Onglet Sysmodules ---
        sm_dir = self.cfg.storage("sysmodules_dir")
        installed_files: dict[str, Path] = {}
        if sm_dir.is_dir():
            for p in sm_dir.iterdir():
                if p.suffix.lower() in (".sprx", ".prx"):
                    installed_files[p.stem.lower()] = p

        top_sm = ctk.CTkFrame(tab_sm, fg_color="transparent")
        top_sm.pack(fill=tk.X, padx=8, pady=(4, 6))
        q_var = tk.StringVar()
        ctk.CTkEntry(top_sm, textvariable=q_var, placeholder_text="Rechercher parmi tous les sysmodules (ex : libSceFont, libSceVideodec)…",
                     height=32, fg_color=self.BG, border_color=self.BORDER).pack(side=tk.LEFT, fill=tk.X, expand=True)

        sm_info_lbl = ctk.CTkLabel(tab_sm, text="", text_color=self.FG_DIM, font=ctk.CTkFont("Segoe UI", 11))
        sm_info_lbl.pack(anchor="w", padx=10, pady=(0, 2))

        tree_wrap = ctk.CTkFrame(tab_sm, fg_color=self.BG, corner_radius=6, border_width=1, border_color=self.BORDER)
        tree_wrap.pack(fill=tk.BOTH, expand=True, padx=8, pady=(0, 6))

        sm_tree = ttk.Treeview(tree_wrap, columns=("module", "type", "fichier", "mode"), show="headings", selectmode="extended")
        for c, t, w in (("module", "Sysmodule", 210), ("type", "Support", 145), ("fichier", ".sprx", 110), ("mode", "Mode pour ce jeu", 190)):
            sm_tree.heading(c, text=t)
            sm_tree.column(c, width=w, anchor="w")
        sm_tree.tag_configure("hle", foreground=self.YELLOW)
        sm_tree.tag_configure("lle", foreground=self.GREEN)
        sm_tree.tag_configure("off", foreground=self.RED)
        sm_tree.tag_configure("def", foreground=self.FG)
        sm_sb = ttk.Scrollbar(tree_wrap, orient=tk.VERTICAL, command=sm_tree.yview)
        sm_tree.configure(yscrollcommand=sm_sb.set)
        sm_tree.pack(side=tk.LEFT, fill=tk.BOTH, expand=True, padx=2, pady=2)
        sm_sb.pack(side=tk.RIGHT, fill=tk.Y)

        known_map = {m[0].lower(): m for m in KNOWN_SYSMODULES}
        all_keys = [m[0].lower() for m in KNOWN_SYSMODULES] + [
            k for k in sorted(installed_files.keys()) if k not in known_map
        ]
        pending_ov: dict[str, str] = dict(ov)

        def _mode_label(key: str, mode: str) -> tuple[str, str]:
            has_hle = bool(known_map[key][3]) if key in known_map else False
            if mode == "lle":
                return ("Vrai sysmodule (LLE)", "lle")
            if mode == "hle":
                return ("Notre HLE", "hle")
            if mode == "off":
                return ("Désactivé", "off")
            return ("Défaut (HLE)" if has_hle else "Défaut", "def")

        def _render_sm_rows() -> None:
            sm_tree.delete(*sm_tree.get_children())
            q = q_var.get().strip().lower()
            shown = [k for k in all_keys if not q or q in (known_map[k][0].lower() if k in known_map else k)]
            sm_info_lbl.configure(text=f"{len(shown)} / {len(all_keys)} sysmodules • double-clic ou boutons ci-dessous")
            for key in shown:
                info = known_map.get(key)
                disp_name = info[0] if info else installed_files[key].stem
                has_hle = bool(info[3]) if info else False
                has_sprx = key in installed_files
                sup = "HLE + .sprx" if (has_hle and has_sprx) else ("HLE" if has_hle else (".sprx" if has_sprx else "Stub"))
                sprx_st = "Installé" if has_sprx else "Absent"
                mode_txt, tag = _mode_label(key, pending_ov.get(key, "default"))
                sm_tree.insert("", tk.END, iid=key, values=(disp_name, sup, sprx_st, mode_txt), tags=(tag,))

        def _apply_mode(mode: str) -> None:
            sel = sm_tree.selection()
            if not sel:
                return
            for key in sel:
                if mode == "default":
                    pending_ov.pop(key, None)
                else:
                    pending_ov[key] = mode
                vals = list(sm_tree.item(key, "values"))
                mode_txt, tag = _mode_label(key, pending_ov.get(key, "default"))
                vals[3] = mode_txt
                sm_tree.item(key, values=vals, tags=(tag,))

        def _cycle_selected(_e=None) -> None:
            sel = sm_tree.selection()
            if not sel:
                return
            key = sel[0]
            has_hle = bool(known_map[key][3]) if key in known_map else False
            order = ["default", "hle", "lle", "off"] if has_hle else ["default", "lle", "off"]
            cur = pending_ov.get(key, "default")
            nxt = order[(order.index(cur) + 1) % len(order)] if cur in order else "default"
            _apply_mode(nxt)

        sm_tree.bind("<Double-1>", _cycle_selected)

        ctrl_sm = ctk.CTkFrame(tab_sm, fg_color="transparent")
        ctrl_sm.pack(fill=tk.X, padx=8, pady=(0, 4))
        for label, mode, col in (
            ("Défaut", "default", self.SURFACE_ALT),
            ("Notre HLE", "hle", "#854d0e"),
            ("Vrai sysmodule (LLE)", "lle", "#166534"),
            ("Désactivé", "off", "#991b1b"),
        ):
            ctk.CTkButton(ctrl_sm, text=label, height=28, width=135, fg_color=col,
                          command=lambda m=mode: _apply_mode(m)).pack(side=tk.LEFT, padx=(0, 6))

        _render_sm_rows()
        q_var.trace_add("write", lambda *_a: _render_sm_rows())

        # --- Boutons bas ---
        btns = ctk.CTkFrame(win, fg_color="transparent")
        btns.pack(fill=tk.X, padx=18, pady=(0, 14))

        def _reset() -> None:
            self._save_game_cfg(g, {})
            win.destroy()

        def _save() -> None:
            new_cfg: dict = {}
            for k, v in gen_vars.items():
                mode = tri_inv.get(v.get(), "default")
                if mode != "default":
                    new_cfg[k] = mode
            if pending_ov:
                new_cfg["sysmodule_overrides"] = pending_ov
            self._save_game_cfg(g, new_cfg)
            win.destroy()

        ctk.CTkButton(btns, text="Réinitialiser", width=110, fg_color=self.SURFACE_ALT,
                      hover_color="#2c3342", command=_reset).pack(side=tk.LEFT)
        ctk.CTkButton(btns, text="Enregistrer", width=120, fg_color=self.PS_BLUE,
                      hover_color=self.PS_BLUE_HOVER, command=_save).pack(side=tk.RIGHT)
        ctk.CTkButton(btns, text="Annuler", width=100, fg_color=self.SURFACE_ALT,
                      hover_color="#2c3342", command=win.destroy).pack(side=tk.RIGHT, padx=(0, 8))

    def add_game_files(self) -> None:
        files = filedialog.askopenfilenames(
            title="Ajouter des jeux (.pkg ou eboot.bin)",
            filetypes=[("Jeux PS4", "*.pkg;eboot.bin;*.elf;*.self"), ("Packages PS4", "*.pkg"), ("Tous", "*.*")],
        )
        if not files:
            return
        added_pkg = False
        for f in files:
            p = Path(f)
            if p.suffix.lower() == ".pkg":
                if str(p) not in self.cfg["extra_pkgs"]:
                    self.cfg["extra_pkgs"].append(str(p))
                    added_pkg = True
            else:
                parent = str(p.parent)
                if parent not in self.cfg["extra_game_dirs"]:
                    self.cfg["extra_game_dirs"].append(parent)
        self.cfg.save()
        self.scan_games()
        if added_pkg and len(files) == 1:
            self.status_var.set("Jeu ajouté. Double-cliquez pour l'extraire et le lancer.")

    def add_game_dir(self) -> None:
        d = filedialog.askdirectory(title="Choisir un dossier contenant des jeux PS4")
        if d and d not in self.cfg["extra_game_dirs"]:
            self.cfg["extra_game_dirs"].append(d)
            self.cfg.save()
            self.scan_games()

    def _game_key(self, g: dict) -> str:
        tid = (g.get("title_id") or "").strip().upper()
        if tid and tid != "UNKNOWN":
            return tid
        return "GAME_" + hashlib.sha1(g["path"].encode("utf-8", errors="replace")).hexdigest()[:12]

    def _game_ini_path(self, g: dict) -> Path:
        return self.cfg.storage("user_dir").parent / "configs" / f"{self._game_key(g)}.ini"

    def _get_game_cfg(self, g: dict) -> dict:
        all_cfgs = self.cfg["game_configs"] or {}
        return dict(all_cfgs.get(self._game_key(g), {}))

    def _save_game_cfg(self, g: dict, gcfg: dict) -> None:
        all_cfgs = dict(self.cfg["game_configs"] or {})
        key = self._game_key(g)
        if not gcfg:
            all_cfgs.pop(key, None)
        else:
            all_cfgs[key] = gcfg
        self.cfg["game_configs"] = all_cfgs
        self.cfg.save()
        ini_p = self._game_ini_path(g)
        if not gcfg:
            ini_p.unlink(missing_ok=True)
            return
        ini_p.parent.mkdir(parents=True, exist_ok=True)
        lines = [f"# Configuration personnalisee pour {g.get('title', key)} ({key})"]
        for opt, ini_k in (("sysmodules", "sysmodules"), ("discord", "discord"),
                           ("debug_hle", "log_hle"), ("debug_wait", "trace_wait")):
            v = gcfg.get(opt, "default")
            if v in ("1", "0"):
                lines.append(f"{ini_k} = {v}")
        if gcfg.get("gcn_pipeline", "default") == "0":
            lines.append("no_gcn_pipeline = 1")
        elif gcfg.get("gcn_pipeline", "default") == "1":
            lines.append("no_gcn_pipeline = 0")
        if gcfg.get("debug_pm4", "default") == "1":
            lines.append("log_pm4 = trace")
        elif gcfg.get("debug_pm4", "default") == "0":
            lines.append("log_pm4 = ")
        ov = gcfg.get("sysmodule_overrides") or {}
        allow = sorted(k for k, m in ov.items() if m == "lle")
        deny = sorted(k for k, m in ov.items() if m in ("hle", "off"))
        if allow:
            lines.append("sysmodules_allow = " + ",".join(allow))
        if deny:
            lines.append("sysmodules_deny = " + ",".join(deny))
        ini_p.write_text("\n".join(lines) + "\n", encoding="utf-8")

    def emu_env(self, g: dict | None = None) -> dict[str, str]:
        env = os.environ.copy()
        env["ORBIS_PKG_CACHE"] = str(self.cfg.storage("pkg_cache"))
        env["ORBIS_USER_DIR"] = str(self.cfg.storage("user_dir"))
        env["ORBIS_SYSMODULES_DIR"] = str(self.cfg.storage("sysmodules_dir"))
        gcfg = self._get_game_cfg(g) if g else {}

        def _pick(key: str, global_val: bool) -> bool:
            v = gcfg.get(key, "default")
            if v == "1":
                return True
            if v == "0":
                return False
            return bool(global_val)

        env["ORBIS_SYSMODULES"] = "1" if _pick("sysmodules", self.cfg["sysmodules"]) else "0"
        env["ORBIS_DISCORD"] = "1" if _pick("discord", self.cfg["discord"]) else "0"
        if not _pick("gcn_pipeline", self.cfg["gcn_pipeline"]):
            env["ORBIS_NO_GCN_PIPELINE"] = "1"
        else:
            env.pop("ORBIS_NO_GCN_PIPELINE", None)
        if _pick("debug_hle", self.cfg["debug_hle"]):
            env["ORBIS_LOG_HLE"] = "1"
        else:
            env.pop("ORBIS_LOG_HLE", None)
        if _pick("debug_wait", self.cfg["debug_wait"]):
            env["ORBIS_TRACE_WAIT"] = "1"
        else:
            env.pop("ORBIS_TRACE_WAIT", None)
        if _pick("debug_pm4", self.cfg["debug_pm4"]):
            env["ORBIS_LOG_PM4"] = "trace"
        else:
            env.pop("ORBIS_LOG_PM4", None)
        for cfg_k, env_k in (("debug_gcn", "ORBIS_GCN_DEBUG"), ("debug_3d", "ORBIS_LOG_3D"),
                             ("debug_tex", "ORBIS_LOG_TEX"), ("debug_d3d12", "ORBIS_D3D12_DEBUG")):
            if _pick(cfg_k, self.cfg.get(cfg_k, False)):
                env[env_k] = "1"
            else:
                env.pop(env_k, None)
        df = str(self.cfg.get("dump_frame", "") or "").strip()
        if df.isdigit() and int(df) > 0:
            dump_dir = self.cfg.storage("logs_dir")
            dump_dir.mkdir(parents=True, exist_ok=True)
            env["ORBIS_DUMP_FRAME"] = df
            env["ORBIS_DUMP_RT"] = df
            env["ORBIS_DUMP_DIR"] = str(dump_dir)
            env["ORBIS_DUMP_PATH"] = str(dump_dir / f"frame_{df}.bmp")
        else:
            for k in ("ORBIS_DUMP_FRAME", "ORBIS_DUMP_RT", "ORBIS_DUMP_DIR", "ORBIS_DUMP_PATH"):
                env.pop(k, None)

        ov = gcfg.get("sysmodule_overrides") or {}
        allow = sorted(k for k, m in ov.items() if m == "lle")
        deny = sorted(k for k, m in ov.items() if m in ("hle", "off"))
        if allow:
            env["ORBIS_SYSMODULES_ALLOW"] = ",".join(allow)
        else:
            env.pop("ORBIS_SYSMODULES_ALLOW", None)
        if deny:
            env["ORBIS_SYSMODULES_DENY"] = ",".join(deny)
        else:
            env.pop("ORBIS_SYSMODULES_DENY", None)
        if g:
            ini_p = self._game_ini_path(g)
            if ini_p.is_file():
                env["ORBIS_GAME_CONFIG"] = str(ini_p)
            else:
                env.pop("ORBIS_GAME_CONFIG", None)
        else:
            env.pop("ORBIS_GAME_CONFIG", None)
        return env

    def _prompt_install_pkgtool(self) -> Path | None:
        choice = messagebox.askyesnocancel(
            APP_NAME,
            "PkgTool.exe (LibOrbisPkg) est introuvable.\n"
            "Il est indispensable pour extraire les fichiers .pkg PS4.\n\n"
            "• Oui : télécharger et installer automatiquement dans tools/PkgTool\n"
            "• Non : sélectionner un PkgTool.exe déjà présent sur le PC\n"
            "• Annuler : annuler le lancement",
        )
        if choice is None:
            return None
        if choice is False:
            picked = filedialog.askopenfilename(title="Sélectionner PkgTool.exe",
                                                filetypes=[("PkgTool.exe", "PkgTool.exe"), ("Exécutable", "*.exe")])
            return Path(picked) if picked else None

        dest_dir = REPO_ROOT / "tools" / "PkgTool"
        dest_dir.mkdir(parents=True, exist_ok=True)
        win = ctk.CTkToplevel(self.root)
        win.title(f"{APP_NAME} — Installation de PkgTool")
        win.geometry("460x160")
        win.configure(fg_color=self.BG)
        win.transient(self.root)
        win.grab_set()
        lbl = ctk.CTkLabel(win, text="Téléchargement de LibOrbisPkg depuis GitHub…", text_color=self.FG)
        lbl.pack(padx=20, pady=(20, 10))
        bar = ctk.CTkProgressBar(win, width=400)
        bar.pack(padx=20, pady=8)
        bar.configure(mode="indeterminate")
        bar.start()

        res: list[Path | None] = [None]
        err: list[str] = [""]
        done = threading.Event()

        def dl() -> None:
            try:
                rel = _http_get_json("https://api.github.com/repos/maxton/LibOrbisPkg/releases/latest", timeout=8.0)
                if not rel:
                    raise RuntimeError("Impossible de contacter GitHub.")
                zip_url = ""
                for a in rel.get("assets", []):
                    n = a.get("name", "").lower()
                    if "pkgtool" in n and n.endswith(".zip"):
                        zip_url = a.get("browser_download_url", "")
                        break
                if not zip_url:
                    raise RuntimeError("Archive PkgTool introuvable dans la release.")
                zpath = dest_dir / "PkgTool.zip"
                req = urllib.request.Request(zip_url, headers={"User-Agent": "OrbisEmu/1.0"})
                with urllib.request.urlopen(req, timeout=20.0) as r:
                    zpath.write_bytes(r.read())
                with zipfile.ZipFile(zpath, "r") as zf:
                    zf.extractall(dest_dir)
                zpath.unlink(missing_ok=True)
                pt = dest_dir / "PkgTool.exe"
                if not pt.is_file():
                    for p in dest_dir.rglob("PkgTool.exe"):
                        pt = p
                        break
                if pt.is_file():
                    res[0] = pt
                else:
                    raise RuntimeError("PkgTool.exe absent de l'archive.")
            except Exception as exc:
                err[0] = str(exc)
            finally:
                done.set()

        threading.Thread(target=dl, daemon=True).start()
        while not done.is_set():
            win.update()
            time.sleep(0.05)
        bar.stop()
        win.destroy()
        if err[0]:
            messagebox.showerror(APP_NAME, f"Échec de l'installation de PkgTool :\n{err[0]}")
            return None
        return res[0]

    def _extract_pkg_with_progress(self, pkg_path: Path, pkgtool: Path) -> bool:
        out_dir = self.cfg.storage("pkg_cache") / pkg_path.stem
        eboot = out_dir / "uroot" / "eboot.bin"
        if eboot.is_file() or (out_dir / "eboot.bin").is_file():
            return True

        out_dir.mkdir(parents=True, exist_ok=True)
        win = ctk.CTkToplevel(self.root)
        win.title(f"{APP_NAME} — Extraction du package")
        win.geometry("540x210")
        win.configure(fg_color=self.BG)
        win.transient(self.root)
        win.grab_set()

        ctk.CTkLabel(win, text=f"Extraction : {pkg_path.name}", text_color="#ffffff",
                     font=ctk.CTkFont("Segoe UI", 14, "bold")).pack(anchor="w", padx=20, pady=(16, 4))
        info_lbl = ctk.CTkLabel(win, text="Initialisation de PkgTool…", text_color=self.FG_DIM,
                                font=ctk.CTkFont("Segoe UI", 12))
        info_lbl.pack(anchor="w", padx=20, pady=(0, 8))
        bar = ctk.CTkProgressBar(win, width=500)
        bar.pack(padx=20, pady=4)
        bar.configure(mode="indeterminate")
        bar.start()
        file_lbl = ctk.CTkLabel(win, text="", text_color=self.FG_DIM, font=ctk.CTkFont("Consolas", 11))
        file_lbl.pack(anchor="w", padx=20, pady=(6, 12))

        cancelled = [False]
        proc_ref: list[subprocess.Popen | None] = [None]
        ok = [False]
        done = threading.Event()
        pkg_size = max(1, pkg_path.stat().st_size)

        def cancel() -> None:
            cancelled[0] = True
            if proc_ref[0] and proc_ref[0].poll() is None:
                proc_ref[0].terminate()

        ctk.CTkButton(win, text="Annuler", width=100, fg_color=self.SURFACE_ALT, hover_color="#2c3342",
                      command=cancel).pack(anchor="e", padx=20, pady=(0, 14))

        def run_extract() -> None:
            try:
                for extra in ([], ["--passcode", "00000000000000000000000000000000"]):
                    if cancelled[0]:
                        break
                    cmd = [str(pkgtool), "pkg_extract", *extra, str(pkg_path), str(out_dir)]
                    proc_ref[0] = subprocess.Popen(cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                                                   creationflags=getattr(subprocess, "CREATE_NO_WINDOW", 0))
                    rc = proc_ref[0].wait()
                    if eboot.is_file() or (out_dir / "eboot.bin").is_file():
                        ok[0] = True
                        break
                    if rc == 0:
                        ok[0] = True
                        break
            finally:
                done.set()

        threading.Thread(target=run_extract, daemon=True).start()
        t0 = time.time()
        while not done.is_set():
            elapsed = int(time.time() - t0)
            n_files = 0
            cur_bytes = 0
            last_name = ""
            try:
                for dp, _, fns in os.walk(out_dir):
                    n_files += len(fns)
                    for fn in fns[-1:]:
                        last_name = fn
                    for fn in fns:
                        try:
                            cur_bytes += (Path(dp) / fn).stat().st_size
                        except OSError:
                            pass
            except OSError:
                pass
            pct = min(99, int(cur_bytes * 100 / pkg_size))
            info_lbl.configure(
                text=f"{n_files} fichier(s) extrait(s) • {format_size(cur_bytes)} / {format_size(pkg_size)} "
                     f"(~{pct}%) • {elapsed // 60:02d}:{elapsed % 60:02d}"
            )
            if last_name:
                file_lbl.configure(text=f"Fichier : {last_name[:56]}")
            win.update()
            time.sleep(0.15)

        bar.stop()
        win.destroy()
        return ok[0] and not cancelled[0]

    def launch_selected(self) -> None:
        if not self.selected:
            return
        self.run_game(self.selected)

    def run_game(self, g: dict) -> None:
        if self.process and self.process.poll() is None:
            messagebox.showwarning(APP_NAME, "Un jeu est déjà en cours. Arrêtez-le d'abord.")
            return
        emu = Path(self.cfg["emu_path"] or "")
        if not emu.is_file():
            if messagebox.askyesno(APP_NAME, "orbis_emu.exe est introuvable.\n\nOuvrir les paramètres pour le choisir ?"):
                self.show_page("settings")
            return

        target = Path(g["path"])
        if target.suffix.lower() == ".pkg":
            out_dir = self.cfg.storage("pkg_cache") / target.stem
            if not (out_dir / "uroot" / "eboot.bin").is_file() and not (out_dir / "eboot.bin").is_file():
                pt = find_pkgtool(str(emu))
                if not pt:
                    pt = self._prompt_install_pkgtool()
                    if not pt:
                        return
                if not self._extract_pkg_with_progress(target, pt):
                    messagebox.showerror(APP_NAME, "L'extraction du fichier .pkg a échoué ou a été annulée.")
                    return

        env = self.emu_env(g)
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
        self.btn_play.configure(state="disabled")
        self.btn_stop.configure(state="normal")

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
        batch: list[str] = []
        done = False
        try:
            for _ in range(2000):
                msg = self.log_queue.get_nowait()
                if isinstance(msg, tuple) and msg[0] == "__SCAN_DONE__":
                    self.games = msg[1]
                    self._render_library()
                    self.status_var.set(f"{len(self.games)} jeu(x) dans la bibliothèque.")
                elif msg == "__PROCESS_DONE__":
                    done = True
                    break
                else:
                    batch.append(msg)
        except queue.Empty:
            pass
        if batch:
            chunk = "".join(batch)
            self.append_log(chunk)
            if self.log_file:
                self.log_file.write(chunk)
                self.log_file.flush()
        if done:
            self.btn_play.configure(state="normal" if self.selected else "disabled")
            self.btn_stop.configure(state="disabled")
            self.run_var.set("")
            if self.log_file:
                self.log_file.close()
                self.log_file = None
        if self.process and self.process.poll() is None:
            el = int(time.time() - self.run_started)
            self.run_var.set(f"En cours : {getattr(self, 'running_title', '')[:22]}\n{el // 60:02d}:{el % 60:02d}")
        self.root.after(50, self._poll_logs)

    # ------------------------------------------------------------------ modules systeme
    def _build_sysmodules(self, page: ctk.CTkFrame) -> None:
        ctk.CTkLabel(page, text="Modules système PS4", text_color="#ffffff",
                     font=ctk.CTkFont("Segoe UI", 22, "bold")).pack(anchor="w")
        ctk.CTkLabel(
            page, text_color=self.FG_DIM, wraplength=900, justify="left", font=ctk.CTkFont("Segoe UI", 12),
            text="Certains jeux fonctionnent mieux avec les librairies déchiffrées du firmware PS4 (ex : libSceNgs2). "
                 "Seuls les modules recommandés remplacent le HLE ; les autres restent émulés."
        ).pack(anchor="w", pady=(4, 12))

        bar = ctk.CTkFrame(page, fg_color="transparent")
        bar.pack(fill=tk.X, pady=(0, 10))
        ctk.CTkButton(bar, text="Installer depuis un dossier…", fg_color=self.PS_BLUE, hover_color=self.PS_BLUE_HOVER,
                      command=self.install_sysmodules_dir).pack(side=tk.LEFT)
        ctk.CTkButton(bar, text="Fichiers / .zip…", fg_color=self.SURFACE_ALT, hover_color="#2c3342",
                      command=self.install_sysmodules_files).pack(side=tk.LEFT, padx=8)
        ctk.CTkButton(bar, text="Ouvrir le dossier", fg_color=self.SURFACE_ALT, hover_color="#2c3342",
                      command=lambda: open_in_explorer(self.cfg.storage("sysmodules_dir"))).pack(side=tk.LEFT)
        self.sm_enabled = tk.BooleanVar(value=bool(self.cfg["sysmodules"]))
        ctk.CTkCheckBox(bar, text="Utiliser les modules installés", variable=self.sm_enabled,
                        command=self._toggle_sysmodules).pack(side=tk.RIGHT)

        frame = ctk.CTkFrame(page, fg_color=self.SURFACE, corner_radius=8, border_width=1, border_color=self.BORDER)
        frame.pack(fill=tk.BOTH, expand=True)
        cols = ("module", "statut", "fichier", "role")
        self.sm_tree = ttk.Treeview(frame, columns=cols, show="headings")
        for c, t, w in (("module", "Module", 170), ("statut", "Statut", 180), ("fichier", "Fichier", 190),
                        ("role", "Rôle", 380)):
            self.sm_tree.heading(c, text=t)
            self.sm_tree.column(c, width=w, anchor="w")
        self.sm_tree.tag_configure("ok", foreground=self.GREEN)
        self.sm_tree.tag_configure("missing", foreground=self.FG_DIM)
        self.sm_tree.tag_configure("bad", foreground=self.RED)
        self.sm_tree.tag_configure("hle", foreground=self.YELLOW)
        sb = ttk.Scrollbar(frame, orient=tk.VERTICAL, command=self.sm_tree.yview)
        self.sm_tree.configure(yscrollcommand=sb.set)
        self.sm_tree.pack(side=tk.LEFT, fill=tk.BOTH, expand=True, padx=2, pady=2)
        sb.pack(side=tk.RIGHT, fill=tk.Y)
        self.sm_summary = ctk.CTkLabel(page, text="", text_color=self.FG_DIM, font=ctk.CTkFont("Segoe UI", 12))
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
                    st, tag = f"Installé ({why})", "ok"
                    usable += 1
                else:
                    st, tag = why, "bad"
                rows.append((name, st, p.name, role, tag))
            else:
                st = "Recommandé • absent" if rec else ("Émulé (HLE)" if hle else "Absent")
                rows.append((name, st, "—", role, "hle" if hle else "missing"))
        for key, p in sorted(files.items()):
            if key not in known:
                ok, why = module_file_status(p)
                installed += 1
                usable += ok
                rows.append((p.stem, why, p.name, "Autre module", "ok" if ok else "bad"))
        for r in rows:
            self.sm_tree.insert("", tk.END, values=r[:4], tags=(r[4],))
        state = "activés" if self.cfg["sysmodules"] else "désactivés"
        self.sm_summary.configure(text=f"{installed} module(s) installé(s), {usable} utilisable(s) • Modules {state} • {d}")

    def install_sysmodules_dir(self) -> None:
        src = filedialog.askdirectory(title="Dossier contenant des .sprx")
        if src:
            self._install_modules([p for p in Path(src).rglob("*") if p.suffix.lower() in (".sprx", ".prx")])

    def install_sysmodules_files(self) -> None:
        picked = filedialog.askopenfilenames(
            title="Modules .sprx ou archive .zip",
            filetypes=[("Modules ou archive", "*.sprx;*.prx;*.zip"), ("Tous", "*.*")],
        )
        if not picked:
            return
        files: list[Path] = []
        for s in picked:
            p = Path(s)
            if p.suffix.lower() == ".zip":
                files.extend(self._extract_zip_modules(p))
            elif p.suffix.lower() in (".sprx", ".prx"):
                files.append(p)
        self._install_modules(files)

    def _extract_zip_modules(self, zpath: Path) -> list[Path]:
        dest = self.cfg.storage("sysmodules_dir")
        dest.mkdir(parents=True, exist_ok=True)
        extracted: list[Path] = []
        try:
            with zipfile.ZipFile(zpath, "r") as zf:
                for info in zf.infolist():
                    if info.is_dir():
                        continue
                    name = Path(info.filename).name
                    if not name.lower().endswith((".sprx", ".prx")):
                        continue
                    target = dest / name
                    with zf.open(info) as src, target.open("wb") as dst:
                        shutil.copyfileobj(src, dst)
                    extracted.append(target)
        except Exception as exc:
            messagebox.showerror(APP_NAME, f"Impossible de lire l'archive {zpath.name} :\n{exc}")
        return extracted

    def _install_modules(self, files: list[Path]) -> None:
        if not files:
            messagebox.showinfo(APP_NAME, "Aucun fichier .sprx / .prx trouvé.")
            return
        dest = self.cfg.storage("sysmodules_dir")
        dest.mkdir(parents=True, exist_ok=True)
        valid, encrypted = [], []
        for p in files:
            ok, why = module_file_status(p)
            (valid if ok else encrypted).append((p, why))
        if not valid:
            messagebox.showerror(APP_NAME, f"Aucun module déchiffré valide trouvé ({len(encrypted)} refusé(s)).")
            return
        jobs = [(p, dest / p.name) for p, _ in valid if p.resolve() != (dest / p.name).resolve()]
        if jobs:
            self._copy_with_progress(jobs, "Installation des modules système")
        if messagebox.askyesno(APP_NAME, f"{len(valid)} module(s) installé(s).\nActiver les modules système ?"):
            self.cfg["sysmodules"] = True
            self.sm_enabled.set(True)
            self.cfg.save()
        self.refresh_sysmodules()

    def _copy_with_progress(self, jobs: list[tuple[Path, Path]], title: str) -> None:
        for src, dst in jobs:
            dst.parent.mkdir(parents=True, exist_ok=True)
            shutil.copy2(src, dst)

    # ------------------------------------------------------------------ stockage
    def _build_storage(self, page: ctk.CTkFrame) -> None:
        ctk.CTkLabel(page, text="Stockage", text_color="#ffffff",
                     font=ctk.CTkFont("Segoe UI", 22, "bold")).pack(anchor="w")
        ctk.CTkLabel(page, text_color=self.FG_DIM, font=ctk.CTkFont("Segoe UI", 12),
                     text="Choisissez où Orbis Emu range ses fichiers (cache PKG, sauvegardes, modules, journaux).").pack(
            anchor="w", pady=(4, 12))

        rootc = ctk.CTkFrame(page, fg_color=self.SURFACE, corner_radius=8, border_width=1, border_color=self.BORDER)
        rootc.pack(fill=tk.X)
        rootc.columnconfigure(1, weight=1)
        ctk.CTkLabel(rootc, text="Dossier principal", text_color="#ffffff",
                     font=ctk.CTkFont("Segoe UI", 13, "bold")).grid(row=0, column=0, padx=14, pady=12, sticky="w")
        self.root_var = tk.StringVar()
        ctk.CTkEntry(rootc, textvariable=self.root_var, state="readonly",
                     fg_color=self.BG, border_color=self.BORDER).grid(row=0, column=1, sticky="ew", pady=12)
        ctk.CTkButton(rootc, text="Changer…", width=90, fg_color=self.SURFACE_ALT,
                      command=self._choose_storage_root).grid(row=0, column=2, padx=(8, 0), pady=12)
        ctk.CTkButton(rootc, text="Ouvrir", width=74, fg_color=self.SURFACE_ALT,
                      command=lambda: open_in_explorer(Path(self.root_var.get()))).grid(row=0, column=3, padx=(8, 14), pady=12)

        self.storage_rows: dict[str, tuple[tk.StringVar, ctk.CTkLabel]] = {}
        grid = ctk.CTkFrame(page, fg_color=self.SURFACE, corner_radius=8, border_width=1, border_color=self.BORDER)
        grid.pack(fill=tk.X, pady=(12, 0))
        grid.columnconfigure(1, weight=1)
        for r, (key, (_, label, desc)) in enumerate(STORAGE_LAYOUT.items()):
            ctk.CTkLabel(grid, text=label, text_color=self.FG, font=ctk.CTkFont("Segoe UI", 12, "bold")).grid(
                row=r * 2, column=0, sticky="w", padx=(14, 12), pady=(10, 0))
            var = tk.StringVar()
            ctk.CTkEntry(grid, textvariable=var, state="readonly",
                         fg_color=self.BG, border_color=self.BORDER).grid(row=r * 2, column=1, sticky="ew", pady=(10, 0))
            size_lbl = ctk.CTkLabel(grid, text="", text_color=self.FG_DIM, width=80, anchor="e")
            size_lbl.grid(row=r * 2, column=2, padx=8, pady=(10, 0))
            ctk.CTkButton(grid, text="Changer…", width=84, fg_color=self.SURFACE_ALT,
                          command=lambda k=key: self._choose_storage(k)).grid(row=r * 2, column=3, pady=(10, 0))
            ctk.CTkButton(grid, text="Ouvrir", width=68, fg_color=self.SURFACE_ALT,
                          command=lambda k=key: open_in_explorer(self.cfg.storage(k))).grid(row=r * 2, column=4, padx=(6, 0), pady=(10, 0))
            ctk.CTkButton(grid, text="Défaut", width=68, fg_color=self.SURFACE_ALT,
                          command=lambda k=key: self._reset_storage(k)).grid(row=r * 2, column=5, padx=(6, 14), pady=(10, 0))
            ctk.CTkLabel(grid, text=desc, text_color=self.FG_DIM, font=ctk.CTkFont("Segoe UI", 11)).grid(
                row=r * 2 + 1, column=1, sticky="w", pady=(0, 4))
            self.storage_rows[key] = (var, size_lbl)

        extra = ctk.CTkFrame(page, fg_color=self.SURFACE, corner_radius=8, border_width=1, border_color=self.BORDER)
        extra.pack(fill=tk.BOTH, expand=True, pady=(12, 0))
        ctk.CTkLabel(extra, text="Autres dossiers de jeux", text_color="#ffffff",
                     font=ctk.CTkFont("Segoe UI", 13, "bold")).pack(anchor="w", padx=14, pady=(10, 4))
        self.extra_list = tk.Listbox(extra, bg=self.BG, fg=self.FG, selectbackground=self.PS_BLUE, height=4,
                                     relief=tk.FLAT, highlightthickness=0, font=("Segoe UI", 10))
        self.extra_list.pack(fill=tk.BOTH, expand=True, padx=14, pady=4)
        eb = ctk.CTkFrame(extra, fg_color="transparent")
        eb.pack(fill=tk.X, padx=14, pady=(4, 12))
        ctk.CTkButton(eb, text="Ajouter…", width=90, fg_color=self.SURFACE_ALT,
                      command=lambda: (self.add_game_dir(), self.refresh_storage())).pack(side=tk.LEFT)
        ctk.CTkButton(eb, text="Retirer", width=90, fg_color=self.SURFACE_ALT,
                      command=self._remove_extra_dir).pack(side=tk.LEFT, padx=8)

    def refresh_storage(self) -> None:
        self.root_var.set(str(Path(self.cfg["storage_root"] or default_storage_root())))
        for key, (var, size_lbl) in self.storage_rows.items():
            p = self.cfg.storage(key)
            var.set(str(p))
            size_lbl.configure(text=format_size(dir_size(p)) if p.is_dir() else "—")
        self.extra_list.delete(0, tk.END)
        for d in self.cfg["extra_game_dirs"]:
            self.extra_list.insert(tk.END, d)

    def _choose_storage_root(self) -> None:
        d = filedialog.askdirectory(title="Choisir le dossier principal Orbis")
        if not d:
            return
        self.cfg["storage_root"] = d
        self.cfg.save()
        self.refresh_storage()
        self.scan_games()

    def _choose_storage(self, key: str) -> None:
        d = filedialog.askdirectory(title=f"Choisir : {STORAGE_LAYOUT[key][1]}")
        if not d:
            return
        self.cfg[key] = d
        self.cfg.save()
        self.refresh_storage()
        if key in ("games_dir", "pkg_cache"):
            self.scan_games()

    def _reset_storage(self, key: str) -> None:
        self.cfg[key] = ""
        self.cfg.save()
        self.refresh_storage()

    def _remove_extra_dir(self) -> None:
        sel = self.extra_list.curselection()
        if sel:
            dirs = list(self.cfg["extra_game_dirs"])
            dirs.pop(sel[0])
            self.cfg["extra_game_dirs"] = dirs
            self.cfg.save()
            self.refresh_storage()
            self.scan_games()

    # ------------------------------------------------------------------ parametres
    def _build_settings(self, page: ctk.CTkFrame) -> None:
        ctk.CTkLabel(page, text="Paramètres", text_color="#ffffff",
                     font=ctk.CTkFont("Segoe UI", 22, "bold")).pack(anchor="w", pady=(0, 12))
        c = ctk.CTkFrame(page, fg_color=self.SURFACE, corner_radius=8, border_width=1, border_color=self.BORDER)
        c.pack(fill=tk.X)
        c.columnconfigure(1, weight=1)
        ctk.CTkLabel(c, text="Émulateur", text_color="#ffffff",
                     font=ctk.CTkFont("Segoe UI", 13, "bold")).grid(row=0, column=0, sticky="w", padx=14, pady=(14, 4))
        self.emu_var = tk.StringVar(value=self.cfg["emu_path"])
        ctk.CTkEntry(c, textvariable=self.emu_var, fg_color=self.BG, border_color=self.BORDER).grid(
            row=0, column=1, sticky="ew", pady=(14, 4))
        ctk.CTkButton(c, text="Parcourir…", width=95, fg_color=self.SURFACE_ALT,
                      command=self._browse_emu).grid(row=0, column=2, padx=(8, 0), pady=(14, 4))
        ctk.CTkButton(c, text="Détecter", width=85, fg_color=self.SURFACE_ALT,
                      command=self._detect_emu).grid(row=0, column=3, padx=(8, 14), pady=(14, 4))
        self.emu_state = ctk.CTkLabel(c, text="", text_color=self.FG_DIM, font=ctk.CTkFont("Segoe UI", 12))
        self.emu_state.grid(row=1, column=1, sticky="w", pady=(0, 12))
        self._update_emu_state()

        opts = ctk.CTkFrame(page, fg_color=self.SURFACE, corner_radius=8, border_width=1, border_color=self.BORDER)
        opts.pack(fill=tk.X, pady=(12, 0))
        ctk.CTkLabel(opts, text="Options", text_color="#ffffff",
                     font=ctk.CTkFont("Segoe UI", 13, "bold")).pack(anchor="w", padx=14, pady=(12, 8))
        self.opt_vars = {}
        for key, text, hint in (
                ("gcn_pipeline", "Pipeline graphique GCN (shaders traduits)", "Recommandé."),
                ("sysmodules", "Utiliser les modules système installés", "Voir la page Modules système."),
                ("discord", "Discord Rich Presence", "Affiche le jeu en cours sur Discord."),
                ("save_logs", "Enregistrer les journaux de jeu", "Dans le dossier Journaux."),
                ("debug_hle", "Debug HLE détaillé (ORBIS_LOG_HLE)", "Journalise chaque appel HLE (utile pour les chargements infinis)."),
                ("debug_wait", "Debug attentes / blocages (ORBIS_TRACE_WAIT)", "Trace les attentes bloquantes et événements de synchro."),
                ("debug_pm4", "Debug PM4 GPU (ORBIS_LOG_PM4)", "Trace les paquets PM4 GPU dans pm4.log."),
                ("debug_gcn", "Debug shaders GCN (ORBIS_GCN_DEBUG)", "Exporte les shaders HLSL (debug/fail/all) et les états draw."),
                ("debug_3d", "Stats rendu 3D / Perf (ORBIS_LOG_3D)", "Affiche RENDER_STATS et temps CPU/GPU à chaque frame."),
                ("debug_tex", "Debug textures T# (ORBIS_LOG_TEX)", "Journalise le décodage et re-hachage des textures."),
                ("debug_d3d12", "Validation D3D12 (ORBIS_D3D12_DEBUG)", "Active la couche de debug Direct3D 12 (plus lent).")):
            v = tk.BooleanVar(value=bool(self.cfg[key]))
            self.opt_vars[key] = v
            row = ctk.CTkFrame(opts, fg_color="transparent")
            row.pack(fill=tk.X, padx=14, pady=4)
            ctk.CTkCheckBox(row, text=text, variable=v, command=lambda k=key: self._set_opt(k)).pack(side=tk.LEFT)
            ctk.CTkLabel(row, text="  " + hint, text_color=self.FG_DIM, font=ctk.CTkFont("Segoe UI", 11)).pack(side=tk.LEFT)
        df_row = ctk.CTkFrame(opts, fg_color="transparent")
        df_row.pack(fill=tk.X, padx=14, pady=(6, 4))
        ctk.CTkLabel(df_row, text="Dump frame & RT (ORBIS_DUMP_FRAME / RT) :", text_color=self.FG,
                     font=ctk.CTkFont("Segoe UI", 12, "bold")).pack(side=tk.LEFT)
        self.dump_frame_var = tk.StringVar(value=str(self.cfg.get("dump_frame", "")))
        df_entry = ctk.CTkEntry(df_row, textvariable=self.dump_frame_var, width=90,
                                placeholder_text="ex: 120", fg_color=self.BG, border_color=self.BORDER)
        df_entry.pack(side=tk.LEFT, padx=(10, 8))
        df_entry.bind("<FocusOut>", lambda _e: self._save_dump_frame())
        df_entry.bind("<Return>", lambda _e: self._save_dump_frame())
        ctk.CTkLabel(df_row, text="Numéro de frame à capturer en BMP dans Journaux (vide = désactivé).",
                     text_color=self.FG_DIM, font=ctk.CTkFont("Segoe UI", 11)).pack(side=tk.LEFT)
        ctk.CTkFrame(opts, fg_color="transparent", height=8).pack()

        info = ctk.CTkFrame(page, fg_color=self.SURFACE, corner_radius=8, border_width=1, border_color=self.BORDER)
        info.pack(fill=tk.X, pady=(12, 0))
        ctk.CTkLabel(info, text="Avancé", text_color="#ffffff",
                     font=ctk.CTkFont("Segoe UI", 13, "bold")).pack(anchor="w", padx=14, pady=(12, 4))
        ctk.CTkLabel(info, text_color=self.FG_DIM, font=ctk.CTkFont("Segoe UI", 12),
                     text="Les réglages avancés se trouvent dans orbis_emu.ini à côté de orbis_emu.exe.").pack(
            anchor="w", padx=14)
        ctk.CTkButton(info, text="Ouvrir orbis_emu.ini", width=160, fg_color=self.SURFACE_ALT,
                      command=self._open_ini).pack(anchor="w", padx=14, pady=(8, 14))

    def _set_opt(self, key: str) -> None:
        self.cfg[key] = bool(self.opt_vars[key].get())
        if key == "sysmodules":
            self.sm_enabled.set(self.cfg[key])
        self.cfg.save()

    def _save_dump_frame(self) -> None:
        val = self.dump_frame_var.get().strip()
        if val and not val.isdigit():
            val = ""
            self.dump_frame_var.set("")
        self.cfg["dump_frame"] = val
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
            self.emu_state.configure(
                text=f"Trouvé ({format_size(p.stat().st_size)}, modifié le {time.strftime('%d/%m/%Y %H:%M', time.localtime(p.stat().st_mtime))})"
            )
        else:
            self.emu_state.configure(text="Introuvable : compilez avec build.bat puis cliquez sur « Détecter ».")

    def _open_ini(self) -> None:
        emu = Path(self.cfg["emu_path"] or "")
        if not emu.is_file():
            messagebox.showinfo(APP_NAME, "Choisissez d'abord l'émulateur.")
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
    def _build_log(self, page: ctk.CTkFrame) -> None:
        top = ctk.CTkFrame(page, fg_color="transparent")
        top.pack(fill=tk.X, pady=(0, 10))
        ctk.CTkLabel(top, text="Journal d'exécution", text_color="#ffffff",
                     font=ctk.CTkFont("Segoe UI", 22, "bold")).pack(side=tk.LEFT)
        ctk.CTkButton(top, text="Effacer", width=80, fg_color=self.SURFACE_ALT,
                      command=self.clear_log).pack(side=tk.RIGHT)
        ctk.CTkButton(top, text="Dossier des journaux", width=150, fg_color=self.SURFACE_ALT,
                      command=lambda: open_in_explorer(self.cfg.storage("logs_dir"))).pack(side=tk.RIGHT, padx=8)
        self.log_box = ctk.CTkTextbox(page, fg_color=self.SURFACE, text_color="#d4dce8",
                                      border_width=1, border_color=self.BORDER,
                                      font=ctk.CTkFont("Consolas", 11), state="disabled")
        self.log_box.pack(fill=tk.BOTH, expand=True)

    def append_log(self, text: str) -> None:
        self.log_box.configure(state="normal")
        self.log_box.insert(tk.END, text)
        if int(self.log_box.index("end-1c").split(".")[0]) > 4000:
            self.log_box.delete("1.0", "1000.0")
        self.log_box.see(tk.END)
        self.log_box.configure(state="disabled")

    def clear_log(self) -> None:
        self.log_box.configure(state="normal")
        self.log_box.delete("1.0", tk.END)
        self.log_box.configure(state="disabled")

    def run_wizard(self) -> None:
        Wizard(self)

    def _on_close(self) -> None:
        if self.process and self.process.poll() is None:
            if not messagebox.askyesno(APP_NAME, "Un jeu est en cours. L'arrêter et quitter ?"):
                return
            self.process.terminate()
        self.cover_pool.shutdown(wait=False)
        self.root.destroy()


# ---------------------------------------------------------------------------
# Assistant de premiere configuration
# ---------------------------------------------------------------------------
class Wizard:
    def __init__(self, app: OrbisApp) -> None:
        self.app = app
        self.win = ctk.CTkToplevel(app.root)
        self.win.title(f"{APP_NAME} — Assistant de configuration")
        self.win.geometry("600x400")
        self.win.configure(fg_color=app.BG)
        self.win.transient(app.root)
        self.win.grab_set()
        self.step = 0

        self.emu_v = tk.StringVar(value=app.cfg["emu_path"] or find_emulator())
        self.root_v = tk.StringVar(value=app.cfg["storage_root"] or str(default_storage_root()))
        self.games_v = tk.StringVar(value=app.cfg["games_dir"] or "")

        self.head = ctk.CTkLabel(self.win, text="", text_color="#ffffff", font=ctk.CTkFont("Segoe UI", 18, "bold"))
        self.head.pack(anchor="w", padx=24, pady=(20, 8))
        self.body = ctk.CTkFrame(self.win, fg_color=app.BG)
        self.body.pack(fill=tk.BOTH, expand=True, padx=24, pady=6)

        nav = ctk.CTkFrame(self.win, fg_color="transparent")
        nav.pack(fill=tk.X, padx=24, pady=(8, 18))
        self.b_back = ctk.CTkButton(nav, text="Précédent", width=96, fg_color=app.SURFACE_ALT,
                                    command=lambda: self.go(-1))
        self.b_back.pack(side=tk.LEFT)
        self.b_next = ctk.CTkButton(nav, text="Suivant", width=110, fg_color=app.PS_BLUE,
                                    hover_color=app.PS_BLUE_HOVER, command=lambda: self.go(1))
        self.b_next.pack(side=tk.RIGHT)
        self.pages = [self.p_welcome, self.p_emu, self.p_storage, self.p_games, self.p_done]
        self.render()

    def clear(self) -> None:
        for w in self.body.winfo_children():
            w.destroy()

    def text(self, t: str) -> None:
        ctk.CTkLabel(self.body, text=t, text_color=self.app.FG, wraplength=540, justify="left",
                     font=ctk.CTkFont("Segoe UI", 13)).pack(anchor="w", pady=(0, 14))

    def path_row(self, var: tk.StringVar, kind: str) -> None:
        r = ctk.CTkFrame(self.body, fg_color="transparent")
        r.pack(fill=tk.X, pady=6)
        ctk.CTkEntry(r, textvariable=var, fg_color=self.app.SURFACE, border_color=self.app.BORDER).pack(
            side=tk.LEFT, fill=tk.X, expand=True)

        def pick() -> None:
            p = filedialog.askopenfilename(filetypes=[("Exécutable", "*.exe")]) if kind == "exe" else filedialog.askdirectory()
            if p:
                var.set(p)

        ctk.CTkButton(r, text="Parcourir…", width=96, fg_color=self.app.SURFACE_ALT, command=pick).pack(
            side=tk.LEFT, padx=(8, 0))

    def render(self) -> None:
        self.clear()
        self.b_back.configure(state="normal" if self.step > 0 else "disabled")
        self.b_next.configure(text="Terminer" if self.step == len(self.pages) - 1 else "Suivant")
        self.pages[self.step]()

    def go(self, d: int) -> None:
        if d > 0 and self.step == len(self.pages) - 1:
            self.finish()
            return
        self.step = max(0, min(len(self.pages) - 1, self.step + d))
        self.render()

    def p_welcome(self) -> None:
        self.head.configure(text="Bienvenue dans Orbis Emu")
        self.text("Cet assistant configure l'émulateur en quelques secondes : emplacement de orbis_emu.exe, "
                  "dossier de stockage et dossier des jeux.")

    def p_emu(self) -> None:
        self.head.configure(text="1. Émulateur (orbis_emu.exe)")
        self.text("Vérifiez l'emplacement de l'exécutable orbis_emu.exe :")
        self.path_row(self.emu_v, "exe")

    def p_storage(self) -> None:
        self.head.configure(text="2. Dossier de stockage")
        self.text("Dossier utilisé pour les sauvegardes, le cache PKG, les modules et les journaux :")
        self.path_row(self.root_v, "dir")

    def p_games(self) -> None:
        self.head.configure(text="3. Dossier de vos jeux (optionnel)")
        self.text("Dossier contenant vos fichiers .pkg ou jeux extraits :")
        self.path_row(self.games_v, "dir")

    def p_done(self) -> None:
        self.head.configure(text="Configuration prête")
        self.text("Cliquez sur « Terminer » pour ouvrir votre bibliothèque.")

    def finish(self) -> None:
        self.app.cfg["emu_path"] = self.emu_v.get().strip()
        self.app.cfg["storage_root"] = self.root_v.get().strip()
        gd = self.games_v.get().strip()
        if gd and gd not in self.app.cfg["extra_game_dirs"]:
            self.app.cfg["extra_game_dirs"].append(gd)
        self.app.cfg["first_run_done"] = True
        self.app.cfg.save()
        self.win.destroy()
        self.app.scan_games()


def main() -> None:
    root = ctk.CTk()
    OrbisApp(root)
    root.mainloop()


if __name__ == "__main__":
    main()
