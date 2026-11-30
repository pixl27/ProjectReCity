r"""Build the PC port from your own copy of the game.

    Build.bat                                                   # double-click: finds your copy and builds
    python -I make_game.py                                      # same, from a terminal
    python -I make_game.py --find                               # list the copies found on this PC
    python -I make_game.py --game "D:\path\to\your\package" --out "D:\Games\ReCity"
    python -I make_game.py --game "..." --check                 # only check the copy, build nothing
    python -I make_game.py --stages shaders,assets              # only some stages

The game folder is your own Xbox Series package, version 1.0.2.1, with its files already readable on disk
(see game/xbox-1.0.2.1.json for the file list). It is found automatically in Downloads, Desktop, Documents,
Games, your home folder and the top of each drive (two folder levels down). This script never decrypts or
works around anything: it reads plain files and writes everything it makes under --out. The only thing it
downloads is the third_party/rpf9-explorer submodule, when it is missing. Never share what it makes.

Stages, in order (each skips work that is already done, so a stopped build continues where it left off):
    check     file names and sizes against game/<version>.json (add --full-check for SHA-256, slow)
    shaders   carve shaders.rpf, unpack the native RDNA2 code, disassemble, translate to SPIR-V and index it
    assets    models (OBJ), texture dictionaries and texture pools (DDS), audio banks (AWC; --wav adds PCM WAV)
    runtime   build the loader (needs the game's executable to run, not to build). Off Windows, or to skip the
              build, --runtime-build DIR takes a Windows build of runtime/ instead (the runtime-windows artifact of
              the Runtime workflow, or your own) and, off Windows, writes gta6rt.sh to start it with Wine
    pipelines create every translated shader on your GPU's driver (and every compute pipeline), report anything
              the driver rejects, and save the pipeline cache next to the port so the first boot doesn't compile
"""
import argparse
import functools
import hashlib
import json
import os
import re
import shutil
import stat
import subprocess
import sys
import time

ROOT = os.path.dirname(os.path.abspath(__file__))
TOOLS = os.path.join(ROOT, "tools")
VERSIONS = os.path.join(ROOT, "game")
STAGES = ["check", "shaders", "assets", "runtime", "pipelines"]
WINDOWS_ONLY = ("runtime",)   # off Windows only with --runtime-build
RUNTIME_FILES = ("gta6rt.exe", "gta6rt_tls_host.dll")
# Archives scanned for models and texture dictionaries, small to large.
MODEL_ARCHIVES = [
    "common.rpf", "textures.rpf", "data.rpf",
    "pack/story000_restofworld/story000_restofworld.rpf", "pack/shared_minigame000/shared_minigame000.rpf",
    "pack/core_restofworld/core_restofworld.rpf", "pack/core_restofworld001/core_restofworld001.rpf",
    "packs.rpf", "pack/story000/story000.rpf", "levels.rpf",
]


def log(msg: str) -> None:
    print(f"{time.strftime('%H:%M:%S')}  {msg}", flush=True)


def fail(msg: str) -> "None":
    print(f"\nERROR: {msg}", file=sys.stderr)
    sys.exit(1)


def below_normal() -> None:
    """Keep the PC usable while a long build runs."""
    if os.name == "nt":
        import ctypes
        from ctypes import wintypes

        k32 = ctypes.windll.kernel32
        k32.GetCurrentProcess.argtypes = ()
        k32.GetCurrentProcess.restype = wintypes.HANDLE
        k32.SetPriorityClass.argtypes = (wintypes.HANDLE, wintypes.DWORD)
        k32.SetPriorityClass.restype = wintypes.BOOL
        k32.SetPriorityClass(k32.GetCurrentProcess(), 0x00004000)


def run(args: list, **kw) -> None:
    log("  " + " ".join(os.path.basename(str(a)) if i == 0 else str(a) for i, a in enumerate(args)))
    r = subprocess.run([str(a) for a in args], **kw)
    if r.returncode != 0:
        fail(f"{os.path.basename(str(args[0]))} exited with {r.returncode}")


def py(tool: str, *args) -> None:
    run([sys.executable, "-I", os.path.join(TOOLS, tool), *args])


def tool_available(cmd: str) -> bool:
    """A PATH name, a path, or a whole command line such as 'wsl -e /usr/lib/llvm-21/bin/llvm-mc'."""
    cmd = cmd.strip().strip('"')
    if os.path.isfile(cmd):
        return True
    head = cmd.split()[0].strip('"') if cmd.split() else ""
    return bool(head and (shutil.which(head) or os.path.isfile(head)))


def need(exe: str, hint: str) -> str:
    if not tool_available(exe):
        fail(f"'{exe}' was not found on PATH. {hint}")
    return exe


# ---------------------------------------------------------------- check
def versions() -> list:
    out = []
    for name in sorted(os.listdir(VERSIONS)):
        if name.endswith(".json"):
            with open(os.path.join(VERSIONS, name), encoding="utf-8") as f:
                out.append(json.load(f))
    return out


# Small files checked by size to recognise a version without reading anything large.
PROBES = ("MicrosoftGame.Config", "Catalog000.bin", "appdata0.rpf")


