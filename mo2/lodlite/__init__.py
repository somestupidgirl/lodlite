"""lodlite for Mod Organizer 2: brings distant LOD up to date with the load order before the game starts.

MO2 maps the enabled mod folders into the game's Data folder each time it starts a program, right after
its about-to-run callbacks (OrganizerCore::beforeRun). LOD written from this callback, new chunks and
new worlds included, is therefore part of the game's Data; LOD written while the game runs would not be.

The build itself is lodlite_cli (next to this file): incremental, so a start with nothing changed costs
about 1-2 seconds, and a changed load order rebuilds only the chunks whose inputs changed. It reads the
load order itself (plugins, loose files, archives), with or without PGLite or any other patcher.
Also registers a Tools menu entry ("lodlite: Update LOD") for manual incremental or forced rebuilds.
"""
import subprocess
import time
from pathlib import Path
from typing import List

import mobase

try:
    from PyQt6.QtCore import QEventLoop, QProcess, Qt
    from PyQt6.QtGui import QIcon
    from PyQt6.QtWidgets import QApplication, QMessageBox, QProgressDialog
except ImportError:  # MO2 before 2.5
    from PyQt5.QtCore import QEventLoop, QProcess, Qt
    from PyQt5.QtGui import QIcon
    from PyQt5.QtWidgets import QApplication, QMessageBox, QProgressDialog


class Progress:
    """Turns the CLI's output into "world k of n" (see WorldLodRun in src/cli/World.cpp)."""

    def __init__(self):
        self.total = 0
        self.done = 0
        self.world = ""
        self.building = False

    def feed(self, line: str):
        if line.startswith("worlds with LOD"):
            head = line.split(":", 2)
            if len(head) > 1 and head[1].strip().isdigit():
                self.total = int(head[1].strip())
        elif line.startswith("rebuilding "):
            self.building = True
        elif line.startswith("--- "):
            self.building = True
            self.world = line[4:].strip()
            self.done += 1
        elif ": up to date" in line:
            self.world = line.split(":", 1)[0]
            self.done += 1

    def label(self, last: str) -> str:
        if not self.total or not self.world:
            return f"Updating distant LOD...\n{last[:110]}" if self.building else "Checking distant LOD..."
        verb = "Updating world" if self.building else "Checking world"
        return f"{verb} {min(self.done, self.total)} of {self.total}: {self.world}\n{last[:110]}"


