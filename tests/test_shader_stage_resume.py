"""Shader stage of make_game.py: resuming a stopped build, Windows-safe carve names, an empty unpack (#126).

Standard library only; no game data: the tools are mocked or fed hand-made inputs.
"""
import ast
import json
import os
import shutil
import subprocess
import sys
import tempfile
import unittest
from unittest import mock

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, ROOT)
sys.path.insert(0, os.path.join(ROOT, "tools"))
import make_game  # noqa: E402
import shader_carve  # noqa: E402

UNPACK = os.path.join(ROOT, "tools", "fssm_unpack.py")


class CarveFileNameTest(unittest.TestCase):
    def names(self, *shader_names):
        seen, used = {}, set()
        return [shader_carve.file_name(n, seen, used) for n in shader_names]

    def test_repeated_name_gets_a_suffix(self):
        self.assertEqual(self.names("ps_a", "ps_a", "ps_a"), ["ps_a.dxbc", "ps_a~1.dxbc", "ps_a~2.dxbc"])

    def test_names_differing_only_in_case_do_not_share_a_file(self):
        out = self.names("PS_Water", "ps_water")
        self.assertEqual(len({n.lower() for n in out}), 2, out)

    def test_names_that_sanitize_to_the_same_file_do_not_share_it(self):
        out = self.names("a:b", "a_b", "a?b")
        self.assertEqual(len({n.lower() for n in out}), 3, out)

    def test_suffix_never_lands_on_a_real_name(self):
        out = self.names("x~1", "x", "x")
        self.assertEqual(len({n.lower() for n in out}), 3, out)

    def test_windows_device_names_are_prefixed(self):
        for dev in ("CON", "nul", "Aux", "PRN", "COM1", "lpt9", "con.vs"):
            name = self.names(dev)[0]
            self.assertNotIn(name.split(".")[0].upper(), shader_carve.RESERVED, name)
        self.assertEqual(self.names("CONSOLE")[0], "CONSOLE.dxbc")


class EmptyUnpackTest(unittest.TestCase):
    def test_nothing_unpacked_fails_clearly_and_writes_no_index(self):
        with tempfile.TemporaryDirectory() as d:
            with open(os.path.join(d, "junk.dxbc"), "wb") as f:
                f.write(b"DXBC" + bytes(60))     # no parts: nothing to unpack
            r = subprocess.run([sys.executable, "-I", UNPACK, d], capture_output=True, text=True)
            self.assertEqual(r.returncode, 1, r.stdout + r.stderr)
            self.assertIn("ERROR", r.stderr)
            self.assertNotIn("Traceback", r.stderr)
            self.assertFalse(os.path.exists(os.path.join(d, "fssm_index.json")))

    def test_empty_folder_fails_clearly(self):
        with tempfile.TemporaryDirectory() as d:
            r = subprocess.run([sys.executable, "-I", UNPACK, d], capture_output=True, text=True)
            self.assertEqual(r.returncode, 1, r.stdout + r.stderr)
            self.assertNotIn("Traceback", r.stderr)