def probe_mismatches(game: str, version: dict) -> list[str]:
    """Describe which probe files prevent a version match, using only filesystem metadata."""
    files = version["files"]
    probes = [name for name in PROBES if name in files]
    if not probes:
        return ["No version probe files are listed in the manifest."]

    mismatches = []
    for name in probes:
        expected_size = files[name]["size"]
        try:
            info = os.stat(os.path.join(game, name))
        except (FileNotFoundError, NotADirectoryError):
            mismatches.append(f"Missing {name}.")
            continue
        except OSError as error:
            mismatches.append(f"Cannot read file metadata for {name} ({error.strerror}).")
            continue

        if not stat.S_ISREG(info.st_mode):
            mismatches.append(f"{name} is not a regular file.")
        elif info.st_size != expected_size:
            mismatches.append(f"Wrong size for {name} ({info.st_size} bytes, expected {expected_size}).")
    return mismatches


def match_version(game: str):
    """The supported version this folder is, or None. Only names and sizes are read."""
    return next((v for v in versions() if not probe_mismatches(game, v)), None)


def load_version(game: str) -> dict:
    reports = []
    for version in versions():
        mismatches = probe_mismatches(game, version)
        if not mismatches:
            return version
        reports.append(f"  {version['title']} {version['version']}\n    " + "\n    ".join(mismatches))
    fail("This doesn't look like a supported version of the game. Point --game at the folder that holds "
         "MicrosoftGame.Config and the .rpf archives.\nSupported:\n"
         + "\n".join(reports or ["  No version manifests found."]))


def find_dumps() -> list:
    """Folders on this PC that hold a supported version: Downloads, Desktop, Documents, the home folder and the
    top of each drive, up to two folder levels down. Only folder names and a few file sizes are read."""
    home = os.path.expanduser("~")
    roots = [os.path.join(home, d) for d in ("Downloads", "Desktop", "Documents", "Games")] + [home]
    if os.name == "nt":
        import string
        roots += [f"{d}:\\" for d in string.ascii_uppercase if os.path.isdir(f"{d}:\\")]
    else:
        roots += ["/mnt", "/media"]
    skip = {"windows", "program files", "program files (x86)", "programdata", "appdata", "$recycle.bin",
            "system volume information", "node_modules", ".git"}
    visited_depths, found = {}, {}

    def visit(d: str, depth: int) -> None:
        try:
            real = os.path.normcase(os.path.realpath(d))
        except OSError:
            return
        previous_depth = visited_depths.get(real, -1)
        if real in found or previous_depth >= depth:
            return
        # A later root can reach the same folder with more levels left to search.
        visited_depths[real] = depth
        if previous_depth < 0 and os.path.isfile(os.path.join(d, "MicrosoftGame.Config")):
            v = match_version(d)
            if v:
                found[real] = (d, v)
                return
        if depth == 0:
            return
        try:
            with os.scandir(d) as it:
                subs = [e.path for e in it if e.is_dir(follow_symlinks=False)
                        and e.name.lower() not in skip and not e.name.startswith((".", "$"))]
        except OSError:
            return
        for s in subs:
            visit(s, depth - 1)

    for r in roots:
        if os.path.isdir(r):
            visit(r, 2)
    return list(found.values())


def choose_game() -> str:
    """No --game given: find the dump, or ask for it."""
    log("looking for your game files...")
    found = find_dumps()
    interactive = sys.stdin is not None and sys.stdin.isatty()
    if len(found) == 1:
        log(f"found {found[0][1]['title']} {found[0][1]['version']} in {found[0][0]}")
        return found[0][0]
    if found:
        for i, (d, v) in enumerate(found, 1):
            print(f"  {i}. {d}  ({v['title']} {v['version']})")
        if not interactive:
            fail("More than one copy found: choose one with --game.")
        while True:
            pick = input("Which one? ").strip()
            if pick.isdigit() and 1 <= int(pick) <= len(found):
                return found[int(pick) - 1][0]
    if not interactive:
        fail("Your game files weren't found. Give the folder with --game.")
    print("Your game files weren't found automatically. Paste the folder that holds MicrosoftGame.Config "
          "and the .rpf archives.")
    while True:
        d = input("Game folder: ").strip().strip('"')
        if d and match_version(d):
            return d
        print("  That folder isn't a supported version of the game. Try again.")


def default_out() -> str:
    return os.path.join(os.path.expanduser("~"), "Documents", "ReCity")


# ---------------------------------------------------------------- preflight
MIN_FREE_GB = {"shaders": 30, "assets": 300}


def pipeline_check_prerequisite(runtime_selected: bool = False) -> str:
    """Why the pipelines stage can't run yet. Kept here so preflight can fail before a long shader build;
    pipelines() prints its own, more detailed message when the stage is reached. On Windows the runtime stage
    only builds the checker when VULKAN_SDK is set (scripts/build_runtime.ps1)."""
    if runtime_selected:
        return ("VULKAN_SDK (the runtime stage builds vk_pipeline_check only when it is set, and the pipelines "
                "stage needs that executable)")
    return ("vk_pipeline_check (needed by the pipelines stage; run the runtime stage on Windows, or build it "
            "with CMake as described in README.md)")


