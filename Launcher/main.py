#!/usr/bin/env python3
import json
import os
import queue
import re
import struct
import subprocess
import sys
import threading
import tkinter as tk
from pathlib import Path
from tkinter import filedialog, messagebox, ttk

CONFIG_FILE = Path(__file__).with_name("launcher_config.json")
REPO_ROOT = Path(__file__).resolve().parent.parent
SUPPORTED_EXTS = {".bin", ".elf", ".self", ".pkg"}
CUSA_RE = re.compile(r"(CUSA\d{5})", re.IGNORECASE)


def format_size(num_bytes: int) -> str:
    if num_bytes <= 0:
        return "—"
    for unit in ("o", "Ko", "Mo", "Go"):
        if num_bytes < 1024.0:
            return f"{num_bytes:.1f} {unit}" if unit in ("Mo", "Go") else f"{int(num_bytes)} {unit}"
        num_bytes /= 1024.0
    return f"{num_bytes:.1f} To"


def parse_param_sfo(sfo_path: Path) -> dict[str, str]:
    """Extrait les métadonnées texte (TITLE, TITLE_ID, etc.) d'un fichier param.sfo PS4."""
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
                raw_val = data[v_start : v_start + data_len].split(b"\x00", 1)[0]
                info[key] = raw_val.decode("utf-8", errors="ignore").strip()
    except Exception:
        pass
    return info


def clean_pkg_title(stem: str, title_id: str) -> str:
    name = stem
    if title_id != "—":
        name = re.sub(rf"[_\-\[\(]*{re.escape(title_id)}[\]\)]*[_\-]*", " ", name, flags=re.IGNORECASE)
    name = re.sub(r"^[A-Z]{2}\d{4}-", "", name)
    name = re.sub(r"_\d{2}-[A-Z0-9]+-A\d+-V\d+$", "", name, flags=re.IGNORECASE)
    name = re.sub(r"\.v\d+\.\d+.*$", "", name, flags=re.IGNORECASE)
    name = name.replace("_", " ").replace(".", " ").strip(" -_")
    return re.sub(r"\s{2,}", " ", name) or stem