class ShaderStageResumeTest(unittest.TestCase):
    """Which steps shaders() runs for a given work folder. The tools are mocked; each mock writes what the real
    tool writes last, so the next run sees the same files a real one would."""

    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.work = self.tmp.name
        self.dxbc = os.path.join(self.work, "shaders", "dxbc")
        self.spirv = os.path.join(self.work, "shaders", "spirv")
        self.ran = []
        self.lookup_runs = 0

    def tearDown(self):
        self.tmp.cleanup()

    def touch(self, *parts):
        p = os.path.join(*parts)
        os.makedirs(os.path.dirname(p), exist_ok=True)
        open(p, "w").close()

    def fake_py(self, tool, *args):
        if tool == "shader_lookup.py":
            self.lookup_runs += 1
            self.touch(self.spirv, "lookup.tsv")
            return
        self.ran.append(tool)
        if tool == "shader_carve.py":
            self.touch(self.dxbc, "index.json")
        elif tool == "fssm_unpack.py":
            self.touch(self.dxbc, "fssm_index.json")
        elif tool == "shader_disasm.py":
            os.makedirs(os.path.join(self.dxbc, "disasm"), exist_ok=True)

    def fake_translate(self, disasm, spirv, jobs, emulate=False):
        self.ran.append("translate (emulated)" if emulate else "translate")
        self.touch(spirv, "index.json")

    def run_stage(self, emulate=None, jobs=2):
        self.ran = []
        kw = {} if emulate is None else {"emulate": emulate}
        with mock.patch.object(make_game, "py", self.fake_py), \
                mock.patch.object(make_game, "need", lambda *a: None), \
                mock.patch.object(make_game, "translate", self.fake_translate), \
                mock.patch.object(make_game, "log", lambda *a: None):
            make_game.shaders(os.path.join(self.work, "game"), self.work, jobs, **kw)
        return self.ran

    def test_fresh_folder_runs_every_step_then_nothing(self):
        self.assertEqual(self.run_stage(), ["shader_carve.py", "fssm_unpack.py", "shader_disasm.py", "translate"])
        self.assertEqual(self.run_stage(), [])
        self.assertEqual(self.lookup_runs, 1)

    def test_lookup_can_be_added_to_a_completed_translation(self):
        self.run_stage()
        os.remove(os.path.join(self.spirv, "lookup.tsv"))
        self.assertEqual(self.run_stage(), [])
        self.assertEqual(self.lookup_runs, 2)

    def test_lookup_producer_change_refreshes_only_the_lookup(self):
        tools = self.copy_tools()
        self.run_stage()
        lookup = os.path.join(self.spirv, "lookup.tsv")
        newer = os.stat(lookup).st_mtime_ns + 1_000_000_000
        os.utime(os.path.join(tools, "shader_lookup.py"), ns=(newer, newer))
        self.assertEqual(self.run_stage(), [])
        self.assertEqual(self.lookup_runs, 2)

    def test_unpack_stopped_after_creating_fssm_folder_runs_again(self):
        self.touch(self.dxbc, "index.json")
        os.makedirs(os.path.join(self.dxbc, "fssm"))       # what a stopped fssm_unpack.py leaves
        self.assertEqual(self.run_stage(), ["fssm_unpack.py", "shader_disasm.py", "translate"])

    def test_disasm_stopped_after_many_files_runs_again(self):
        self.touch(self.dxbc, "index.json")
        self.touch(self.dxbc, "fssm_index.json")
        for i in range(1200):                               # past the old 1000-file threshold
            self.touch(self.dxbc, "disasm", f"s{i}.s")
        self.assertEqual(self.run_stage(), ["shader_disasm.py", "translate"])

    def test_translation_stopped_after_many_files_runs_again(self):
        self.run_stage()
        os.remove(os.path.join(self.spirv, "index.json"))   # stopped before --merge
        for i in range(1200):
            self.touch(self.spirv, f"s{i}.spv")
        self.assertEqual(self.run_stage(), ["translate"])

    def test_failed_disasm_leaves_no_marker(self):
        self.touch(self.dxbc, "index.json")
        self.touch(self.dxbc, "fssm_index.json")

        def failing_py(tool, *args):
            raise SystemExit(1)
        with mock.patch.object(make_game, "py", failing_py), \
                mock.patch.object(make_game, "need", lambda *a: None), \
                mock.patch.object(make_game, "log", lambda *a: None):
            with self.assertRaises(SystemExit):
                make_game.shaders(os.path.join(self.work, "game"), self.work, 2)
        self.assertFalse(os.path.exists(os.path.join(self.dxbc, "disasm.done")))

    def test_rerunning_a_step_reruns_the_steps_after_it(self):
        self.run_stage()
        os.remove(os.path.join(self.dxbc, "fssm_index.json"))
        self.assertEqual(self.run_stage(), ["fssm_unpack.py", "shader_disasm.py", "translate"])
        self.assertEqual(self.lookup_runs, 2)

    def test_legacy_folder_keeps_its_disassembly_and_refreshes_translation_once(self):
        self.touch(self.dxbc, "index.json")
        self.touch(self.dxbc, "fssm_index.json")
        self.touch(self.dxbc, "disasm", "s0.s")
        self.touch(self.spirv, "index.json")                # translated by a build from before disasm.done
        self.assertEqual(self.run_stage(), ["translate"])
        self.assertTrue(os.path.isfile(os.path.join(self.dxbc, "disasm.done")))
        self.assertEqual(self.run_stage(), [])

    def test_disasm_moved_from_the_old_place_is_kept_and_translated_again(self):
        self.touch(self.dxbc, "index.json")
        self.touch(self.dxbc, "fssm_index.json")
        self.touch(self.work, "shaders", "disasm", "s0.s")  # disasm next to the carve folder, the old layout
        self.touch(self.spirv, "index.json")
        self.assertEqual(self.run_stage(), ["translate"])
        self.assertTrue(os.path.isfile(os.path.join(self.dxbc, "disasm", "s0.s")))

    # SHADER-11: the translation depends on --wave64-emulate, so a change of mode translates again.
    def mode(self):
        with open(os.path.join(self.spirv, "wave64_emulate.txt"), encoding="utf-8") as f:
            return f.read().strip()

    def test_the_mode_is_recorded_beside_the_translation(self):
        self.run_stage(emulate=True)
        self.assertEqual(self.mode(), "on")
        self.run_stage(emulate=False)
        self.assertEqual(self.mode(), "off")

    def test_turning_emulation_on_translates_again_once(self):
        self.run_stage(emulate=False)
        self.assertEqual(self.run_stage(emulate=True), ["translate (emulated)"])
        self.assertEqual(self.run_stage(emulate=True), [])

    def test_turning_emulation_off_translates_again_once(self):
        self.run_stage(emulate=True)
        self.assertEqual(self.run_stage(emulate=False), ["translate"])
        self.assertEqual(self.run_stage(emulate=False), [])

    def test_a_folder_from_before_the_mode_file_counts_as_not_emulated(self):
        self.run_stage(emulate=False)
        os.remove(os.path.join(self.spirv, "wave64_emulate.txt"))
        self.assertEqual(self.run_stage(emulate=False), [])  # nothing translated, so still no mode file
        self.assertEqual(self.run_stage(emulate=True), ["translate (emulated)"])

    # A kill between the merge (index.json appears) and the end of shaders() must not leave a finished folder
    # whose mode is unknown or wrong.
    def kill_after_merge(self, emulate):
        def translate_then_die(disasm, spirv, jobs, emulate=False):
            self.touch(spirv, "index.json")                 # rdna2spirv.py --merge finished ...
            raise KeyboardInterrupt                         # ... and the PC died right after
        with mock.patch.object(make_game, "py", self.fake_py), \
                mock.patch.object(make_game, "need", lambda *a: None), \
                mock.patch.object(make_game, "translate", translate_then_die), \
                mock.patch.object(make_game, "log", lambda *a: None):
            with self.assertRaises(KeyboardInterrupt):
                make_game.shaders(os.path.join(self.work, "game"), self.work, 2, emulate=emulate)

    def test_a_kill_right_after_the_merge_keeps_the_finished_emulated_translation(self):
        self.kill_after_merge(emulate=True)
        self.assertEqual(self.run_stage(emulate=True), [])      # hours of translation are not redone
        self.assertEqual(self.mode(), "on")

    def test_a_kill_right_after_an_emulated_merge_is_not_mistaken_for_a_native_translation(self):
        self.kill_after_merge(emulate=True)
        self.assertEqual(self.run_stage(emulate=False), ["translate"])   # off was asked for: native, not "off"

    def test_a_kill_right_after_a_native_merge_counts_as_native(self):
        self.kill_after_merge(emulate=False)
        self.assertEqual(self.run_stage(emulate=False), [])
        self.assertEqual(self.run_stage(emulate=True), ["translate (emulated)"])

    # `auto` can answer differently from one run to the next (a GPU asleep or hidden, vulkaninfo missing): an
    # emulated translation is exact on every GPU, so auto keeps it instead of translating the corpus again.
    def run_auto(self, emulate):
        self.ran = []
        with mock.patch.object(make_game, "py", self.fake_py), \
                mock.patch.object(make_game, "need", lambda *a: None), \
                mock.patch.object(make_game, "translate", self.fake_translate), \
                mock.patch.object(make_game, "log", lambda *a: None):
            make_game.shaders(os.path.join(self.work, "game"), self.work, 2, emulate=emulate, keep_emulated=True)
        return self.ran

    def test_auto_keeps_an_emulated_translation_when_this_run_would_not_emulate(self):
        self.run_stage(emulate=True)
        self.assertEqual(self.run_auto(emulate=False), [])
        self.assertEqual(self.mode(), "on")

    def test_auto_still_translates_again_when_a_native_translation_needs_emulation(self):
        self.run_stage(emulate=False)
        self.assertEqual(self.run_auto(emulate=True), ["translate (emulated)"])

    def test_an_explicit_off_still_translates_an_emulated_folder_again(self):
        self.run_stage(emulate=True)
        self.assertEqual(self.run_stage(emulate=False), ["translate"])

    def test_a_mode_change_does_not_redo_the_steps_before_translation(self):
        self.run_stage(emulate=False)
        self.assertEqual(self.run_stage(emulate=True), ["translate (emulated)"])
        self.assertTrue(os.path.isfile(os.path.join(self.dxbc, "disasm.done")))

    # The translation also depends on the translator's own files: one made from other files, or from unknown ones, is
    # translated again once, and nothing before it is redone.
    def sources_file(self):
        return os.path.join(self.spirv, "translation_sources.sha256")

    def record_sources(self, digest):
        with open(self.sources_file(), "w", encoding="utf-8") as f:
            f.write(digest + "\n")

    def copy_tools(self):
        tools = os.path.join(self.work, "tools")
        os.makedirs(tools)
        for name in make_game.TRANSLATION_SOURCES + ("shader_disasm.py", "shader_lookup.py", "fssm_unpack.py"):
            shutil.copy(os.path.join(make_game.TOOLS, name), tools)
        patch = mock.patch.object(make_game, "TOOLS", tools)
        patch.start()
        self.addCleanup(patch.stop)
        return tools

    def test_an_unreadable_sources_file_translates_again(self):
        self.run_stage()
        with open(self.sources_file(), "wb") as f:
            f.write(b"\xff\xfe\x00")
        self.assertEqual(self.run_stage(), ["translate"])
        self.assertEqual(self.run_stage(), [])

    def test_editing_any_translation_source_translates_again_once(self):
        tools = self.copy_tools()
        self.run_stage()
        for name in make_game.TRANSLATION_SOURCES:
            with open(os.path.join(tools, name), "ab") as f:
                f.write(b"\n")
            self.assertEqual(self.run_stage(), ["translate"], name)
            self.assertEqual(self.run_stage(), [], name)

    def test_editing_another_tool_or_changing_jobs_keeps_the_translation(self):
        tools = self.copy_tools()
        self.run_stage()
        with open(os.path.join(tools, "shader_disasm.py"), "ab") as f:
            f.write(b"\n")
        self.assertEqual(self.run_stage(), [])
        self.assertEqual(self.run_stage(jobs=7), [])

    def test_an_invalid_mode_file_refreshes_the_translation(self):
        self.run_stage(emulate=True)
        with open(os.path.join(self.spirv, "wave64_emulate.txt"), "wb") as f:
            f.write(b"\xff")
        self.assertEqual(self.run_stage(emulate=False), ["translate"])
        self.assertEqual(self.mode(), "off")

    def test_auto_keeps_emulating_when_translating_again_for_new_sources(self):
        self.run_stage(emulate=True)
        self.record_sources("0" * 64)
        self.assertEqual(self.run_auto(emulate=False), ["translate (emulated)"])
        self.assertEqual(self.mode(), "on")
        self.assertEqual(self.run_auto(emulate=False), [])

    def test_auto_keeps_emulating_through_a_failed_rebuild_for_new_sources(self):
        self.run_stage(emulate=True)
        self.record_sources("0" * 64)

        def failing_translate(disasm, spirv, jobs, emulate=False):
            self.assertTrue(emulate)
            raise SystemExit(1)
        with mock.patch.object(make_game, "py", self.fake_py), \
                mock.patch.object(make_game, "need", lambda *a: None), \
                mock.patch.object(make_game, "translate", failing_translate), \
                mock.patch.object(make_game, "log", lambda *a: None):
            with self.assertRaises(SystemExit):
                make_game.shaders(os.path.join(self.work, "game"), self.work, 2, emulate=False, keep_emulated=True)
        self.assertFalse(os.path.exists(os.path.join(self.spirv, "index.json")))
        self.assertEqual(self.run_auto(emulate=False), ["translate (emulated)"])
        self.assertEqual(self.mode(), "on")

    def test_an_explicit_off_translates_natively_for_new_sources(self):
        self.run_stage(emulate=True)
        self.record_sources("0" * 64)
        self.assertEqual(self.run_stage(emulate=False), ["translate"])
        self.assertEqual(self.mode(), "off")

    def test_a_kill_right_after_a_merge_for_new_sources_keeps_the_translation(self):
        self.run_stage()
        self.record_sources("0" * 64)
        self.kill_after_merge(emulate=False)
        self.assertEqual(self.run_stage(), [])                  # hours of translation are not redone