def preflight(stages: list, work: str, wav: bool = False, runtime_build: str | None = None) -> None:
    """Find every missing prerequisite before a long build starts, and list them all at once."""
    if os.name != "nt" and not runtime_build:
        asked = [s for s in stages if s in WINDOWS_ONLY]
        if asked:
            fail(f"The {', '.join(asked)} stage builds on Windows only for now. Pass --runtime-build with a Windows "
                 "build of runtime/ (README.md, \"Running the loader on Linux\"), or leave it out of --stages; "
                 "without --stages it is left out on this system.")
    if "runtime" in stages and runtime_build:
        absent = [n for n in RUNTIME_FILES if not os.path.isfile(os.path.join(runtime_build, n))]
        if absent:
            fail(f"--runtime-build: {runtime_build} has no {' or '.join(absent)}")
    missing = []
    if wav and "assets" in stages and not shutil.which("ffmpeg"):
        missing.append("ffmpeg (needed for --wav): https://ffmpeg.org/download.html, then reopen the terminal")
    if sys.version_info < (3, 12):
        missing.append("Python 3.12 or newer: https://www.python.org/downloads/")
    if "shaders" in stages:
        llvm = os.environ.get("LLVM_MC", "llvm-mc")
        if not tool_available(llvm):
            missing.append(
                "llvm-mc (LLVM 21+ with the AMDGPU target). The official Windows LLVM build has no AMDGPU "
                "target: build a native one with scripts\\build_llvm_mc.ps1, or install llvm-21 in WSL and set "
                "LLVM_MC to the whole command, e.g. "
                "LLVM_MC=\"wsl -d Ubuntu -e /usr/lib/llvm-21/bin/llvm-mc\" (docs/design.md)")
        for t in ("spirv-as", "spirv-val"):
            if not shutil.which(t):
                missing.append(f"{t}: install the Vulkan SDK, https://vulkan.lunarg.com/ (then reopen the terminal)")
    if "assets" in stages:
        if not dotnet_sdk_ok():
            missing.append(".NET 8 SDK (the .NET runtime alone can't build rpf9dump): "
                           "https://dotnet.microsoft.com/download/dotnet/8.0")
        ensure_submodule()
    if "runtime" in stages and not runtime_build and not visual_cpp_tools_ok():
        missing.append("Visual Studio 2022 with 'Desktop development with C++'")
    # The pipelines stage needs a checker the runtime stage builds (on Windows only with VULKAN_SDK set).
    # Without this check a build with shaders and pipelines spends hours before failing at the very end.
    if "pipelines" in stages and not pipeline_check_exe():
        runtime_building = "runtime" in stages and os.name == "nt" and not runtime_build
        if not runtime_building or not os.environ.get("VULKAN_SDK"):
            missing.append(pipeline_check_prerequisite(runtime_building))
    if missing:
        fail("Install these first, then run the build again:\n  - " + "\n  - ".join(dict.fromkeys(missing)))
    need_gb = sum(MIN_FREE_GB.get(s, 0) for s in stages)
    os.makedirs(work, exist_ok=True)
    free_gb = shutil.disk_usage(work).free / 2**30
    if free_gb < need_gb:
        fail(f"{free_gb:.0f} GB free on the drive of {work}, about {need_gb} GB is needed. "
             "Free some space or choose another drive with --work.")


def visual_cpp_tools_ok() -> bool:
    """Look for the x64 C++ tools required by scripts/build_runtime.ps1."""
    vswhere = os.path.join(os.environ.get("ProgramFiles(x86)", r"C:\Program Files (x86)"),
                           "Microsoft Visual Studio", "Installer", "vswhere.exe")
    if not os.path.isfile(vswhere):
        return False
    try:
        result = subprocess.run([vswhere, "-latest", "-products", "*", "-requires",
                                 "Microsoft.VisualStudio.Component.VC.Tools.x86.x64",
                                 "-property", "installationPath"], capture_output=True, timeout=60)
    except (OSError, subprocess.SubprocessError):
        return False
    return result.returncode == 0 and bool(result.stdout.strip())


def dotnet_sdk_ok() -> bool:
    """True if a .NET SDK 8 or newer is installed. `dotnet` is also on PATH with only a runtime, and then
    `dotnet build` fails with "No .NET SDKs were found"."""
    if not shutil.which("dotnet"):
        return False
    try:
        r = subprocess.run(["dotnet", "--list-sdks"], capture_output=True, text=True, timeout=60)
    except (OSError, subprocess.SubprocessError):
        return False
    return any(int(m) >= 8 for m in re.findall(r"^(\d+)\.", r.stdout, re.M))


def ensure_submodule() -> None:
    core = os.path.join(ROOT, "third_party", "rpf9-explorer", "Core")
    if os.path.isdir(core) and os.listdir(core):
        return
    git = shutil.which("git")
    if git and subprocess.run([git, "-C", ROOT, "rev-parse", "--resolve-git-dir", ".git"],
                              stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL).returncode == 0:
        log("fetching third_party/rpf9-explorer")
        r = subprocess.run([git, "-C", ROOT, "submodule", "update", "--init", "--recursive"])
        if r.returncode == 0 and os.path.isdir(core):
            return
    fail("third_party/rpf9-explorer is missing. Download the project with: "
         "git clone --recursive <this repository's URL>")


def check(game: str, full: bool) -> dict:
    if not os.path.isdir(game):
        fail(f"Game folder not found: {game}")
    v = load_version(game)
    log(f"check: {v['title']} {v['version']}, {len(v['files'])} files")
    bad = 0
    for rel, info in v["files"].items():
        p = os.path.join(game, rel)
        if not os.path.isfile(p):
            print(f"  missing  {rel}"); bad += 1
        elif os.path.getsize(p) != info["size"]:
            print(f"  wrong size  {rel}"); bad += 1
    if bad:
        fail(f"{bad} file(s) missing or different. Use a complete, unmodified copy of version {v['version']}.")
    if full:
        py("manifest.py", "verify", game, "--manifest", os.path.join(VERSIONS, f"xbox-{v['version']}.json"))
    exe = os.path.join(game, v["expected_exe"])
    log(f"check: all files present{' and hashes match' if full else ''}. "
        + ("Executable found." if os.path.isfile(exe) else
           f"{v['expected_exe']} is not in the folder: the runtime stage can be built but not run."))
    return v


