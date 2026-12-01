"""Check two pending guest frames and ordered, opt-in desktop presentation."""

import argparse
import os
from pathlib import Path
import re
import struct
import subprocess
import tempfile


PIXELS = 64 * 64
FRAME_BYTES = PIXELS * 4
HEADER = struct.Struct("<8sQQ")


def run(command, env):
    result = subprocess.run(
        command, env=env, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
        encoding="utf-8", errors="replace", timeout=50,
    )
    print(result.stdout, end="", flush=True)
    if "Validation Error" in result.stdout or "VUID-" in result.stdout:
        raise ValueError("Vulkan validation reported a diagnostic")
    return result


def match_frames(label, data, colors):
    if len(data) != len(colors) * FRAME_BYTES:
        raise ValueError(f"{label}: expected {len(colors) * FRAME_BYTES} bytes, got {len(data)}")
    for frame, color in enumerate(colors):
        begin = frame * FRAME_BYTES
        actual = data[begin:begin + FRAME_BYTES]
        expected = bytes(color) * PIXELS
        if actual != expected:
            diff = next(i for i, (a, b) in enumerate(zip(actual, expected)) if a != b) // 4
            sample = actual[diff * 4:(diff + 1) * 4]
            raise ValueError(f"{label} frame {frame + 1} pixel ({diff % 64},{diff // 64}): "
                             f"{sample.hex()} vs {bytes(color).hex()}")


def verify_gate(loader, guest, native, directory, env):
    guest_file = directory / "guest.bin"
    native_file = directory / "native.bin"
    result = run([loader, "--run", guest, "--", "--gate", guest_file], env)
    if result.returncode == 77:
        return 77
    result.check_returncode()
    control = run([native, "--gate", native_file, guest_file], env)
    if control.returncode == 77:
        return 77
    control.check_returncode()

    colors = [(255, 0, 0, 255), (0, 255, 255, 255)]
    adapter_luids = []
    for path in (guest_file, native_file):
        data = path.read_bytes()
        if len(data) < HEADER.size:
            raise ValueError(f"{path.name}: incomplete fence/readback header")
        luid, before, after = HEADER.unpack_from(data)
        if not any(luid) or (before, after) != (0, 2):
            raise ValueError(f"{path.name}: adapter LUID {luid.hex()}, fence {before}->{after}")
        adapter_luids.append(luid)
        match_frames(path.name, data[HEADER.size:], colors)
    if adapter_luids[0] != adapter_luids[1]:
        raise ValueError("the guest Vulkan path and native D3D12 used different adapters")
    print("Both submissions returned with fence 0 and completed at fence 2. "
          "All 8192 RGBA8 pixels match native D3D12 and the CPU reference.")
    return 0


def verify_desktop(loader, guest, directory, env):
    for frames in (1, 3, 60):
        path = directory / f"desktop-{frames}.rgba"
        capture_env = dict(env, RECITY_PRESENT_CAPTURE=str(path))
        result = run([loader, "--run", guest, "--", "--present", str(frames), path], capture_env)
        if result.returncode == 77:
            return 77
        result.check_returncode()
        pending = min(frames, 2)
        reuses = frames - pending
        slots = re.search(
            rf"frame slots=2 submitted={frames} before_first_reuse={2 if reuses else 0} "
            rf"slot_reuses={reuses} peak_unretired={pending} drained={pending} "
            rf"reuse_waits=(\d+) final_waits=[01] fence={frames} completed={frames}\b", result.stdout,
        )
        if not slots or int(slots[1]) > reuses:
            raise ValueError(f"unexpected D3D12 slot retirement or fence for {frames} frames")
        retirement = re.search(
            r"DXGI WSI retirement=(present_fences|queue_idle) extension=(\S+) shutdown_present_fences=(\d+)",
            result.stdout,
        )
        if not retirement:
            raise ValueError("missing WSI shutdown diagnostics")
        method, extension, waited = retirement.groups()
        fenced = method == "present_fences"
        if fenced:
            if extension not in ("VK_KHR_swapchain_maintenance1", "VK_EXT_swapchain_maintenance1") or int(waited) < 1:
                raise ValueError(f"incomplete presentation fence retirement: {retirement.group()}")
        elif extension != "none" or int(waited) != 0:
            raise ValueError(f"inconsistent queue-idle fallback: {retirement.group()}")
        for marker in (
            f"DXGI WSI acquire={frames} submit={frames} present={frames} capture={frames}\n",
            f"DXGI WSI queue_waits={frames}\n",
            f"DXGI WSI slots=2 peak_unretired={pending} first_retire_after={pending} "
            f"reuse_retirements={reuses} shutdown_retirements={pending} "
            f"shutdown_idle_calls={int(not fenced)} capture_errors=0\n",
        ):
            if marker not in result.stdout:
                raise ValueError(f"missing WSI counters: {marker.strip()}")
        if env.get("RECITY_VK_VALIDATION") == "1" and "DXGI WSI validation_errors=0" not in result.stdout:
            raise ValueError("WSI validation result missing")
        colors = [(i + 1, 255 * (i % 2), 0, 255) for i in range(frames)]
        match_frames(path.name, path.read_bytes(), colors)
        print(f"{frames}/{frames} swapchain images match the ordered CPU reference.")
    return 0


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("loader")
    parser.add_argument("guest")
    parser.add_argument("native")
    parser.add_argument("--desktop", action="store_true")
    args = parser.parse_args()
    if args.desktop and os.environ.get("RECITY_TEST_DESKTOP_PRESENT") != "1":
        print("Set RECITY_TEST_DESKTOP_PRESENT=1 in an interactive Windows session.")
        return 77

    env = dict(os.environ, RECITY_D3D12="vulkan")
    env.pop("RECITY_PRESENT_CAPTURE", None)
    def verify(temp):
        if args.desktop:
            return verify_desktop(args.loader, args.guest, Path(temp), env)
        return verify_gate(args.loader, args.guest, args.native, Path(temp), env)

    record = env.get("RECITY_TEST_RECORD")
    if record:
        directory = Path(record).resolve()
        directory.mkdir(parents=True, exist_ok=True)
        return verify(tempfile.mkdtemp(prefix="ReCity frame gate ", dir=directory))
    with tempfile.TemporaryDirectory(prefix="ReCity frame gate ") as temp:
        return verify(temp)


if __name__ == "__main__":
    raise SystemExit(main())
