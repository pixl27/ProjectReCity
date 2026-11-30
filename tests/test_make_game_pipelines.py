"""make_game.py: checker selection and --jobs in the pipelines stage.

Standard library only; no GPU, no Vulkan SDK, no game data: the checker is mocked.
"""
import os
import sys
import tempfile
import unittest
from unittest import mock

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, ROOT)
import make_game  # noqa: E402


class PipelinesTest(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.root = tmp.name
        self.game = os.path.join(self.root, "game")
        self.work = os.path.join(self.root, "work")
        self.out = os.path.join(self.root, "out")
        spirv = os.path.join(self.work, "shaders", "spirv")
        os.makedirs(self.game)
        os.makedirs(spirv)
        with open(os.path.join(spirv, "index.json"), "w", encoding="utf-8") as f:
            f.write("{}")

    def checker_args(self, call):
        with mock.patch.object(make_game, "pipeline_check_exe", return_value="vk_pipeline_check.exe"), \
                mock.patch.object(make_game, "run") as run, \
                mock.patch.object(make_game, "log", lambda *a: None):
            call()
        self.assertEqual(run.call_count, 1)
        return [str(a) for a in run.call_args.args[0]]

    def jobs_of(self, args):
        self.assertEqual(args.count("--jobs"), 1, args)
        return args[args.index("--jobs") + 1]

    def main_with(self, *extra, preflight=False):
        argv = ["make_game.py", "--game", self.game, "--work", self.work, "--out", self.out,
                "--stages", "pipelines", *extra]
        check_preflight = make_game.preflight if preflight else mock.Mock()
        with mock.patch.object(sys, "argv", argv), mock.patch.object(make_game, "below_normal"), \
                mock.patch.object(make_game, "check", return_value={"expected_exe": "g.exe"}), \
                mock.patch.object(make_game, "preflight", check_preflight):
            self.assertEqual(make_game.main(), 0)

    def test_the_stage_passes_its_jobs(self):
        args = self.checker_args(lambda: make_game.pipelines(self.work, self.out, 7))
        self.assertEqual(self.jobs_of(args), "7")
        self.assertEqual(args[1:3], [os.path.join(self.work, "shaders", "spirv"),
                                     os.path.join(self.out, "pipeline_cache.bin")])

    def test_jobs_on_the_command_line_reach_the_checker(self):
        self.assertEqual(self.jobs_of(self.checker_args(lambda: self.main_with("--jobs", "5"))), "5")

    def test_the_default_matches_the_checker_default(self):
        # vk_pipeline_check's own default is half the hardware threads, as is make_game.py's --jobs.
        want = str(max(1, (os.cpu_count() or 2) // 2))
        self.assertEqual(self.jobs_of(self.checker_args(lambda: self.main_with())), want)

    def checker_file(self, *parts):
        path = os.path.join(self.root, *parts)
        os.makedirs(os.path.dirname(path), exist_ok=True)
        with open(path, "wb"):
            pass
        return path

    def selected_checker(self, platform, runtime_build):
        with mock.patch.object(make_game, "ROOT", self.root), \
                mock.patch.object(make_game.os, "name", platform), \
                mock.patch.object(make_game.shutil, "disk_usage") as disk_usage, \
                mock.patch.object(make_game, "run") as run, \
                mock.patch.object(make_game, "log"):
            disk_usage.return_value.free = 2**40
            self.main_with("--runtime-build", runtime_build, preflight=True)
        self.assertEqual(run.call_count, 1)
        return run.call_args.args[0][0]

    def test_windows_uses_the_explicit_runtime_checker(self):
        checker = self.checker_file("external build", "vk_pipeline_check.exe")
        self.assertEqual(self.selected_checker("nt", os.path.dirname(checker)), checker)

    def test_windows_prefers_the_explicit_runtime_checker_to_the_repo_build(self):
        checker = self.checker_file("external build", "vk_pipeline_check.exe")
        self.checker_file("runtime", "build", "vk_pipeline_check.exe")
        self.assertEqual(self.selected_checker("nt", os.path.dirname(checker)), checker)

    def test_windows_falls_back_when_the_supplied_build_only_has_the_loader(self):
        loader = self.checker_file("external build", "gta6rt.exe")
        checker = self.checker_file("runtime", "build", "vk_pipeline_check.exe")
        self.assertEqual(self.selected_checker("nt", os.path.dirname(loader)), checker)

    def test_linux_uses_the_native_checker_with_a_windows_runtime_build(self):
        windows = self.checker_file("external build", "vk_pipeline_check.exe")
        native = self.checker_file("runtime", "build", "linux", "vk_pipeline_check")
        self.assertEqual(self.selected_checker("posix", os.path.dirname(windows)), native)


if __name__ == "__main__":
    unittest.main()