# ---------------------------------------------------------------- shaders
def shaders(game: str, work: str, jobs: int, emulate: bool = False, keep_emulated: bool = False) -> None:
    src = os.path.join(game, "shaders.rpf")
    sh = os.path.join(work, "shaders")
    dxbc = os.path.join(sh, "dxbc")
    spirv = os.path.join(sh, "spirv")
    # Each stage counts as finished only when the file it writes last is there, never because its folder exists
    # or holds many files: a run stopped part-way leaves both. Re-running a stage drops the later stages' proof.
    carved = os.path.join(dxbc, "index.json")             # shader_carve.py, renamed into place at the end
    unpacked = os.path.join(dxbc, "fssm_index.json")      # fssm_unpack.py, the same
    disassembled = os.path.join(dxbc, "disasm.done")      # written here once shader_disasm.py exits with 0
    translated = os.path.join(spirv, "index.json")        # rdna2spirv.py --merge, renamed into place
    lookup = os.path.join(spirv, "lookup.tsv")             # shader_lookup.py, after translation
    if not os.path.isfile(carved):
        log("shaders: carving shaders.rpf")
        drop(unpacked, disassembled, translated, lookup)
        py("shader_carve.py", src, dxbc)
    if not os.path.isfile(unpacked):
        log("shaders: unpacking native code")
        drop(disassembled, translated, lookup)
        py("fssm_unpack.py", dxbc)
    # rdna2spirv.py finds index.json, the .dxbc files and fssm/ in the parent of the .s files' folder, so the
    # disassembly must sit inside the carve folder: next to it, every stage reads as "?" and is rejected.
    disasm = os.path.join(dxbc, "disasm")
    old = os.path.join(sh, "disasm")
    if os.path.isdir(old) and not os.path.isdir(disasm):
        log("shaders: moving disasm into the carve folder and translating again")
        os.rename(old, disasm)
        shutil.rmtree(spirv, ignore_errors=True)
        mark_done(disassembled)
    if not os.path.isfile(disassembled) and os.path.isfile(translated):
        # A work folder from before disasm.done existed: its translation finished, so its disassembly had too.
        # Without this, every earlier build would disassemble and translate the whole corpus again.
        mark_done(disassembled)
    if not os.path.isfile(disassembled):
        need(os.environ.get("LLVM_MC", "llvm-mc"),
             "Install LLVM 21 or newer with the AMDGPU target, or set LLVM_MC to llvm-mc's path or whole command.")
        log("shaders: disassembling (gfx1013)")
        drop(translated, lookup)
        py("shader_disasm.py", os.path.join(dxbc, "fssm"), "--out", disasm, "--mcpu", "gfx1013", "--jobs", jobs)
        mark_done(disassembled)
    # The translation also depends on the translator's own files, so their digest is kept beside it. A folder without
    # it (from before the file existed), with an unreadable one or with another one is translated again; carving, unpacking and
    # disassembly stay current.
    sources_file = os.path.join(spirv, "translation_sources.sha256")
    sources = translation_sources_digest()
    if os.path.isfile(translated):
        try:
            with open(sources_file, encoding="utf-8") as f:
                had_sources = f.read().strip()
        except (OSError, UnicodeError):
            had_sources = ""
        if had_sources != sources:
            log("shaders: no matching translator fingerprint for the existing shaders: translating again")
            drop(translated, lookup)
    # The translation depends on --wave64-emulate, so the mode it was made with is kept beside it. A folder from
    # before the file existed was translated without emulation.
    mode_file = os.path.join(spirv, "wave64_emulate.txt")
    want = "on" if emulate else "off"
    try:
        with open(mode_file, encoding="utf-8", errors="replace") as f:
            had = f.read().strip()
    except OSError:
        had = "off"
    if had == "on" and want == "off" and keep_emulated:
        # auto answers differently from run to run (a GPU asleep or hidden, vulkaninfo missing); emulated shaders are
        # exact on every GPU, so they are kept rather than translating the whole corpus again. When they are
        # translated again for another reason, or a stopped translation is retried, they stay emulated.
        log("shaders: the shaders were translated with wave64 emulation and it stays on (exact on every GPU); "
            "--wave64-emulate off translates them natively")
        emulate, want = True, "on"
    elif had != want and os.path.isfile(translated):
        log(f"shaders: wave64 emulation is now {want} (the shaders were translated with it {had}): "
            "translating again")
        drop(translated, lookup)
    if not os.path.isfile(translated):
        drop(lookup)
        need("spirv-as", "Install the Vulkan SDK (it includes spirv-as and spirv-val) and reopen the terminal.")
        need("spirv-val", "Install the Vulkan SDK and reopen the terminal.")
        log(f"shaders: translating RDNA2 to SPIR-V on {jobs} processes (the longest step)")
        # The mode and the translator's digest go down before the translation starts, while there is no index.json:
        # a stop at any point then leaves either no index (translated again) or an index with the right mode and
        # digest, never a guessed one. rdna2spirv.py --merge writes index.json last, after the stubs.
        os.makedirs(spirv, exist_ok=True)
        with open(mode_file, "w", encoding="utf-8") as f:
            f.write(want + "\n")
        with open(sources_file, "w", encoding="utf-8") as f:
            f.write(sources + "\n")
        translate(disasm, spirv, jobs, emulate=emulate)
    ensure_shader_lookup(work)
    log("shaders: done")