class EmuLauncherApp:
    # Palette PS4 Dark Modern
    BG = "#0b0f19"
    SURFACE = "#131a2a"
    SURFACE_ALT = "#1a2338"
    BORDER = "#24304a"
    FG = "#e6edf7"
    FG_DIM = "#8b9bb4"
    PS_BLUE = "#0070d1"
    PS_BLUE_HOVER = "#1a88ea"
    CYAN = "#38bdf8"
    GREEN = "#34d399"
    RED = "#ef4444"
    RED_HOVER = "#dc2626"
    DISABLED_BG = "#222b3e"
    DISABLED_FG = "#5a6882"

    def __init__(self, root: tk.Tk) -> None:
        self.root = root
        self.root.title("orbis_emu — PlayStation 4 Launcher")
        self.root.geometry("1120x720")
        self.root.minsize(900, 560)

        self.process: subprocess.Popen | None = None
        self.log_queue: queue.Queue[str] = queue.Queue()
        self.entries: list[dict[str, str]] = []

        self.emu_path_var = tk.StringVar()
        self.sysmodules_var = tk.BooleanVar(value=False)
        self.sysmodules_dir_var = tk.StringVar()
        self.discord_var = tk.BooleanVar(value=True)
        self.roms_dir_var = tk.StringVar()
        self.search_var = tk.StringVar()
        self.status_var = tk.StringVar(value="Prêt.")
        self.count_var = tk.StringVar(value="0 jeu(x)")

        self._setup_style()
        self._build_ui()
        self._load_config()

        self.search_var.trace_add("write", lambda *_: self._refresh_tree())
        self.root.protocol("WM_DELETE_WINDOW", self._on_close)
        self._poll_logs()

    def _setup_style(self) -> None:
        self.root.configure(bg=self.BG)
        style = ttk.Style(self.root)
        style.theme_use("clam")

        style.configure(".", background=self.BG, foreground=self.FG, fieldbackground=self.SURFACE, bordercolor=self.BORDER)
        style.configure("TFrame", background=self.BG)
        style.configure("Card.TFrame", background=self.SURFACE, relief="flat")
        style.configure("TLabel", background=self.BG, foreground=self.FG, font=("Segoe UI", 9))
        style.configure("Card.TLabel", background=self.SURFACE, foreground=self.FG, font=("Segoe UI", 9))
        style.configure("Dim.TLabel", background=self.SURFACE, foreground=self.FG_DIM, font=("Segoe UI", 9))
        style.configure("Title.TLabel", background=self.BG, foreground="#ffffff", font=("Segoe UI", 15, "bold"))
        style.configure("Sub.TLabel", background=self.BG, foreground=self.CYAN, font=("Segoe UI", 9))
        style.configure("Field.TLabel", background=self.SURFACE, foreground=self.CYAN, font=("Segoe UI", 9, "bold"))

        style.configure(
            "TEntry",
            fieldbackground=self.BG,
            foreground=self.FG,
            insertcolor=self.FG,
            bordercolor=self.BORDER,
            lightcolor=self.PS_BLUE,
            darkcolor=self.BORDER,
            padding=(8, 5),
        )

        style.configure(
            "TButton",
            background=self.SURFACE_ALT,
            foreground=self.FG,
            bordercolor=self.BORDER,
            focusthickness=0,
            padding=(12, 6),
            font=("Segoe UI", 9),
        )
        style.map(
            "TButton",
            background=[("disabled", self.DISABLED_BG), ("active", "#263350")],
            foreground=[("disabled", self.DISABLED_FG)],
        )

        style.configure(
            "Accent.TButton",
            background=self.PS_BLUE,
            foreground="#ffffff",
            bordercolor=self.PS_BLUE,
            padding=(14, 6),
            font=("Segoe UI", 9, "bold"),
        )
        style.map(
            "Accent.TButton",
            background=[("disabled", self.DISABLED_BG), ("active", self.PS_BLUE_HOVER)],
            foreground=[("disabled", self.DISABLED_FG)],
        )

        style.configure(
            "Danger.TButton",
            background=self.RED,
            foreground="#ffffff",
            bordercolor=self.RED,
            padding=(12, 6),
            font=("Segoe UI", 9, "bold"),
        )
        style.map(
            "Danger.TButton",
            background=[("disabled", self.DISABLED_BG), ("active", self.RED_HOVER)],
            foreground=[("disabled", self.DISABLED_FG)],
        )

        style.configure(
            "Treeview",
            background=self.SURFACE,
            foreground=self.FG,
            fieldbackground=self.SURFACE,
            bordercolor=self.BORDER,
            rowheight=30,
            font=("Segoe UI", 9),
        )
        style.configure(
            "Treeview.Heading",
            background=self.SURFACE_ALT,
            foreground=self.CYAN,
            bordercolor=self.BORDER,
            padding=(8, 6),
            font=("Segoe UI", 9, "bold"),
        )
        style.map("Treeview.Heading", background=[("active", "#263350")])
        style.map("Treeview", background=[("selected", self.PS_BLUE)], foreground=[("selected", "#ffffff")])

        style.configure("TPanedwindow", background=self.BG)
        style.configure("Vertical.TScrollbar", background=self.SURFACE_ALT, troughcolor=self.BG, bordercolor=self.BG, arrowcolor=self.FG_DIM)
        style.configure("Horizontal.TScrollbar", background=self.SURFACE_ALT, troughcolor=self.BG, bordercolor=self.BG, arrowcolor=self.FG_DIM)

    def _build_ui(self) -> None:
        # --- En-tête ---
        header = ttk.Frame(self.root, padding=(16, 12, 16, 8))
        header.pack(fill=tk.X)
        ttk.Label(header, text="ORBIS EMU", style="Title.TLabel").pack(side=tk.LEFT)
        ttk.Label(header, text="  •  PlayStation 4 HLE Emulator  •  Direct3D 11 & .PKG Ready", style="Sub.TLabel").pack(
            side=tk.LEFT, pady=(4, 0)
        )
        ttk.Label(header, textvariable=self.count_var, style="Sub.TLabel").pack(side=tk.RIGHT, pady=(4, 0))

        # --- Carte configuration ---
        cfg_card = ttk.Frame(self.root, style="Card.TFrame", padding=12)
        cfg_card.pack(fill=tk.X, padx=16, pady=(0, 10))
        cfg_card.columnconfigure(1, weight=1)

        ttk.Label(cfg_card, text="Émulateur", style="Field.TLabel").grid(row=0, column=0, sticky="w", padx=(0, 10))
        ttk.Entry(cfg_card, textvariable=self.emu_path_var).grid(row=0, column=1, sticky="ew", padx=(0, 8))
        ttk.Button(cfg_card, text="Parcourir...", command=self._browse_emu).grid(row=0, column=2, padx=(0, 6))

        ttk.Label(cfg_card, text="Dossier ROMs", style="Field.TLabel").grid(row=1, column=0, sticky="w", padx=(0, 10), pady=(8, 0))
        ttk.Entry(cfg_card, textvariable=self.roms_dir_var).grid(row=1, column=1, sticky="ew", padx=(0, 8), pady=(8, 0))
        ttk.Button(cfg_card, text="Parcourir...", command=self._browse_roms).grid(row=1, column=2, padx=(0, 6), pady=(8, 0))
        ttk.Button(cfg_card, text="↻ Scanner", style="Accent.TButton", command=self.scan_roms).grid(row=1, column=3, pady=(8, 0))

        # Modules systeme PS4 (optionnel) + Discord
        ttk.Checkbutton(cfg_card, text="Modules système PS4", variable=self.sysmodules_var,
                        command=self._save_config).grid(row=2, column=0, sticky="w", padx=(0, 10), pady=(8, 0))
        ttk.Entry(cfg_card, textvariable=self.sysmodules_dir_var).grid(row=2, column=1, sticky="ew", padx=(0, 8), pady=(8, 0))
        ttk.Button(cfg_card, text="Parcourir...", command=self._browse_sysmodules).grid(row=2, column=2, padx=(0, 6), pady=(8, 0))
        ttk.Checkbutton(cfg_card, text="Discord", variable=self.discord_var,
                        command=self._save_config).grid(row=2, column=3, sticky="w", pady=(8, 0))

        # --- Barre d'actions ---
        bar_frame = ttk.Frame(self.root, padding=(16, 0, 16, 10))
        bar_frame.pack(fill=tk.X)

        ttk.Label(bar_frame, text="Rechercher :").pack(side=tk.LEFT, padx=(0, 8))
        search_entry = ttk.Entry(bar_frame, textvariable=self.search_var, width=30)
        search_entry.pack(side=tk.LEFT, padx=(0, 14))

        self.btn_launch = ttk.Button(bar_frame, text="▶  Lancer la sélection", style="Accent.TButton", command=self.launch_selected)
        self.btn_launch.pack(side=tk.LEFT, padx=(0, 8))

        ttk.Button(bar_frame, text="📂 Lancer un fichier (.pkg / .bin)...", command=self.launch_direct_file).pack(side=tk.LEFT, padx=(0, 8))

        self.btn_stop = ttk.Button(bar_frame, text="■  Stopper", style="Danger.TButton", command=self.stop_process, state=tk.DISABLED)
        self.btn_stop.pack(side=tk.LEFT, padx=(0, 8))

        ttk.Button(bar_frame, text="Effacer logs", command=self._clear_logs).pack(side=tk.RIGHT)

        # --- Panneau principal (Liste des jeux / Console logs) ---
        paned = ttk.PanedWindow(self.root, orient=tk.VERTICAL)
        paned.pack(fill=tk.BOTH, expand=True, padx=16, pady=(0, 8))

        tree_frame = ttk.Frame(paned, style="Card.TFrame")
        columns = ("title_id", "title", "type", "size", "path")
        self.tree = ttk.Treeview(tree_frame, columns=columns, show="headings", selectmode="browse")
        self.tree.heading("title_id", text="Title ID")
        self.tree.heading("title", text="Jeu / Binaire")
        self.tree.heading("type", text="Format")
        self.tree.heading("size", text="Taille")
        self.tree.heading("path", text="Chemin complet")

        self.tree.column("title_id", width=110, anchor="center", stretch=False)
        self.tree.column("title", width=320, anchor="w")
        self.tree.column("type", width=110, anchor="center", stretch=False)
        self.tree.column("size", width=90, anchor="e", stretch=False)
        self.tree.column("path", width=440, anchor="w")

        self.tree.tag_configure("odd", background="#101624")
        self.tree.tag_configure("even", background=self.SURFACE)

        tree_scroll = ttk.Scrollbar(tree_frame, orient=tk.VERTICAL, command=self.tree.yview)
        self.tree.configure(yscrollcommand=tree_scroll.set)
        self.tree.pack(side=tk.LEFT, fill=tk.BOTH, expand=True)
        tree_scroll.pack(side=tk.RIGHT, fill=tk.Y)

        self.tree.bind("<Double-1>", lambda _: self.launch_selected())
        self.tree.bind("<Return>", lambda _: self.launch_selected())
        paned.add(tree_frame, weight=3)

        # Console temps réel avec coloration
        log_frame = ttk.Frame(paned, style="Card.TFrame")
        self.log_text = tk.Text(
            log_frame,
            bg="#080b12",
            fg="#cbd5e1",
            insertbackground=self.FG,
            font=("Consolas" if sys.platform == "win32" else "Monospace", 9),
            relief=tk.FLAT,
            padx=8,
            pady=6,
            state=tk.DISABLED,
            wrap=tk.NONE,
        )
        self.log_text.tag_configure("err", foreground="#f87171")
        self.log_text.tag_configure("warn", foreground="#fbbf24")
        self.log_text.tag_configure("ok", foreground="#34d399")
        self.log_text.tag_configure("info", foreground="#38bdf8")

        log_scroll_y = ttk.Scrollbar(log_frame, orient=tk.VERTICAL, command=self.log_text.yview)
        log_scroll_x = ttk.Scrollbar(log_frame, orient=tk.HORIZONTAL, command=self.log_text.xview)
        self.log_text.configure(yscrollcommand=log_scroll_y.set, xscrollcommand=log_scroll_x.set)

        self.log_text.grid(row=0, column=0, sticky="nsew")
        log_scroll_y.grid(row=0, column=1, sticky="ns")
        log_scroll_x.grid(row=1, column=0, sticky="ew")
        log_frame.rowconfigure(0, weight=1)
        log_frame.columnconfigure(0, weight=1)
        paned.add(log_frame, weight=2)

        # --- Barre de statut ---
        status_frame = ttk.Frame(self.root, style="Card.TFrame", padding=(16, 6))
        status_frame.pack(fill=tk.X, side=tk.BOTTOM)
        ttk.Label(status_frame, textvariable=self.status_var, style="Dim.TLabel", anchor="w").pack(fill=tk.X)

    def _load_config(self) -> None:
        cfg: dict[str, str] = {}
        if CONFIG_FILE.exists():
            try:
                cfg = json.loads(CONFIG_FILE.read_text(encoding="utf-8"))
            except Exception:
                cfg = {}

        emu = cfg.get("emu_path", "").strip()
        if not emu or not Path(emu).is_file():
            default_emu = REPO_ROOT / "build" / ("orbis_emu.exe" if sys.platform == "win32" else "orbis_emu")
            if default_emu.is_file():
                emu = str(default_emu)
        self.emu_path_var.set(emu)

        roms = cfg.get("roms_dir", "").strip()
        if not roms or not Path(roms).is_dir():
            for cand in (REPO_ROOT.parent / "ROMS PS4", REPO_ROOT.parent / "Extracted", REPO_ROOT / "build" / "pkg_cache"):
                if cand.is_dir():
                    roms = str(cand)
                    break
        self.roms_dir_var.set(roms)
        self.sysmodules_var.set(bool(cfg.get("sysmodules", False)))
        self.sysmodules_dir_var.set(str(cfg.get("sysmodules_dir", "")).strip())
        self.discord_var.set(bool(cfg.get("discord", True)))

        if roms and Path(roms).is_dir():
            self.scan_roms()

    def _save_config(self) -> None:
        cfg = {
            "emu_path": self.emu_path_var.get().strip(),
            "roms_dir": self.roms_dir_var.get().strip(),
            "sysmodules": bool(self.sysmodules_var.get()),
            "sysmodules_dir": self.sysmodules_dir_var.get().strip(),
            "discord": bool(self.discord_var.get()),
        }
        try:
            CONFIG_FILE.write_text(json.dumps(cfg, indent=2), encoding="utf-8")
        except Exception:
            pass

    def _browse_sysmodules(self) -> None:
        path = filedialog.askdirectory(title="Dossier des modules système PS4 (.sprx déchiffrés)")
        if path:
            self.sysmodules_dir_var.set(path)
            self.sysmodules_var.set(True)
            self._save_config()

    def _emu_env(self) -> dict[str, str]:
        """Variables d'environnement passees a l'emulateur (prioritaires sur orbis_emu.ini)."""
        env = dict(os.environ)
        env["ORBIS_SYSMODULES"] = "1" if self.sysmodules_var.get() else "0"
        sm_dir = self.sysmodules_dir_var.get().strip()
        if sm_dir:
            env["ORBIS_SYSMODULES_DIR"] = sm_dir
        env["ORBIS_DISCORD"] = "1" if self.discord_var.get() else "0"
        return env

    def _browse_emu(self) -> None:
        filetypes = [("Exécutable", "*.exe"), ("Tous les fichiers", "*.*")] if sys.platform == "win32" else [("Tous les fichiers", "*")]
        path = filedialog.askopenfilename(title="Sélectionner l'exécutable de l'émulateur", filetypes=filetypes)
        if path:
            self.emu_path_var.set(path)
            self._save_config()

    def _browse_roms(self) -> None:
        folder = filedialog.askdirectory(title="Sélectionner le dossier contenant les ROMs / .pkg / jeux")
        if folder:
            self.roms_dir_var.set(folder)
            self._save_config()
            self.scan_roms()

    def scan_roms(self) -> None:
        root_dir = Path(self.roms_dir_var.get().strip())
        if not root_dir.is_dir():
            self.status_var.set("Dossier ROMs invalide ou introuvable.")
            return

        self._save_config()
        self.entries.clear()
        seen_paths: set[str] = set()

        scan_roots = [root_dir]
        # Ajoute automatiquement Extracted/ s'il est juste à côté de ROMS PS4
        sibling_extracted = root_dir.parent / "Extracted"
        if sibling_extracted.is_dir() and sibling_extracted != root_dir:
            scan_roots.append(sibling_extracted)

        for base_dir in scan_roots:
            for dirpath, dirnames, filenames in os.walk(base_dir):
                dirnames[:] = [d for d in dirnames if d.lower() not in {"sce_module", "sce_sys", ".git", "pkg_cache"}]
                current_dir = Path(dirpath)
                sfo_info = parse_param_sfo(current_dir / "sce_sys" / "param.sfo")

                for fname in filenames:
                    fpath = current_dir / fname
                    lower = fname.lower()
                    ext = fpath.suffix.lower()
                    is_eboot = lower == "eboot.bin"
                    is_pkg = ext == ".pkg"
                    is_elf = ext in {".elf", ".self"}

                    if not (is_eboot or is_pkg or is_elf):
                        continue
                    resolved = str(fpath)
                    if resolved in seen_paths:
                        continue
                    seen_paths.add(resolved)

                    try:
                        size_str = format_size(fpath.stat().st_size)
                    except OSError:
                        size_str = "—"

                    if is_pkg:
                        m = CUSA_RE.search(fname) or CUSA_RE.search(current_dir.name)
                        title_id = m.group(1).upper() if m else "PKG"
                        title = clean_pkg_title(fpath.stem, title_id)
                        kind = "PKG"
                    elif is_eboot:
                        title_id = sfo_info.get("TITLE_ID") or "—"
                        if title_id == "—":
                            m = CUSA_RE.search(str(current_dir))
                            if m:
                                title_id = m.group(1).upper()
                        parent_name = current_dir.parent.name if current_dir.name.lower() == "uroot" else current_dir.name
                        title = sfo_info.get("TITLE") or parent_name
                        kind = "EXTRACTED"
                    else:
                        title_id = sfo_info.get("TITLE_ID", "HOMEBREW")
                        title = sfo_info.get("TITLE") or fpath.stem
                        kind = ext.lstrip(".").upper()

                    self.entries.append(
                        {
                            "title_id": title_id,
                            "title": title,
                            "type": kind,
                            "size": size_str,
                            "path": resolved,
                        }
                    )

        self.entries.sort(key=lambda x: (x["title"].lower(), x["type"]))
        self._refresh_tree()
        self.status_var.set(f"Scan terminé : {len(self.entries)} jeu(x) détecté(s).")

    def _refresh_tree(self) -> None:
        query = self.search_var.get().strip().lower()
        for item in self.tree.get_children():
            self.tree.delete(item)

        shown = 0
        for entry in self.entries:
            if (
                not query
                or query in entry["title"].lower()
                or query in entry["title_id"].lower()
                or query in entry["type"].lower()
            ):
                tag = "even" if shown % 2 == 0 else "odd"
                self.tree.insert(
                    "",
                    tk.END,
                    values=(entry["title_id"], entry["title"], entry["type"], entry["size"], entry["path"]),
                    tags=(tag,),
                )
                shown += 1
        self.count_var.set(f"{shown} jeu(x)")

    def launch_selected(self) -> None:
        selected = self.tree.selection()
        if not selected:
            messagebox.showinfo("Aucune sélection", "Sélectionne un jeu (.pkg ou eboot.bin) dans la liste.")
            return
        values = self.tree.item(selected[0], "values")
        self._run_binary(values[4])

    def launch_direct_file(self) -> None:
        path = filedialog.askopenfilename(
            title="Choisir un fichier .pkg / eboot.bin / .elf / .self",
            filetypes=[("Jeux & Binaires PS4", "*.pkg *.bin *.elf *.self"), ("Packages PS4 (.pkg)", "*.pkg"), ("Tous les fichiers", "*.*")],
        )
        if path:
            self._run_binary(path)

    def _run_binary(self, target_path: str) -> None:
        if self.process and self.process.poll() is None:
            messagebox.showwarning("Émulateur actif", "Une instance est déjà en cours. Stoppe-la d'abord.")
            return

        emu_path = Path(self.emu_path_var.get().strip())
        if not emu_path.is_file():
            messagebox.showerror("Émulateur introuvable", "Configure d'abord le chemin vers build\\orbis_emu.exe.")
            return

        self._save_config()
        self._clear_logs()
        self._append_log(f"[Launcher] Lancement : {Path(target_path).name}\n" + "=" * 72 + "\n")

        self.btn_launch.configure(state=tk.DISABLED)
        self.btn_stop.configure(state=tk.NORMAL)
        self.status_var.set(f"En cours d'exécution : {Path(target_path).name}")

        try:
            self.process = subprocess.Popen(
                [str(emu_path), target_path],
                cwd=str(emu_path.parent),
                env=self._emu_env(),
                stdout=subprocess.PIPE,
                stderr=subprocess.STDOUT,
                text=True,
                encoding="utf-8",
                errors="replace",
                bufsize=1,
            )
        except Exception as exc:
            self._append_log(f"\n[Launcher][ERREUR] {exc}\n")
            self.btn_launch.configure(state=tk.NORMAL)
            self.btn_stop.configure(state=tk.DISABLED)
            self.status_var.set("Prêt.")
            return

        def worker() -> None:
            try:
                assert self.process is not None and self.process.stdout is not None
                for line in self.process.stdout:
                    self.log_queue.put(line)
                code = self.process.wait()
                self.log_queue.put(f"\n[Launcher] Processus terminé (code de sortie : {code}).\n")
            except Exception as exc:
                self.log_queue.put(f"\n[Launcher][ERREUR] {exc}\n")
            finally:
                self.log_queue.put("__PROCESS_DONE__")

        threading.Thread(target=worker, daemon=True).start()

    def stop_process(self) -> None:
        if self.process and self.process.poll() is None:
            self.process.terminate()
            self.log_queue.put("\n[Launcher] Signal d'arrêt envoyé à l'émulateur.\n")

    def _poll_logs(self) -> None:
        try:
            while True:
                msg = self.log_queue.get_nowait()
                if msg == "__PROCESS_DONE__":
                    self.btn_launch.configure(state=tk.NORMAL)
                    self.btn_stop.configure(state=tk.DISABLED)
                    self.status_var.set("Prêt.")
                else:
                    self._append_log(msg)
        except queue.Empty:
            pass
        self.root.after(50, self._poll_logs)

    def _append_log(self, text: str) -> None:
        self.log_text.configure(state=tk.NORMAL)
        low = text.lower()
        tag = None
        if "erreur" in low or "crash" in low or "exception" in low:
            tag = "err"
        elif "non resolu" in low or "stub" in low or "avertissement" in low:
            tag = "warn"
        elif "[pkg]" in low or "[gnm]" in low or "[display]" in low or "[d3d11]" in low:
            tag = "info"
        elif "succes" in low or "prete" in low or "initialise" in low:
            tag = "ok"
        if tag:
            self.log_text.insert(tk.END, text, tag)
        else:
            self.log_text.insert(tk.END, text)
        self.log_text.see(tk.END)
        self.log_text.configure(state=tk.DISABLED)

    def _clear_logs(self) -> None:
        self.log_text.configure(state=tk.NORMAL)
        self.log_text.delete("1.0", tk.END)
        self.log_text.configure(state=tk.DISABLED)

    def _on_close(self) -> None:
        self.stop_process()
        self._save_config()
        self.root.destroy()


def main() -> None:
    root = tk.Tk()
    EmuLauncherApp(root)
    root.mainloop()


if __name__ == "__main__":
    main()