class TranslationSourcesTest(unittest.TestCase):
    def test_the_list_covers_every_local_module_the_translator_imports(self):
        seen, todo = set(), ["rdna2spirv"]
        while todo:
            name = todo.pop()
            if name in seen:
                continue
            seen.add(name)
            with open(os.path.join(make_game.TOOLS, name + ".py"), encoding="utf-8") as f:
                tree = ast.parse(f.read())
            for node in ast.walk(tree):                     # function-level imports too
                if isinstance(node, ast.Import):
                    mods = [a.name for a in node.names]
                elif isinstance(node, ast.ImportFrom) and node.module and not node.level:
                    mods = [node.module]
                else:
                    continue
                todo += [m.split(".")[0] for m in mods
                         if os.path.isfile(os.path.join(make_game.TOOLS, m.split(".")[0] + ".py"))]
        self.assertEqual({n + ".py" for n in seen},
                         {n for n in make_game.TRANSLATION_SOURCES if n.endswith(".py")})


class MergePublishesLastTest(unittest.TestCase):
    """rdna2spirv.py --merge writes the stubs before index.json, which tells make_game.py the translation finished."""

    def merge(self, out):
        tool = os.path.join(make_game.TOOLS, "rdna2spirv.py")
        return subprocess.run([sys.executable, "-I", tool, out, "--out", out, "--merge"], capture_output=True, text=True)

    def test_a_failed_stub_write_leaves_no_index_and_a_retry_publishes_it(self):
        with tempfile.TemporaryDirectory() as out:
            with open(os.path.join(out, "index.part0.json"), "w", encoding="utf-8") as f:
                json.dump({"s0": {"stage": "ps", "inputs": [0]}}, f)
            blocker = os.path.join(out, "stubs")
            open(blocker, "w").close()                      # a plain file where the stubs folder goes
            r = self.merge(out)
            self.assertNotEqual(r.returncode, 0, r.stdout + r.stderr)
            self.assertFalse(os.path.exists(os.path.join(out, "index.json")))
            os.remove(blocker)
            r = self.merge(out)
            self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
            self.assertTrue(os.path.isfile(os.path.join(out, "index.json")))
            self.assertTrue(os.path.isfile(os.path.join(out, "stubs", "vs_0.spv")))


if __name__ == "__main__":
    unittest.main()