def ensure_shader_lookup(work: str) -> str | None:
    """Return the translated shader directory, refreshing the runtime lookup when needed."""
    dxbc = os.path.join(work, "shaders", "dxbc")
    spirv = os.path.join(work, "shaders", "spirv")
    lookup = os.path.join(spirv, "lookup.tsv")
    indexes = (os.path.join(dxbc, "index.json"), os.path.join(spirv, "index.json"))
    producers = (os.path.join(TOOLS, "shader_lookup.py"), os.path.join(TOOLS, "fssm_unpack.py"))
    try:
        changed = max(os.stat(p).st_mtime_ns for p in (*indexes, *producers))
    except FileNotFoundError:
        return None
    if not os.path.isfile(lookup) or os.stat(lookup).st_mtime_ns < changed:
        py("shader_lookup.py", dxbc, spirv)
    return spirv


def mark_done(path: str) -> None:
    with open(path, "w", encoding="utf-8") as f:
        f.write("shader_disasm.py finished\n")


WAVE64_MODES = ("auto", "on", "off")


def smallest_max_subgroup(vulkaninfo_text: str):
    """The smallest maxSubgroupSize vulkaninfo reports over all devices (text or --json output), or None."""
    size = r'maxSubgroupSize"?\s*[=:]\s*(\d+)'
    starts = [m.start() for m in re.finditer(r'deviceName"?\s*[=:]', vulkaninfo_text)]
    if not starts:
        sizes = [int(n) for n in re.findall(size, vulkaninfo_text)]
        return min(sizes) if sizes else None
    # One section per device (a 1.3 device can print the size twice, in two property structs): one value each,
    # and a device that prints none makes the answer unknown rather than being left out of the smallest.
    per_device = []
    for a, b in zip(starts, starts[1:] + [len(vulkaninfo_text)]):
        sizes = [int(n) for n in re.findall(size, vulkaninfo_text[a:b])]
        if not sizes:
            return None
        per_device.append(min(sizes))
    return min(per_device)


def wave64_emulate(mode: str) -> bool:
    """Whether to translate with --wave64-emulate (docs/design.md, "Wave64 emulation"). A wave64 compute or mesh
    shader is only exact without it when the GPU gives it 64-wide subgroups; with it, it is exact on any subgroup
    size, at the cost of a workgroup barrier per segment. "auto" turns it on unless every Vulkan device reports
    maxSubgroupSize >= 64, so a PC with both a 64-wide and a 32-wide GPU, or one vulkaninfo can't read, gets the
    output that is exact on all of them."""
    if mode == "on":
        return True
    if mode == "off":
        return False
    exe = shutil.which("vulkaninfo")
    size = None
    if exe:
        try:
            r = subprocess.run([exe], capture_output=True, text=True, errors="replace", timeout=120)
            size = smallest_max_subgroup(r.stdout)
        except (OSError, subprocess.SubprocessError):
            size = None
    if size is None:
        log("shaders: couldn't read the GPU's subgroup size from vulkaninfo: wave64 emulation on "
            "(exact on every GPU; --wave64-emulate off to skip it on a GPU with 64-wide subgroups)")
        return True
    on = size < 64
    if not on and runtime_gpu_native64() is False:
        log(f"shaders: smallest maximum subgroup size is {size}, but the GPU the runtime would use can't be made to "
            "run compute and mesh shaders 64-wide (subgroupSizeControl and the stage bits): wave64 emulation on")
        return True
    log(f"shaders: smallest maximum subgroup size is {size}: wave64 emulation {'on' if on else 'off'}")
    return on


def runtime_gpu_native64():
    """True or False as tools/vk_subgroup_info.py answers for the GPU the runtime would use (the same test as
    vk_pipeline_check's can_require_sg: subgroupSizeControl, and compute and mesh in requiredSubgroupSizeStages),
    or None when it can't tell. It only ever turns emulation on: vulkaninfo's maxSubgroupSize alone doesn't say
    that a 64-wide subgroup can be requested."""
    try:
        r = subprocess.run([sys.executable, "-I", os.path.join(TOOLS, "vk_subgroup_info.py")],
                           capture_output=True, text=True, timeout=60)
        return bool(json.loads(r.stdout.strip().splitlines()[-1])["native64"])
    except (OSError, ValueError, IndexError, KeyError, subprocess.SubprocessError):
        return None


# Source and data files that produce the translated modules, metadata and partner stubs.
TRANSLATION_SOURCES = ("rdna2spirv.py", "shader_ir.py", "cfg_structure.py", "fssm_header.py", "lane_masks.py",
                       "shader_meta.py", "spirv_stubs.py", "gfx10_formats.json")


def translation_sources_digest() -> str:
    """SHA-256 over the name and exact bytes of each TRANSLATION_SOURCES file."""
    h = hashlib.sha256()
    for name in TRANSLATION_SOURCES:
        with open(os.path.join(TOOLS, name), "rb") as f:
            data = f.read()
        h.update(f"{name}\0{len(data)}\0".encode())
        h.update(data)
    return h.hexdigest()


def drop(*paths: str) -> None:
    """Remove the files that mark later stages finished, so they run again on this stage's new output."""
    for p in paths:
        if os.path.isfile(p):
            os.remove(p)


