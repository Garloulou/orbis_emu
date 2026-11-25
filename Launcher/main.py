#!/usr/bin/env python3
import json
import os
import queue
import struct
import subprocess
import sys
import threading
import tkinter as tk
from pathlib import Path
from tkinter import filedialog, messagebox, ttk

CONFIG_FILE = Path(__file__).with_name("launcher_config.json")
SUPPORTED_EXTS = {".bin", ".elf", ".self"}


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
            if fmt == 0x0204:  # Chaîne UTF-8
                v_start = data_table_off + data_off
                raw_val = data[v_start : v_start + data_len].split(b"\x00", 1)[0]
                info[key] = raw_val.decode("utf-8", errors="ignore").strip()
    except Exception:
        pass
    return info


class EmuLauncherApp:
    def __init__(self, root: tk.Tk) -> None:
        self.root = root
        self.root.title("Orbis Emulator — ROM & Binary Launcher")
        self.root.geometry("1020x660")
        self.root.minsize(820, 520)

        self.process: subprocess.Popen | None = None
        self.log_queue: queue.Queue[str] = queue.Queue()
        self.entries: list[dict[str, str]] = []

        self.emu_path_var = tk.StringVar()
        self.roms_dir_var = tk.StringVar()
        self.search_var = tk.StringVar()
        self.status_var = tk.StringVar(value="Prêt.")

        self._setup_style()
        self._build_ui()
        self._load_config()

        self.search_var.trace_add("write", lambda *_: self._refresh_tree())
        self.root.protocol("WM_DELETE_WINDOW", self._on_close)
        self._poll_logs()

    def _setup_style(self) -> None:
        bg = "#1e1e2e"
        panel = "#181825"
        fg = "#cdd6f4"
        accent = "#89b4fa"
        select_bg = "#313244"

        self.root.configure(bg=bg)
        style = ttk.Style(self.root)
        style.theme_use("clam")

        style.configure(".", background=bg, foreground=fg, fieldbackground=panel, bordercolor="#313244")
        style.configure("TFrame", background=bg)
        style.configure("TLabel", background=bg, foreground=fg, font=("Segoe UI", 9))
        style.configure("Header.TLabel", font=("Segoe UI", 10, "bold"), foreground=accent)
        style.configure("TButton", background="#313244", foreground=fg, padding=(10, 5), font=("Segoe UI", 9))
        style.map("TButton", background=[("active", "#45475a")])
        style.configure("Accent.TButton", background=accent, foreground="#11111b", font=("Segoe UI", 9, "bold"))
        style.map("Accent.TButton", background=[("active", "#b4befe")])
        style.configure("Danger.TButton", background="#f38ba8", foreground="#11111b", font=("Segoe UI", 9, "bold"))
        style.map("Danger.TButton", background=[("active", "#eba0ac")])

        style.configure(
            "Treeview",
            background=panel,
            foreground=fg,
            fieldbackground=panel,
            rowheight=26,
            font=("Segoe UI", 9),
        )
        style.configure("Treeview.Heading", background="#313244", foreground=accent, font=("Segoe UI", 9, "bold"))
        style.map("Treeview", background=[("selected", select_bg)], foreground=[("selected", "#ffffff")])

    def _build_ui(self) -> None:
        # --- Barre de configuration (Émulateur + Dossier Jeux) ---
        cfg_frame = ttk.Frame(self.root, padding=10)
        cfg_frame.pack(fill=tk.X)
        cfg_frame.columnconfigure(1, weight=1)

        ttk.Label(cfg_frame, text="Émulateur :", style="Header.TLabel").grid(row=0, column=0, sticky="w", padx=(0, 8))
        ttk.Entry(cfg_frame, textvariable=self.emu_path_var).grid(row=0, column=1, sticky="ew", padx=(0, 6))
        ttk.Button(cfg_frame, text="Parcourir...", command=self._browse_emu).grid(row=0, column=2, padx=(0, 6))

        ttk.Label(cfg_frame, text="Dossier ROMs :", style="Header.TLabel").grid(
            row=1, column=0, sticky="w", padx=(0, 8), pady=(6, 0)
        )
        ttk.Entry(cfg_frame, textvariable=self.roms_dir_var).grid(row=1, column=1, sticky="ew", padx=(0, 6), pady=(6, 0))
        ttk.Button(cfg_frame, text="Parcourir...", command=self._browse_roms).grid(row=1, column=2, padx=(0, 6), pady=(6, 0))
        ttk.Button(cfg_frame, text="Scanner", command=self.scan_roms).grid(row=1, column=3, pady=(6, 0))

        # --- Barre de filtre et d'actions ---
        bar_frame = ttk.Frame(self.root, padding=(10, 0, 10, 8))
        bar_frame.pack(fill=tk.X)

        ttk.Label(bar_frame, text="Filtrer :").pack(side=tk.LEFT, padx=(0, 6))
        search_entry = ttk.Entry(bar_frame, textvariable=self.search_var, width=28)
        search_entry.pack(side=tk.LEFT, padx=(0, 12))

        self.btn_launch = ttk.Button(bar_frame, text="▶ Lancer la sélection", style="Accent.TButton", command=self.launch_selected)
        self.btn_launch.pack(side=tk.LEFT, padx=(0, 6))

        ttk.Button(bar_frame, text="Lancer un fichier...", command=self.launch_direct_file).pack(side=tk.LEFT, padx=(0, 6))

        self.btn_stop = ttk.Button(bar_frame, text="■ Stopper", style="Danger.TButton", command=self.stop_process, state=tk.DISABLED)
        self.btn_stop.pack(side=tk.LEFT, padx=(0, 6))

        ttk.Button(bar_frame, text="Effacer logs", command=self._clear_logs).pack(side=tk.RIGHT)

        # --- Panneau principal scindé (Liste des binaires / Console logs) ---
        paned = ttk.PanedWindow(self.root, orient=tk.VERTICAL)
        paned.pack(fill=tk.BOTH, expand=True, padx=10, pady=(0, 6))

        # Liste des jeux / binaires
        tree_frame = ttk.Frame(paned)
        columns = ("title_id", "title", "binary", "path")
        self.tree = ttk.Treeview(tree_frame, columns=columns, show="headings", selectmode="browse")
        self.tree.heading("title_id", text="Title ID")
        self.tree.heading("title", text="Nom / Dossier")
        self.tree.heading("binary", text="Binaire")
        self.tree.heading("path", text="Chemin complet")

        self.tree.column("title_id", width=110, anchor="center", stretch=False)
        self.tree.column("title", width=260, anchor="w")
        self.tree.column("binary", width=120, anchor="w", stretch=False)
        self.tree.column("path", width=460, anchor="w")

        tree_scroll = ttk.Scrollbar(tree_frame, orient=tk.VERTICAL, command=self.tree.yview)
        self.tree.configure(yscrollcommand=tree_scroll.set)
        self.tree.pack(side=tk.LEFT, fill=tk.BOTH, expand=True)
        tree_scroll.pack(side=tk.RIGHT, fill=tk.Y)

        self.tree.bind("<Double-1>", lambda _: self.launch_selected())
        self.tree.bind("<Return>", lambda _: self.launch_selected())
        paned.add(tree_frame, weight=3)

        # Console de sortie temps réel
        log_frame = ttk.Frame(paned)
        self.log_text = tk.Text(
            log_frame,
            bg="#11111b",
            fg="#a6e3a1",
            insertbackground="#cdd6f4",
            font=("Consolas" if sys.platform == "win32" else "Monospace", 9),
            relief=tk.FLAT,
            state=tk.DISABLED,
            wrap=tk.NONE,
        )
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
        status_bar = ttk.Label(self.root, textvariable=self.status_var, relief=tk.SUNKEN, anchor="w", padding=(8, 3))
        status_bar.pack(fill=tk.X, side=tk.BOTTOM)

    def _load_config(self) -> None:
        if CONFIG_FILE.exists():
            try:
                cfg = json.loads(CONFIG_FILE.read_text(encoding="utf-8"))
                self.emu_path_var.set(cfg.get("emu_path", ""))
                self.roms_dir_var.set(cfg.get("roms_dir", ""))
                if self.roms_dir_var.get():
                    self.scan_roms()
            except Exception:
                pass

    def _save_config(self) -> None:
        cfg = {
            "emu_path": self.emu_path_var.get().strip(),
            "roms_dir": self.roms_dir_var.get().strip(),
        }
        try:
            CONFIG_FILE.write_text(json.dumps(cfg, indent=2), encoding="utf-8")
        except Exception:
            pass

    def _browse_emu(self) -> None:
        filetypes = [("Exécutable", "*.exe"), ("Tous les fichiers", "*.*")] if sys.platform == "win32" else [("Tous les fichiers", "*")]
        path = filedialog.askopenfilename(title="Sélectionner l'exécutable de l'émulateur", filetypes=filetypes)
        if path:
            self.emu_path_var.set(path)
            self._save_config()

    def _browse_roms(self) -> None:
        folder = filedialog.askdirectory(title="Sélectionner le dossier contenant les ROMs / jeux")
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

        for dirpath, dirnames, filenames in os.walk(root_dir):
            # Ignore les sous-dossiers système/modules PRX pour éviter le bruit
            dirnames[:] = [d for d in dirnames if d.lower() not in {"sce_module", "sce_sys", ".git"}]
            current_dir = Path(dirpath)
            sfo_info = parse_param_sfo(current_dir / "sce_sys" / "param.sfo")

            for fname in filenames:
                fpath = current_dir / fname
                lower = fname.lower()
                if lower == "eboot.bin" or fpath.suffix.lower() in {".elf", ".self"}:
                    title_id = sfo_info.get("TITLE_ID", "HOMEBREW" if fpath.suffix.lower() == ".elf" else "—")
                    title = sfo_info.get("TITLE") or current_dir.name
                    self.entries.append(
                        {
                            "title_id": title_id,
                            "title": title,
                            "binary": fname,
                            "path": str(fpath),
                        }
                    )

        self.entries.sort(key=lambda x: (x["title"].lower(), x["binary"].lower()))
        self._refresh_tree()
        self.status_var.set(f"{len(self.entries)} binaire(s) détecté(s) dans {root_dir}")

    def _refresh_tree(self) -> None:
        query = self.search_var.get().strip().lower()
        for item in self.tree.get_children():
            self.tree.delete(item)

        for entry in self.entries:
            if (
                not query
                or query in entry["title"].lower()
                or query in entry["title_id"].lower()
                or query in entry["binary"].lower()
            ):
                self.tree.insert(
                    "",
                    tk.END,
                    values=(entry["title_id"], entry["title"], entry["binary"], entry["path"]),
                )

    def launch_selected(self) -> None:
        selected = self.tree.selection()
        if not selected:
            messagebox.showinfo("Aucune sélection", "Sélectionne un jeu ou un binaire dans la liste.")
            return
        values = self.tree.item(selected[0], "values")
        self._run_binary(values[3])

    def launch_direct_file(self) -> None:
        path = filedialog.askopenfilename(
            title="Choisir un fichier eboot.bin / .elf / .self",
            filetypes=[("Binaires PS4", "*.bin *.elf *.self"), ("Tous les fichiers", "*.*")],
        )
        if path:
            self._run_binary(path)

    def _run_binary(self, target_path: str) -> None:
        if self.process and self.process.poll() is None:
            messagebox.showwarning("Émulateur actif", "Une instance est déjà en cours. Stoppe-la d'abord.")
            return

        emu_path = Path(self.emu_path_var.get().strip())
        if not emu_path.is_file():
            messagebox.showerror("Émulateur introuvable", "Configure d'abord le chemin vers l'exécutable de l'émulateur.")
            return

        self._save_config()
        self._clear_logs()
        self._append_log(f"[Launcher] Exécution : \"{emu_path}\" \"{target_path}\"\n" + "=" * 72 + "\n")

        self.btn_launch.configure(state=tk.DISABLED)
        self.btn_stop.configure(state=tk.NORMAL)
        self.status_var.set(f"En cours d'exécution : {Path(target_path).name}")

        def worker() -> None:
            try:
                self.process = subprocess.Popen(
                    [str(emu_path), target_path],
                    cwd=str(emu_path.parent),
                    stdout=subprocess.PIPE,
                    stderr=subprocess.STDOUT,
                    text=True,
                    encoding="utf-8",
                    errors="replace",
                    bufsize=1,
                )
                assert self.process.stdout is not None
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
        self.root.after(40, self._poll_logs)

    def _append_log(self, text: str) -> None:
        self.log_text.configure(state=tk.NORMAL)
        self.log_text.insert(tk.END, text)
        self.log_text.see(tk.END)
        self.log_text.configure(state=tk.DISABLED)

    def _clear_logs(self) -> None:
        self.log_text.configure(state=tk.NORMAL)
        self.log_text.delete("1.0", tk.END)
        self.log_text.configure(state=tk.DISABLED)

    def _on_close(self) -> None:
        if self.process and self.process.poll() is None:
            self.process.terminate()
        self._save_config()
        self.root.destroy()


if __name__ == "__main__":
    root = tk.Tk()
    app = EmuLauncherApp(root)
    root.mainloop()