"""Platform-specific build stages, runtime packaging and vk_pipeline_check discovery.

    python -I tests/test_make_game_platform.py

No game data: stage selection uses mocks, and the packaging and discovery tests create synthetic files.
"""
import hashlib
import io
import json
import os
import sys
import tempfile
import unittest
from pathlib import Path
from unittest import mock

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
if ROOT not in sys.path:
    sys.path.insert(0, ROOT)
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))

import make_game  # noqa: E402
from test_fssm_unpack import make_dxbc, make_fssm, make_xbch, make_xdat_list  # noqa: E402
from tools.shader_lookup import write_lookup  # noqa: E402

STAGE_FUNCS = ("shaders", "assets", "runtime", "pipelines")


def make_xbox_dxbc(*payloads):
    entries = [(0x0D, make_xbch(fssm, flags_crc=3)) for fssm in payloads]
    return make_dxbc([(b"DXIL", make_xdat_list(entries, pre_padding=b"\x66\x00\x01\x00"))])


class DefaultStagesTest(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.game = os.path.join(self.tmp.name, "game")
        os.makedirs(self.game)

    def tearDown(self):
        self.tmp.cleanup()

    def run_main(self, os_name, *args):
        argv = ["make_game.py", "--game", self.game, "--out", os.path.join(self.tmp.name, "out"), *args]
        mocks = {n: mock.MagicMock() for n in STAGE_FUNCS}
        with mock.patch.object(sys, "argv", argv), \
                mock.patch.object(make_game.os, "name", os_name), \
                mock.patch.object(make_game, "below_normal"), \
                mock.patch.object(make_game, "check", return_value={"expected_exe": "game.exe"}), \
                mock.patch.object(make_game, "preflight") as preflight, \
                mock.patch.object(make_game, "log"), \
                mock.patch.multiple(make_game, **mocks):
            self.assertEqual(make_game.main(), 0)
        return preflight.call_args.args[0], {n: m.called for n, m in mocks.items()}

    def test_default_stages_leave_runtime_out_off_windows(self):
        stages, ran = self.run_main("posix")
        self.assertEqual(stages, ["check", "shaders", "assets", "pipelines"])
        self.assertEqual(ran, {"shaders": True, "assets": True, "runtime": False, "pipelines": True})

    def test_default_stages_keep_runtime_on_windows(self):
        stages, ran = self.run_main("nt")
        self.assertEqual(stages, make_game.STAGES)
        self.assertTrue(ran["runtime"])

    def test_explicit_full_stage_list_reaches_preflight_off_windows(self):
        stages, _ = self.run_main("posix", "--stages", ",".join(make_game.STAGES), "--wave64-emulate", "off")
        self.assertEqual(stages, make_game.STAGES)

    def test_explicit_stages_are_kept_as_given(self):
        stages, _ = self.run_main("posix", "--stages", "shaders,runtime")
        self.assertEqual(stages, ["shaders", "runtime"])

    def test_default_stages_keep_runtime_off_windows_with_a_runtime_build(self):
        stages, ran = self.run_main("posix", "--runtime-build", self.tmp.name)
        self.assertEqual(stages, make_game.STAGES)
        self.assertTrue(ran["runtime"])


class PreflightTest(unittest.TestCase):
    def test_runtime_asked_for_off_windows_fails_before_any_work(self):
        err = io.StringIO()
        with tempfile.TemporaryDirectory() as work, \
                mock.patch.object(make_game.os, "name", "posix"), \
                mock.patch("sys.stderr", err), \
                mock.patch.object(make_game.shutil, "disk_usage") as usage:
            with self.assertRaises(SystemExit) as ctx:
                make_game.preflight(["shaders", "runtime"], os.path.join(work, "w"))
        self.assertEqual(ctx.exception.code, 1)
        self.assertIn("runtime stage builds on Windows only", err.getvalue())
        usage.assert_not_called()
        self.assertFalse(os.path.exists(os.path.join(work, "w")))


class RuntimeBuildPreflightTest(unittest.TestCase):
    def preflight(self, build, files):
        for name in files:
            open(os.path.join(build, name), "wb").close()
        err = io.StringIO()
        with mock.patch.object(make_game.os, "name", "posix"), \
                mock.patch("sys.stderr", err), \
                mock.patch.object(make_game, "visual_cpp_tools_ok", return_value=False) as vs:
            make_game.preflight(["runtime"], os.path.join(build, "w"), runtime_build=build)
        vs.assert_not_called()
        return err.getvalue()

    def test_runtime_off_windows_passes_with_a_complete_build(self):
        with tempfile.TemporaryDirectory() as build:
            self.preflight(build, make_game.RUNTIME_FILES)

    def test_runtime_build_without_the_tls_host_fails_before_any_work(self):
        with tempfile.TemporaryDirectory() as build:
            with self.assertRaises(SystemExit):
                self.preflight(build, ["gta6rt.exe"])
            self.assertFalse(os.path.exists(os.path.join(build, "w")))


class RuntimePackagingTest(unittest.TestCase):
    def setUp(self):
        self.root = self.enterContext(tempfile.TemporaryDirectory())
        self.build = os.path.join(self.root, "runtime", "build")
        self.game = os.path.join(self.root, "game")
        self.out = os.path.join(self.root, "out")
        os.makedirs(self.build)
        os.makedirs(self.game)
        self.write_artifact("gta6rt.exe", b"runtime")

    def write_artifact(self, name, contents):
        with open(os.path.join(self.build, name), "wb") as f:
            f.write(contents)

    def package(self, work=None):
        run = make_game.run
        with mock.patch.object(make_game.os, "name", "nt"), \
                mock.patch.object(make_game, "ROOT", self.root), \
                mock.patch.object(make_game, "run", side_effect=lambda args: run(args) if args[0] != "powershell" else None), \
                mock.patch.object(make_game, "log"):
            make_game.runtime(self.game, self.out, {"expected_exe": "game.exe"}, work=work)

    def test_runtime_copies_executable_and_tls_host_together(self):
        self.write_artifact("gta6rt_tls_host.dll", b"TLS host")

        self.package()

        with open(os.path.join(self.out, "gta6rt.exe"), "rb") as f:
            self.assertEqual(f.read(), b"runtime")
        with open(os.path.join(self.out, "gta6rt_tls_host.dll"), "rb") as f:
            self.assertEqual(f.read(), b"TLS host")
        with open(os.path.join(self.out, "game_path.txt"), encoding="utf-8") as f:
            self.assertEqual(f.read(), self.game)

    def shader_work(self, original, fssm=None, expected=None):
        work = Path(self.root) / "shader work \N{CYRILLIC CAPITAL LETTER YA}"
        dxbc = work / "shaders" / "dxbc"
        spirv = work / "shaders" / "spirv"
        (dxbc / "fssm").mkdir(parents=True)
        spirv.mkdir()
        (dxbc / "vs_demo.dxbc").write_bytes(original)
        if fssm is not None:
            (dxbc / "fssm" / "vs_demo.fssm").write_bytes(fssm)
        (dxbc / "index.json").write_text(json.dumps([
            {"file": "vs_demo.dxbc", "stage": "vs"},
            {"file": "ps_untranslated.dxbc", "stage": "ps"},
        ]), encoding="utf-8")
        (spirv / "vs_demo.spv").write_bytes(b"synthetic module")
        metadata = {"stage": "vs"}
        if expected is not None:
            metadata["fssm_sha256"] = hashlib.sha256(expected).hexdigest()
        (spirv / "index.json").write_text(json.dumps({"vs_demo": metadata}), encoding="utf-8")
        return work, dxbc, spirv

    def test_runtime_packages_shader_lookup_from_existing_work(self):
        self.write_artifact("gta6rt_tls_host.dll", b"TLS host")
        fssm = make_fssm()
        original = make_xbox_dxbc(fssm, make_fssm(pad_to=0x240))
        work, _, spirv = self.shader_work(original, fssm, expected=fssm)

        self.package(str(work))

        path = (Path(self.out) / "shader_path.txt").read_text(encoding="utf-8").removesuffix("\n")
        self.assertEqual(path, os.path.relpath(spirv, self.out))
        lookup = (spirv / "lookup.tsv").read_text(encoding="utf-8").splitlines()
        self.assertCountEqual(lookup, [
            f"vs\t{hashlib.sha256(data).hexdigest()}\t{len(data)}\tvs_demo.spv" for data in (original, fssm)
        ])
        self.assertFalse((Path(self.out) / "shaders").exists())

    def test_lookup_rejects_a_replaced_dxbc_with_a_legacy_sidecar(self):
        fssm = make_fssm()
        _, dxbc, spirv = self.shader_work(make_xbox_dxbc(fssm), fssm)
        self.assertEqual(write_lookup(dxbc, spirv), 2)
        lookup = spirv / "lookup.tsv"
        published = lookup.read_bytes()
        (dxbc / "vs_demo.dxbc").write_bytes(make_xbox_dxbc(make_fssm(pad_to=0x240)))

        with self.assertRaisesRegex(ValueError, "does not contain the FSSM selected for translation"):
            write_lookup(dxbc, spirv)
        self.assertEqual(lookup.read_bytes(), published)

    def test_lookup_checks_embedded_payload_against_hash_without_a_sidecar(self):
        fssm = make_fssm()
        original = make_xbox_dxbc(fssm)
        _, dxbc, spirv = self.shader_work(original, expected=fssm)

        self.assertEqual(write_lookup(dxbc, spirv), 1)
        self.assertEqual((spirv / "lookup.tsv").read_text(encoding="utf-8"),
                         f"vs\t{hashlib.sha256(original).hexdigest()}\t{len(original)}\tvs_demo.spv\n")
        (dxbc / "vs_demo.dxbc").write_bytes(make_xbox_dxbc(make_fssm(pad_to=0x240)))
        with self.assertRaisesRegex(ValueError, "does not contain the FSSM selected for translation"):
            write_lookup(dxbc, spirv)

    def test_lookup_accepts_standalone_dxbc_without_an_extraction(self):
        original = make_dxbc([(b"SHEX", b"\x50\x00\x01\x00\x02\x00\x00\x00")])
        _, dxbc, spirv = self.shader_work(original)

        self.assertEqual(write_lookup(dxbc, spirv), 1)
        (dxbc / "fssm_index.json").write_text("[{\"name\": \"vs_demo\"}]", encoding="utf-8")
        with self.assertRaisesRegex(ValueError, "cannot be verified without its sidecar or hash"):
            write_lookup(dxbc, spirv)

    def test_runtime_can_be_packaged_before_shader_translation(self):
        self.write_artifact("gta6rt_tls_host.dll", b"TLS host")
        self.package(os.path.join(self.root, "unfinished-work"))
        self.assertFalse((Path(self.out) / "shader_path.txt").exists())

    def test_runtime_rejects_missing_tls_host_before_copying(self):
        err = io.StringIO()
        with mock.patch("sys.stderr", err), self.assertRaises(SystemExit) as ctx:
            self.package()

        self.assertEqual(ctx.exception.code, 1)
        self.assertIn("gta6rt_tls_host.dll", err.getvalue())
        self.assertFalse(os.path.exists(self.out))


class RuntimeBuildPackagingTest(unittest.TestCase):
    def test_off_windows_copies_the_build_and_writes_a_wine_launcher(self):
        with tempfile.TemporaryDirectory() as root:
            build, game, out = (os.path.join(root, n) for n in ("build", "game", "out"))
            os.makedirs(build)
            os.makedirs(game)
            for name in make_game.RUNTIME_FILES:
                with open(os.path.join(build, name), "wb") as f:
                    f.write(name.encode())
            with mock.patch.object(make_game.os, "name", "posix"), \
                    mock.patch.object(make_game, "run") as run, \
                    mock.patch.object(make_game, "log"):
                make_game.runtime(game, out, {"expected_exe": "game.exe"}, build)
            run.assert_not_called()
            for name in make_game.RUNTIME_FILES:
                with open(os.path.join(out, name), "rb") as f:
                    self.assertEqual(f.read(), name.encode())
            launcher = os.path.join(out, "gta6rt.sh")
            with open(launcher, encoding="utf-8") as f:
                text = f.read()
            self.assertTrue(text.startswith("#!/bin/sh\n"))
            self.assertIn('"${WINE:-wine}" "$here/gta6rt.exe" "$@"', text)
            if os.name != "nt":
                self.assertTrue(os.access(launcher, os.X_OK))


class PipelineCheckExeTest(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.build = os.path.join(self.tmp.name, "runtime", "build")
        os.makedirs(os.path.join(self.build, "linux"))
        self.root = mock.patch.object(make_game, "ROOT", self.tmp.name)
        self.root.start()

    def tearDown(self):
        self.root.stop()
        self.tmp.cleanup()

    def touch(self, *parts):
        p = os.path.join(self.build, *parts)
        open(p, "w").close()
        return p

    def exe(self, os_name):
        with mock.patch.object(make_game.os, "name", os_name):
            return make_game.pipeline_check_exe()

    def test_linux_prefers_the_readme_build_folder(self):
        self.assertIsNone(self.exe("posix"))
        plain = self.touch("vk_pipeline_check")
        self.assertEqual(self.exe("posix"), plain)
        readme = self.touch("linux", "vk_pipeline_check")
        self.assertEqual(self.exe("posix"), readme)

    def test_windows_finds_only_the_exe(self):
        self.touch("linux", "vk_pipeline_check")
        self.assertIsNone(self.exe("nt"))
        exe = self.touch("vk_pipeline_check.exe")
        self.assertEqual(self.exe("nt"), exe)

    def test_pipelines_off_windows_runs_the_linux_build(self):
        exe = self.touch("linux", "vk_pipeline_check")
        work = os.path.join(self.tmp.name, "work")
        os.makedirs(os.path.join(work, "shaders", "spirv"))
        open(os.path.join(work, "shaders", "spirv", "index.json"), "w").close()
        out = os.path.join(self.tmp.name, "out")
        with mock.patch.object(make_game.os, "name", "posix"), \
                mock.patch.object(make_game, "log"), \
                mock.patch.object(make_game, "run") as run:
            make_game.pipelines(work, out)
        self.assertEqual(run.call_args.args[0][0], exe)

    def test_pipelines_off_windows_without_the_build_says_how_to_build_it(self):
        err = io.StringIO()
        with mock.patch.object(make_game.os, "name", "posix"), mock.patch("sys.stderr", err):
            with self.assertRaises(SystemExit):
                make_game.pipelines(os.path.join(self.tmp.name, "work"), os.path.join(self.tmp.name, "out"))
        self.assertIn("cmake -S runtime -B runtime/build/linux", err.getvalue())


if __name__ == "__main__":
    unittest.main()