def translate(disasm: str, spirv: str, jobs: int, emulate: bool = False) -> None:
    """rdna2spirv.py runs on one core: start one --shard per job side by side, then merge their index parts."""
    os.makedirs(spirv, exist_ok=True)
    for f in os.listdir(spirv):  # parts from an earlier run with another --jobs would be merged in too
        if f.startswith("index.part") and f.endswith(".json"):
            os.remove(os.path.join(spirv, f))
    tool = os.path.join(TOOLS, "rdna2spirv.py")
    extra = ["--fssm-dir", os.path.join(os.path.dirname(disasm), "fssm")]
    if emulate:
        extra.append("--wave64-emulate")
    log(f"  rdna2spirv.py {disasm} --out {spirv} --shard 0..{jobs - 1}/{jobs}" + "".join(" " + e for e in extra))
    # --no-asm: keep only the .spv modules; the .spvasm text would add ~35 GB for the corpus
    procs = [subprocess.Popen([sys.executable, "-I", tool, disasm, "--out", spirv, "--shard", f"{i}/{jobs}", "--no-asm",
                               *extra])
             for i in range(jobs)]
    bad = [f"shard {i} exited with {r}" for i, r in enumerate(p.wait() for p in procs) if r != 0]
    if bad:
        fail("rdna2spirv.py: " + ", ".join(bad))
    py("rdna2spirv.py", disasm, "--out", spirv, "--merge")


# ---------------------------------------------------------------- assets
def rpf9dump(work: str) -> str:
    exe = os.path.join(work, "tools", "rpf9dump", "rpf9dump.exe" if os.name == "nt" else "rpf9dump")
    core = os.path.join(ROOT, "third_party", "rpf9-explorer", "Core")
    if not os.path.isdir(core):
        fail("third_party/rpf9-explorer is empty. Run: git submodule update --init")
    need("dotnet", "Install the .NET 8 SDK.")
    log("assets: building rpf9dump")
    run(["dotnet", "build", os.path.join(TOOLS, "rpf9dump", "rpf9dump.csproj"), "-c", "Release",
         "-o", os.path.dirname(exe), "--nologo", "-v", "q"])
    return exe


def assets(game: str, work: str, wav: bool, jobs: int) -> None:
    get_exporter = functools.cache(rpf9dump)
    out = os.path.join(work, "assets")
    for rel in MODEL_ARCHIVES:
        src = os.path.join(game, rel)
        name = os.path.splitext(os.path.basename(rel))[0]
        for mode in ("models", "textures"):
            if os.path.isfile(os.path.join(out, name, mode, "manifest.json")):
                continue
            log(f"assets: {mode} from {rel}")
            run([get_exporter(work), mode, src, out])
    # Texture pools: data/ttdb/** and each pack's own pack/<name>/data/ttdb/** (pool names repeat across packs,
    # so pack pools go under ttpf_pack/<pack>/).
    pools = []
    for root, _, files in os.walk(game):
        pools += [os.path.join(root, f) for f in files if f.lower().endswith(".ttpf")]
    history = os.environ.get("RECITY_BCPACK_HISTORY")
    for p in sorted(pools, key=os.path.getsize):
        name = os.path.splitext(os.path.basename(p))[0]
        parts = os.path.relpath(p, game).replace("\\", "/").split("/")
        dest = os.path.join(out, "ttpf_pack", parts[1]) if parts[0] == "pack" else os.path.join(out, "ttpf")
        manifest = os.path.join(dest, name, "manifest.json")
        try:
            with open(manifest, encoding="utf-8-sig") as f:
                complete = json.load(f).get("TtpfExportVersion") == 3
        except (FileNotFoundError, json.JSONDecodeError):
            complete = False
        # An explicit table may have changed since a previous successful export.
        if complete and not history:
            continue
        log(f"assets: texture pool {os.path.relpath(p, game)}")
        command = [get_exporter(work), "ttpf", p, dest]
        if history:
            command.extend(["--history", history])
        run(command, env={**os.environ, "RECITY_PYTHON": sys.executable})
    if not os.path.isfile(os.path.join(out, "audio", "audio_manifest.json")):
        log("assets: audio banks")
        run([get_exporter(work), "audio", os.path.join(game, "audio.rpf"), out])
    # The two audio steps below count as finished only by a marker written after they succeed: their folders are
    # created first and exist after a stopped run too.
    ogg = os.path.join(out, "audio", "ogg")
    ogg_done = os.path.join(out, "audio", "ogg.done")
    if not os.path.isfile(ogg_done):
        # Lossless: the banks' Opus packets repackaged as standard Ogg Opus files (PCM streams as .wav)
        log("assets: audio streams -> Ogg Opus")
        py("awc_opus.py", os.path.join(out, "audio", "awc"), ogg)
        mark(ogg_done, "awc_opus.py")
    if wav:
        if not os.path.isdir(ogg):
            fail("assets: no Ogg Opus output to decode. The audio bank step must finish first (run the assets stage).")
        # Opt-in: lossless Ogg Opus -> 16-bit PCM WAV, several times larger. Existing WAVs are skipped.
        log("assets: audio Ogg Opus -> PCM WAV")
        py("audio_wav.py", ogg, "--out", os.path.join(out, "audio", "wav"), "--jobs", str(jobs))
    xma_dir = os.path.join(out, "audio", "xma")
    xma_done = os.path.join(out, "audio", "xma.done")
    if not os.path.isfile(xma_done):
        log("assets: XMA2 streams")
        run([get_exporter(work), "xma", os.path.join(game, "audio.rpf"), out])
        mark(xma_done, "rpf9dump xma")
    # Every run: decodes what a stopped or failed run left, and everything once ffmpeg is installed later.
    ff = shutil.which("ffmpeg")
    if ff:
        decode_xma(ff, xma_dir)
    else:
        log("assets: ffmpeg not on PATH: XMA2 streams kept as .xma.wav (ffmpeg decodes them)")
    log("assets: done")


