"""Exercise fresh parallel installs offline in a disposable checkout and HOME."""
import hashlib
import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest
import zipfile

ROOT = Path(__file__).resolve().parents[1]
ENGINE = ROOT / "third_party/doomgeneric"
WADS = ("doom1.wad", "freedoom1.wad", "freedoom2.wad", "freedm.wad", "hacx.wad")


class BuildTests(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.repo = Path(tmp.name) / "source tree"
        self.repo.mkdir()
        for directory in ("scripts", "src", "rex", "web"):
            shutil.copytree(ROOT / directory, self.repo / directory)
        for file in ("Makefile", "VERSION"):
            shutil.copy(ROOT / file, self.repo)
        self.home = Path(tmp.name) / "empty home"
        self.home.mkdir()
        # Force git to use the exact local source already used for the tests.
        (self.home / ".gitconfig").write_text(
            f'[url "{ENGINE.as_uri()}"]\n\tinsteadOf = https://github.com/ozkl/doomgeneric.git\n')
        self.env = dict(os.environ, HOME=str(self.home), GIT_ALLOW_PROTOCOL="file",
                        GIT_CONFIG_NOSYSTEM="1", MAKEFLAGS="", MFLAGS="")
        self.env.pop("GIT_CONFIG_GLOBAL", None)
        for key in ("PREFIX", "REX_CONFIG_DIR", "BINDIR", "DATADIR"):
            self.env.pop(key, None)
        self.env["PATH"] = str(self.home) + ":" + self.env["PATH"]
        self.wads = self.repo / "wads"
        self.wads.mkdir()
        manifest = []
        for name in WADS:
            blob = b"IWAD" + bytes(8) + name.encode()
            (self.wads / name).write_bytes(blob)
            manifest.append(f"{hashlib.sha256(blob).hexdigest()}  {name}\n")
        (self.repo / "scripts/wads.sha256").write_text("".join(manifest))
        # No network requests from the fixture, even if the downloader changes.
        curl = self.home / "curl"
        curl.write_text('#!/bin/sh\nwhile [ "$1" != "-o" ]; do shift || exit 1; done\n'
                        'cp "$HOME/fake.zip" "$2"\n')
        curl.chmod(0o755)

    def run_make(self, target, success=True):
        result = subprocess.run(
            ["make", "-s", "-j4", target], cwd=self.repo, env=self.env,
            stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, timeout=120)
        self.assertEqual(result.returncode == 0, success, result.stdout[-1600:])
        return result.stdout

    def test_fresh_parallel_install_and_uninstall(self):
        (self.wads / "private.wad").write_bytes(b"custom")
        self.run_make("install")
        executable = self.home / ".local/bin/idrex"
        data = self.home / ".local/share/idrex"
        self.assertTrue(executable.is_file())
        self.run_make("check-install")
        launcher = self.home / ".config/rex/idrex.lua"
        pristine = launcher.read_bytes()
        launcher.write_bytes(b"-- stale\n")
        self.assertIn("idrex.lua", self.run_make("check-install", success=False))
        launcher.write_bytes(pristine)
        self.assertTrue((self.home / ".config/rex/idrex.lua").is_file())
        self.assertEqual(sorted(p.name for p in (data / "wads").iterdir()), sorted(WADS))
        self.assertNotIn("[cc]", self.run_make("all"))
        (data / "wads/private.wad").write_bytes(b"game")
        (data / "saves").mkdir()
        (data / "saves/slot").write_bytes(b"save")
        self.run_make("uninstall")
        self.assertFalse(executable.exists())
        self.assertEqual(list((data / "wads").iterdir()), [data / "wads/private.wad"])
        self.assertEqual((data / "wads/private.wad").read_bytes(), b"game")
        self.assertEqual((data / "saves/slot").read_bytes(), b"save")

    def test_version_follows_checkout_and_tracked_edits(self):
        def git(*args):
            return subprocess.check_output(
                ["git", "-c", "user.name=Fixture", "-c", "user.email=fixture@example.invalid",
                 *args], cwd=self.repo, env=self.env, text=True).strip()

        def version():
            self.run_make("rex_gfx_bench")
            return subprocess.check_output([self.repo / "rex_gfx_bench", "--version"],
                                           env=self.env, text=True).split()[1]

        base = (self.repo / "VERSION").read_text().strip()
        self.assertEqual(version(), base)  # Source archive
        self.run_make("idrex")
        git("init", "-q")
        git("add", "VERSION")
        git("commit", "--no-gpg-sign", "-qm", "test: record fixture version")
        expected = base + "+g" + git("rev-parse", "--short=12", "HEAD")
        self.assertEqual(version(), expected)
        self.assertNotIn("[cc]", self.run_make("rex_gfx_bench"))
        # Updating just the benchmark must not mark the game current.
        self.run_make("idrex")
        game = subprocess.check_output([self.repo / "idrex", "--version"], env=self.env, text=True)
        self.assertEqual(game.split()[1], expected)
        (self.repo / "VERSION").write_text("1.2.3\n")
        self.assertEqual(version(), expected.replace(base, "1.2.3") + ".dirty")
        git("add", "VERSION")
        self.assertTrue(version().endswith(".dirty"))
        git("commit", "--no-gpg-sign", "-qm", "test: change fixture version")
        self.assertEqual(version(), "1.2.3+g" + git("rev-parse", "--short=12", "HEAD"))

    def test_install_and_uninstall_respect_local_wad_ownership(self):
        data = self.home / ".local/share/idrex/wads"
        data.mkdir(parents=True)
        # A pre-existing copy that happens to match the bundle is still local.
        original = data / "doom1.wad"
        shutil.copy(self.wads / original.name, original)
        custom = data / "freedoom1.wad"
        custom.write_bytes(b"my own version")
        linked = data / "freedm.wad"
        target = self.home / "other.wad"
        target.write_bytes(b"linked game")
        linked.symlink_to(target)
        self.run_make("install")
        self.assertEqual(custom.read_bytes(), b"my own version")
        self.assertTrue(linked.is_symlink())
        self.assertEqual(target.read_bytes(), b"linked game")
        changed = data / "freedoom2.wad"
        changed.write_bytes(b"newer local copy")
        # A new release should replace only the previous managed version.
        bundle = self.wads / "hacx.wad"
        manifest = self.repo / "scripts/wads.sha256"
        old_hash = hashlib.sha256(bundle.read_bytes()).hexdigest()
        bundle.write_bytes(b"new release")
        new_hash = hashlib.sha256(bundle.read_bytes()).hexdigest()
        manifest.write_text(manifest.read_text().replace(old_hash, new_hash))
        self.run_make("install")
        self.assertEqual((data / bundle.name).read_bytes(), b"new release")
        self.assertEqual(changed.read_bytes(), b"newer local copy")
        self.run_make("uninstall")
        self.assertEqual(original.read_bytes(), (self.wads / original.name).read_bytes())
        self.assertEqual(custom.read_bytes(), b"my own version")
        self.assertTrue(linked.is_symlink())
        self.assertEqual(changed.read_bytes(), b"newer local copy")
        self.assertFalse((data / "hacx.wad").exists())
        self.run_make("uninstall")
        self.assertTrue(changed.exists())

    def check_rex_config(self, init, expected):
        # Use the real config parser when available. CI also runs the config
        # against plain Lua with the same module path and registration API.
        if shutil.which("rex"):
            env = {k: v for k, v in self.env.items() if not k.startswith("REX_")}
            env.update(REX_CONFIG=str(init), XDG_CONFIG_HOME=str(init.parent.parent))
            result = subprocess.run(["rex", "config", "check", str(init)], env=env,
                                    cwd=self.home, capture_output=True, text=True, timeout=15)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            self.assertIn(f"actions: {expected}\n", result.stdout)
        if shutil.which("lua"):
            script = """
                package.path = os.getenv('CONFIG') .. '/?.lua'
                local actions = 0
                rex = { action = function() actions = actions + 1 end }
                dofile(os.getenv('CONFIG') .. '/init.lua')
                assert(actions == tonumber(os.getenv('EXPECTED')))
            """
            subprocess.run(["lua", "-e", script], check=True, cwd=self.home, timeout=10,
                           env=dict(self.env, CONFIG=str(init.parent), EXPECTED=str(expected)))

    def test_optional_launcher_survives_updates_and_uninstall(self):
        config = self.home / ".config/rex"
        config.mkdir(parents=True)
        init = config / "init.lua"
        snippet = (self.repo / "rex/enable.lua").read_text()
        init.write_text("-- existing config" + snippet)
        self.check_rex_config(init, 0)
        self.run_make("install")
        self.check_rex_config(init, 4)
        source = self.repo / "rex/idrex.lua"
        source.write_text(source.read_text() + "\n-- new release\n")
        self.run_make("install")
        self.assertEqual((config / "idrex.lua").read_bytes(), source.read_bytes())
        self.run_make("uninstall")
        self.assertEqual(init.read_text(), "-- existing config" + snippet)
        self.assertFalse((config / "idrex.lua").exists())
        self.assertFalse((config / ".idrex.sha256").exists())
        self.check_rex_config(init, 0)
        if shutil.which("lua"):
            (config / "idrex.lua").write_text('error("broken launcher")')
            result = subprocess.run(["lua", "init.lua"], cwd=config,
                                    env=dict(self.env, LUA_PATH="./?.lua"),
                                    capture_output=True, text=True, timeout=10)
            self.assertNotEqual(result.returncode, 0)
            self.assertIn("broken launcher", result.stderr)

    def test_uninstall_keeps_legacy_rex_config_loadable(self):
        self.run_make("install")
        config = self.home / ".config/rex"
        init = config / "init.lua"
        dotfile = self.home / "my config.lua"
        original = ('require("idrex")\n'
                    'rex.action{name="other", title="Other", run=function() end}\n')
        dotfile.write_text(original)
        init.symlink_to(dotfile)
        self.check_rex_config(init, 5)
        for _ in range(2):
            self.run_make("uninstall")
            self.assertTrue(init.is_symlink())
            self.assertEqual(dotfile.read_text(), original)
            self.check_rex_config(init, 1)
            self.assertTrue((config / "idrex.lua").is_file())
        self.run_make("install")
        self.check_rex_config(init, 5)
        dotfile.write_text(original.split("\n", 1)[1])
        self.run_make("uninstall")
        self.assertFalse((config / "idrex.lua").exists())
        self.check_rex_config(init, 1)

    def test_install_and_uninstall_preserve_local_launchers(self):
        launcher = self.home / ".config/rex/idrex.lua"
        self.run_make("install")
        launcher.write_text("-- private changes\n")
        for target in ("install", "uninstall"):
            self.run_make(target)
            self.assertEqual(launcher.read_text(), "-- private changes\n")
        own = self.home / "custom.lua"
        launcher.rename(own)
        launcher.symlink_to(own)
        for target in ("install", "uninstall"):
            self.run_make(target)
            self.assertTrue(launcher.is_symlink())
            self.assertEqual(own.read_text(), "-- private changes\n")

    def test_bad_cached_and_downloaded_data_never_installed(self):
        wad = self.wads / "freedm.wad"
        original = wad.read_bytes()
        wad.write_bytes(b"different")
        self.assertIn("freedm.wad", self.run_make("bundled-wads", success=False))
        self.assertEqual(wad.read_bytes(), b"different")
        wad.unlink()
        for payload in (b"truncated", original):
            with zipfile.ZipFile(self.home / "fake.zip", "w") as archive:
                archive.writestr("freedm/FREEDM.WAD", payload)
            self.run_make("bundled-wads", success=(payload == original))
            self.assertEqual(wad.exists(), payload == original)
        self.assertEqual(wad.read_bytes(), original)

    def test_existing_engine_is_never_replaced(self):
        engine = self.repo / "third_party/doomgeneric"
        engine.mkdir(parents=True)
        marker = engine / "local"
        marker.write_bytes(b"keep")
        self.assertIn("doomgeneric", self.run_make("engine", success=False))
        self.assertEqual(marker.read_bytes(), b"keep")


if __name__ == "__main__":
    unittest.main(verbosity=2)