class Lodlite(mobase.IPluginTool):
    def __init__(self):
        super().__init__()
        self._org = None
        self._window = None
        self._warned_preflight = False

    def init(self, organizer: mobase.IOrganizer) -> bool:
        self._org = organizer
        organizer.onUserInterfaceInitialized(lambda window: setattr(self, "_window", window))
        organizer.onAboutToRun(lambda app: self._about_to_run(app))
        return True

    def name(self) -> str:
        return "lodlite"

    def author(self) -> str:
        return "Mentally0Unstable"

    def description(self) -> str:
        return "Updates lodlite's distant LOD from the load order before the game starts (and from the Tools menu)."

    def version(self) -> mobase.VersionInfo:
        return mobase.VersionInfo(0, 7, 7, mobase.ReleaseType.ALPHA)

    def displayName(self) -> str:
        return "lodlite: Update LOD"

    def tooltip(self) -> str:
        return "Run an incremental or forced lodlite distant LOD update for the active profile."

    def icon(self) -> QIcon:
        return QIcon()

    def settings(self) -> List[mobase.PluginSetting]:
        return [
            mobase.PluginSetting("executables", "Programs (file names, separated by ;) that get up-to-date LOD before they start",
                                 "skse64_loader.exe;SkyrimSE.exe"),
            mobase.PluginSetting("output_mod", "The mod that receives the LOD; uncheck it to disable lodlite", "lodlite - Output"),
            mobase.PluginSetting("runtime_mod", "The SKSE runtime mod (lodlite.dll) paired with the output mod", "lodlite"),
            mobase.PluginSetting(
                "ultra_trees",
                "Ultra tree LOD: trees with a 3D tree LOD model (<tree>_<CRC32>passthru_lod.nif, from tree LOD packs) draw it in the nearest LOD level (4) instead of a billboard; costs GPU time",
                False,
            ),
            mobase.PluginSetting("crown_brightness", "Tree LOD models: factor on the vertex colours of crown shapes (DynDOLOD's CrownBrightness; 1.0 = unchanged, 0 to 4)", "1.0"),
            mobase.PluginSetting("trunk_brightness", "Tree LOD models: factor on the vertex colours of trunk shapes (DynDOLOD's TrunkBrightness; 1.0 = unchanged, 0 to 4)", "1.0"),
            mobase.PluginSetting("flat_trunk_brightness", "Tree LOD models: factor on the vertex colours of hybrid models' flat trunk shapes (DynDOLOD's FlatTrunkBrightness; 1.0 = unchanged, 0 to 4)", "1.0"),
            mobase.PluginSetting(
                "terrain_vertex_colors",
                "Bake landscape vertex colors (LAND VCLR) into terrain LOD textures (disable if a mod or shader disables landscape vertex colors in game)",
                True,
            ),
            mobase.PluginSetting(
                "seasons",
                "Build seasonal LOD for Seasons of Skyrim (WIN/SPR/SUM/AUT object and terrain LOD from its Data\\Seasons swap files) when po3_SeasonsOfSkyrim.dll is installed",
                True,
            ),
            mobase.PluginSetting(
                "map_lod32",
                "Generate Object LOD 32 (.32.bto) for 3D world map mods (ACMOS / A Quality World Map / uLockedObjectMapLOD=32). Leave off for Flat World Map Framework (FWMF) / paper maps",
                False,
            ),
            mobase.PluginSetting(
                "exclude_worlds",
                "Worldspace editor IDs to skip (separated by , or ;), e.g. DLC2SolstheimWorld, WyrmstoothWorld",
                "",
            ),
        ]

    def _setting(self, key: str):
        return self._org.pluginSetting(self.name(), key)

    def _bool_setting(self, key: str, default: bool = True) -> bool:
        val = self._setting(key)
        if isinstance(val, bool):
            return val
        if isinstance(val, str):
            s = val.strip().lower()
            if not s:
                return default
            return s not in ("0", "false", "no", "off")
        return default if val is None else bool(val)

    def _float_setting(self, key: str, default: float = 1.0) -> float:
        # Stored as text: MO2's PluginSetting takes no float default ("failed to initialize plugin").
        val = self._setting(key)
        try:
            f = float(val)
        except (TypeError, ValueError):
            return default
        return min(max(f, 0.0), 4.0)

    def _parent(self):
        return self._window or QApplication.activeWindow()

    def display(self) -> None:
        """Tools menu action: manual incremental or forced LOD update without launching the game."""
        mod = str(self._setting("output_mod"))
        mods = self._org.modList()
        state = mods.state(mod)
        if (state & mobase.ModState.EXISTS) and not (state & mobase.ModState.ACTIVE):
            QMessageBox.information(
                self._parent(),
                "lodlite",
                f'The output mod "{mod}" is disabled in this profile.\n\nEnable "{mod}" in the left pane to update LOD.',
            )
            return
        box = QMessageBox(self._parent())
        box.setWindowTitle("lodlite")
        box.setText(f'Update distant LOD into "{mod}" for profile "{self._org.profileName()}"?')
        box.setInformativeText("Incremental checks only changed inputs (~1.5 s if unchanged). Force rechecks every chunk.")
        btn_inc = box.addButton("Incremental Update", QMessageBox.ButtonRole.AcceptRole)
        btn_force = box.addButton("Force Recheck (--force 1)", QMessageBox.ButtonRole.ActionRole)
        box.addButton(QMessageBox.StandardButton.Cancel)
        box.exec()
        clicked = box.clickedButton()
        if clicked not in (btn_inc, btn_force):
            return
        if not self._ensure_output_mod(mod):
            return
        self._preflight(mod, force_warn=True)
        self._run_cli(mod, force=(clicked == btn_force), for_launch=False)

    def _about_to_run(self, app: str) -> bool:
        programs = {p.strip().lower() for p in str(self._setting("executables")).split(";") if p.strip()}
        if Path(app).name.lower() not in programs:
            return True
        mod = str(self._setting("output_mod"))
        if not self._ensure_output_mod(mod):
            return True
        self._preflight(mod, force_warn=False)
        return self._run_cli(mod, force=False, for_launch=True)

    def _has_runtime_dll(self, runtime_mod: str) -> bool:
        """True if lodlite.dll is active under the configured runtime_mod, any enabled mod, overwrite, or Data."""
        mods = self._org.modList()
        if runtime_mod and (mods.state(runtime_mod) & mobase.ModState.ACTIVE):
            return True
        mods_root = Path(self._org.modsPath()) if self._org.modsPath() else None
        if mods_root is not None:
            for m in mods.allMods():
                if not (mods.state(m) & mobase.ModState.ACTIVE):
                    continue
                if (mods_root / m / "SKSE" / "Plugins" / "lodlite.dll").is_file():
                    return True
        overwrite = self._org.overwritePath()
        if overwrite and (Path(overwrite) / "SKSE" / "Plugins" / "lodlite.dll").is_file():
            return True
        game = self._org.managedGame()
        if game is not None:
            data_dir = game.dataDirectory().absolutePath()
            if data_dir and (Path(data_dir) / "SKSE" / "Plugins" / "lodlite.dll").is_file():
                return True
        return False

    def _preflight(self, output_mod: str, force_warn: bool) -> None:
        """Warns once per MO2 session about missing runtime DLL or conflicting LOD outputs winning over ours."""
        if self._warned_preflight and not force_warn:
            return
        mods = self._org.modList()
        warnings: List[str] = []

        runtime_mod = str(self._setting("runtime_mod") or "").strip()
        if not self._has_runtime_dll(runtime_mod):
            warnings.append(
                "- Runtime SKSE plugin (SKSE\\Plugins\\lodlite.dll) is disabled or missing: mid-ring landmarks, "
                "city stand-ins, and dynamic/animated LOD will not load in game."
            )

        out_prio = mods.priority(output_mod)
        conflict_tokens = ("dyndolod output", "xlodgen output", "pengulod - object", "pengulod - terrain", "anvillod")
        overwriting: List[str] = []
        for m in mods.allMods():
            if m == output_mod or not (mods.state(m) & mobase.ModState.ACTIVE):
                continue
            low = m.lower()
            if any(tok in low for tok in conflict_tokens) and mods.priority(m) > out_prio:
                overwriting.append(m)
        if overwriting:
            warnings.append(
                f'- These enabled LOD output mods have higher priority than "{output_mod}" and will overwrite it: '
                + ", ".join(overwriting)
            )

        if warnings:
            self._warned_preflight = True
            QMessageBox.warning(self._parent(), "lodlite preflight", "\n".join(warnings))

    def _ensure_output_mod(self, mod: str) -> bool:
        """The output mod exists, is enabled and wins over every other mod (other LOD outputs, the
        game's own LOD); False when it is disabled, which is how lodlite is switched off. MO2 writes modlist.txt and maps the
        folders after this callback, so a mod made here is in the game's Data at this start."""
        mods = self._org.modList()
        state = mods.state(mod)
        if not state & mobase.ModState.EXISTS:
            if self._org.createMod(mobase.GuessedString(mod)) is None:
                QMessageBox.warning(self._parent(), "lodlite", f'LOD not updated: MO2 could not create the mod "{mod}".')
                return False
            self._org.refresh(True)  # registers the new mod with the profile
            mods.setActive(mod, True)
            mods.setPriority(mod, max(mods.priority(m) for m in mods.allMods()))
            self._org.refresh(True)  # writes modlist.txt now
        elif not state & mobase.ModState.ACTIVE:
            return False  # the mod's checkbox is the on/off switch: disabled = no lodlite LOD, no build
        (Path(self._org.modsPath()) / mod).mkdir(parents=True, exist_ok=True)  # deleted outside MO2
        return True

    def _cleanup_tmp_files(self, out_dir: Path) -> None:
        """Sweeps any orphaned *.tmp files left by a previously killed build."""
        try:
            for p in out_dir.rglob("*.tmp"):
                try:
                    p.unlink()
                except OSError:
                    pass
        except OSError:
            pass

    def _run_cli(self, mod: str, force: bool, for_launch: bool) -> bool:
        cli = Path(__file__).parent / "lodlite_cli.exe"
        if not cli.is_file():
            QMessageBox.warning(self._parent(), "lodlite", f"LOD not updated: {cli} is missing.")
            return True
        out_dir = Path(self._org.modsPath()) / mod
        args = ["world", "--instance", self._org.basePath(), "--profile", self._org.profileName(),
                "--out", str(out_dir), "--world", "all"]
        mods_path = self._org.modsPath()
        if mods_path:
            args += ["--mods", mods_path]
        overwrite_path = self._org.overwritePath()
        if overwrite_path:
            args += ["--overwrite", overwrite_path]
        profile_path = self._org.profilePath()
        if profile_path:
            args += ["--profile-dir", profile_path]
        game = self._org.managedGame()
        if game is not None:
            game_dir = game.gameDirectory().absolutePath()
            if game_dir:
                args += ["--game", game_dir]
            data_dir = game.dataDirectory().absolutePath()
            if data_dir:
                args += ["--data", data_dir]
        try:
            prof = self._org.profile()
            if prof is not None and hasattr(prof, "absoluteIniFilePath"):
                ini_name = "Skyrim.ini"
                if game is not None and hasattr(game, "iniFiles"):
                    ini_files = list(game.iniFiles() or [])
                    if ini_files:
                        ini_name = Path(ini_files[0]).name
                skyrim_ini = prof.absoluteIniFilePath(ini_name)
                if not skyrim_ini and ini_name.lower() != "skyrim.ini":
                    skyrim_ini = prof.absoluteIniFilePath("Skyrim.ini")
                if skyrim_ini:
                    args += ["--skyrim-ini", skyrim_ini]
        except Exception:
            pass
        if self._bool_setting("ultra_trees", False):
            args += ["--ultra-trees", "4"]
        for key, flag in (("crown_brightness", "--crown-brightness"), ("trunk_brightness", "--trunk-brightness"),
                          ("flat_trunk_brightness", "--flat-trunk-brightness")):
            factor = self._float_setting(key)
            if abs(factor - 1.0) > 1e-6:
                args += [flag, f"{factor:g}"]
        if not self._bool_setting("terrain_vertex_colors", True):
            args += ["--terrain-vertex-colors", "0"]
        if not self._bool_setting("seasons", True):
            args += ["--seasons", "0"]
        if self._bool_setting("map_lod32", False):
            args += ["--map-lod32", "1"]
        exclude_worlds = str(self._setting("exclude_worlds") or "").strip()
        if exclude_worlds:
            args += ["--exclude-worlds", exclude_worlds]
        if force:
            args += ["--force", "1"]
        return self._build(cli, args, out_dir, Path(self._org.basePath()) / "logs" / "lodlite.log", for_launch)

    def _build(self, cli: Path, args: List[str], out_dir: Path, log: Path, for_launch: bool) -> bool:
        dialog = QProgressDialog("Checking distant LOD...", "Skip" if for_launch else "Cancel", 0, 0, self._parent())
        dialog.setWindowTitle("lodlite: checking distant LOD")
        dialog.setWindowModality(Qt.WindowModality.ApplicationModal)
        dialog.setMinimumDuration(3000 if for_launch else 0)  # avoids flashing on a ~1.5-2.5 s up-to-date launch
        dialog.setMinimumWidth(560)
        progress = Progress()
        lines: List[str] = []
        pending = [b""]
        process = QProcess()
        process.setProcessChannelMode(QProcess.ProcessChannelMode.MergedChannels)
        process.setWorkingDirectory(str(cli.parent))
        loop = QEventLoop()

        def read():
            data = pending[0] + bytes(process.readAllStandardOutput())
            parts = data.split(b"\n")
            pending[0] = parts.pop()
            for raw in parts:
                line = raw.decode("utf-8", "replace").rstrip()
                if line:
                    lines.append(line)
                    progress.feed(line)
            if lines:
                if progress.building:
                    dialog.setWindowTitle("lodlite: updating distant LOD")
                dialog.setMaximum(progress.total)
                dialog.setValue(min(progress.done, progress.total))
                dialog.setLabelText(progress.label(lines[-1]))

        process.readyReadStandardOutput.connect(read)
        process.finished.connect(loop.quit)
        dialog.canceled.connect(process.kill)
        started = time.time()
        process.start(str(cli), args)
        if not process.waitForStarted(10000):
            dialog.close()
            QMessageBox.warning(self._parent(), "lodlite", f"LOD not updated: {cli} did not start ({process.errorString()}).")
            return True
        if process.state() != QProcess.ProcessState.NotRunning:
            loop.exec()
        read()
        if pending[0]:
            lines.append(pending[0].decode("utf-8", "replace").rstrip())
        skipped = dialog.wasCanceled()
        dialog.close()
        code = process.exitCode() if process.exitStatus() == QProcess.ExitStatus.NormalExit else -1
        elapsed = time.time() - started
        if skipped or code != 0:
            self._cleanup_tmp_files(out_dir)
        try:
            log.parent.mkdir(parents=True, exist_ok=True)
            with open(log, "w", encoding="utf-8") as f:
                f.write(f"lodlite {time.strftime('%Y-%m-%d %H:%M:%S')}: {subprocess.list2cmdline([str(cli), *args])}\n")
                f.writelines(line + "\n" for line in lines)
                f.write(f"{'skipped by the user' if skipped else f'exit {code}'} after {elapsed:.1f} s\n")
        except OSError:
            pass
        if skipped:  # the game starts with the LOD as far as it got; the next start finishes it
            return True
        if code != 0:
            tail = "\n".join(lines[-8:])
            if for_launch:
                answer = QMessageBox.question(self._parent(), "lodlite",
                                              f"The LOD update failed (exit {code}).\n\n{tail}\n\nLog: {log}\n\nStart the game anyway?")
                return answer == QMessageBox.StandardButton.Yes
            QMessageBox.warning(self._parent(), "lodlite", f"The LOD update failed (exit {code}).\n\n{tail}\n\nLog: {log}")
            return False
        if not for_launch:
            tail = lines[-1] if lines else "Done."
            QMessageBox.information(self._parent(), "lodlite", f"LOD update finished in {elapsed:.1f} s.\n\n{tail}\n\nLog: {log}")
        return True


def createPlugin() -> mobase.IPlugin:
    return Lodlite()