def mark(path: str, what: str) -> None:
    """Write a step's completion marker; call it only after the step succeeded."""
    with open(path, "w", encoding="utf-8") as f:
        f.write(f"{what} finished\n")


def decode_xma(ff: str, xma_dir: str) -> None:
    """XMA2 (.xma.wav) -> 16-bit PCM .wav with ffmpeg, for each stream that has no .wav yet. ffmpeg writes to a
    temporary name that is renamed when it succeeds, so a stopped or failed decode never leaves a short .wav."""
    todo = []
    for root, _, files in os.walk(xma_dir):
        for f in files:
            if f.endswith(".xma.wav") and not os.path.isfile(os.path.join(root, f[:-8] + ".wav")):
                todo.append(os.path.join(root, f))
    if not todo:
        return
    log(f"assets: XMA2 -> PCM WAV (ffmpeg), {len(todo)} stream(s)")
    bad = []
    for src in sorted(todo):
        dst = src[:-8] + ".wav"
        tmp = dst + ".part"
        r = subprocess.run([ff, "-v", "error", "-y", "-i", src, "-c:a", "pcm_s16le", "-f", "wav", tmp])
        if r.returncode == 0 and os.path.isfile(tmp):
            os.replace(tmp, dst)
        else:
            bad.append(src)
            if os.path.isfile(tmp):
                os.remove(tmp)
    if bad:
        log(f"assets: ffmpeg could not decode {len(bad)} XMA2 stream(s), first {os.path.relpath(bad[0], xma_dir)}. "
            "They stay as .xma.wav; the next run tries them again.")


# ---------------------------------------------------------------- runtime
WINE_LAUNCHER = """#!/bin/sh
# Starts the Windows build of the loader with Wine. WINE picks another one, e.g. a Proton build's bin/wine.
here=$(dirname "$(readlink -f "$0")")
exec "${WINE:-wine}" "$here/gta6rt.exe" "$@"
"""


def package_shader_lookup(work: str, out: str) -> None:
    spirv = ensure_shader_lookup(work)
    sidecar = os.path.join(out, "shader_path.txt")
    if spirv is None:
        drop(sidecar)
        return
    try:
        path = os.path.relpath(spirv, out)
    except ValueError:  # Windows paths on different drives cannot be made relative.
        path = os.path.abspath(spirv)
    temp = sidecar + ".tmp"
    with open(temp, "w", encoding="utf-8", newline="\n") as f:
        f.write(path + "\n")
    os.replace(temp, sidecar)


def runtime(game: str, out: str, v: dict, runtime_build: str | None = None, *, work: str | None = None) -> None:
    if runtime_build:
        log(f"runtime: using the build in {runtime_build}")
        build = runtime_build
    elif os.name != "nt":
        fail("The runtime builds on Windows only for now: pass --runtime-build with a Windows build of runtime/.")
    else:
        log("runtime: building")
        run(["powershell", "-NoProfile", "-ExecutionPolicy", "Bypass", "-File",
             os.path.join(ROOT, "scripts", "build_runtime.ps1")])
        build = os.path.join(ROOT, "runtime", "build")
    artifacts = [os.path.join(build, name) for name in RUNTIME_FILES]
    for built in artifacts:
        if not os.path.isfile(built):
            fail(f"runtime: {'build did not produce' if not runtime_build else 'no'} {built}")
    os.makedirs(out, exist_ok=True)
    for built in artifacts:
        shutil.copy2(built, out)
    with open(os.path.join(out, "game_path.txt"), "w", encoding="utf-8") as f:
        f.write(os.path.abspath(game))
    if work is not None:
        package_shader_lookup(work, out)
    start = os.path.join(out, "gta6rt.exe")
    if os.name != "nt":
        start = os.path.join(out, "gta6rt.sh")
        with open(start, "w", encoding="utf-8", newline="\n") as f:
            f.write(WINE_LAUNCHER)
        os.chmod(start, os.stat(start).st_mode | stat.S_IXUSR | stat.S_IXGRP | stat.S_IXOTH)
    if not os.path.isfile(os.path.join(game, v["expected_exe"])):
        log(f"runtime: built, but {v['expected_exe']} is missing from your copy, so there is nothing to run yet.")
    else:
        log(f"runtime: done. Start {start}")


def positive_int(text: str) -> int:
    """--jobs: 0 or less would start no translation shard and merge an empty index as if the step had finished."""
    try:
        value = int(text)
    except ValueError:
        raise argparse.ArgumentTypeError(f"invalid int value: {text!r}") from None
    if value < 1:
        raise argparse.ArgumentTypeError("must be at least 1")
    return value


def pipeline_check_exe():
    """vk_pipeline_check where the build puts it: runtime/build on Windows (scripts/build_runtime.ps1), the CMake
    build folders of the README and CONTRIBUTING.md elsewhere."""
    build = os.path.join(ROOT, "runtime", "build")
    if os.name == "nt":
        found = [os.path.join(build, "vk_pipeline_check.exe")]
    else:
        found = [os.path.join(build, "linux", "vk_pipeline_check"), os.path.join(build, "vk_pipeline_check")]
    return next((p for p in found if os.path.isfile(p)), None)


def pipelines(work: str, out: str, jobs: "int | None" = None) -> None:
    exe = pipeline_check_exe()
    spirv = os.path.join(work, "shaders", "spirv")
    if not exe and os.name == "nt":
        fail("vk_pipeline_check.exe wasn't built: run the runtime stage with the Vulkan SDK installed.")
    if not exe:
        fail("vk_pipeline_check wasn't built. With CMake 3.24+, a C++20 compiler and the Vulkan headers and "
             "loader installed, run: cmake -S runtime -B runtime/build/linux && "
             "cmake --build runtime/build/linux --parallel")
    if not os.path.isfile(os.path.join(spirv, "index.json")):
        fail("No translated shaders yet: run the shaders stage first.")
    log("pipelines: creating every shader module and compute pipeline on this GPU")
    os.makedirs(out, exist_ok=True)
    # --jobs: make_game.py's own; without it vk_pipeline_check uses half the hardware threads whatever was asked
    run([exe, spirv, os.path.join(out, "pipeline_cache.bin"), *(["--jobs", str(jobs)] if jobs else [])])
    log("pipelines: done")


def main() -> int:
    ap = argparse.ArgumentParser(description="Build the PC port from your own copy of the game.")
    ap.add_argument("--game", help="your package folder (found automatically if left out)")
    ap.add_argument("--out", help="folder for the finished port (default Documents/ReCity)")
    ap.add_argument("--work", help="folder for intermediate files (hundreds of GB; default <out>/work)")
    ap.add_argument("--stages", help="comma list from: " + ",".join(STAGES))
    ap.add_argument("--check", action="store_true", help="only check the game files")
    ap.add_argument("--full-check", action="store_true", help="also compare SHA-256 of every file (slow)")
    ap.add_argument("--wav", action="store_true",
                    help="also decode the Ogg Opus audio to 16-bit PCM WAV (much larger; needs ffmpeg)")
    ap.add_argument("--jobs", type=positive_int, default=max(1, (os.cpu_count() or 2) // 2))
    ap.add_argument("--find", action="store_true", help="only list the game copies found on this PC")
    ap.add_argument("--runtime-build", metavar="DIR",
                    help="a Windows build of runtime/ (gta6rt.exe and gta6rt_tls_host.dll) for the runtime stage "
                         "instead of building it; off Windows the stage needs it and adds gta6rt.sh for Wine")
    ap.add_argument("--wave64-emulate", choices=WAVE64_MODES, default="auto",
                    help="translate wave64 compute and mesh shaders to be exact on any subgroup size (needed on "
                         "32-wide GPUs: NVIDIA, Intel). auto (default) turns it on unless vulkaninfo shows that "
                         "every GPU has 64-wide subgroups")
    a = ap.parse_args()
    stages = STAGES
    if a.stages is not None:
        stages = [s.strip() for s in a.stages.split(",") if s.strip()]
        if not stages:
            ap.error("--stages must select at least one stage from: " + ",".join(STAGES))
        for s in stages:
            if s not in STAGES:
                ap.error(f"--stages: unknown stage '{s}' (choose from: {','.join(STAGES)})")
    below_normal()
    if a.find:
        found = find_dumps()
        for d, v in found:
            print(f"{d}  ({v['title']} {v['version']})")
        print(f"{len(found)} found")
        return 0
    game = os.path.abspath(a.game or choose_game())
    v = check(game, a.full_check)
    if a.check:
        return 0
    out = os.path.abspath(a.out or default_out())
    work = os.path.abspath(a.work or os.path.join(out, "work"))
    # Resolve existing parents too: a not-yet-created destination can be under a junction or symlink.
    real_game = os.path.normcase(os.path.realpath(game))
    for p in (out, work):
        try:
            # normcase: Windows paths compare without case, so C:\Games\X and c:\games\x\out are inside.
            real_destination = os.path.normcase(os.path.realpath(p))
            inside = os.path.commonpath([real_destination, real_game]) == real_game
        except ValueError:          # different drives
            inside = False
        if inside:
            fail("--out and --work must be outside the game folder.")
    runtime_build = os.path.abspath(a.runtime_build) if a.runtime_build else None
    if a.stages is None and os.name != "nt" and not runtime_build:
        stages = [s for s in stages if s not in WINDOWS_ONLY]
        log(f"{', '.join(WINDOWS_ONLY)}: left out, it builds on Windows only for now (or pass --runtime-build)")
    preflight(stages, work, a.wav, runtime_build)
    log(f"building into {out} (work files in {work})")
    t0 = time.time()
    if "shaders" in stages:
        shaders(game, work, a.jobs, emulate=wave64_emulate(a.wave64_emulate),
                keep_emulated=a.wave64_emulate == "auto")
    if "assets" in stages:
        assets(game, work, a.wav, a.jobs)
    if "runtime" in stages:
        runtime(game, out, v, runtime_build, work=work)
    elif "shaders" in stages and os.path.isfile(os.path.join(out, RUNTIME_FILES[0])):
        package_shader_lookup(work, out)
    if "pipelines" in stages:
        pipelines(work, out, a.jobs)
    log(f"finished in {(time.time() - t0) / 60:.0f} min")
    return 0


if __name__ == "__main__":
    sys.exit(main())
