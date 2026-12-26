#!/usr/bin/env python3
"""Worms World Party Remastered (GOG v1.1.34, PE32) dual-binary static lifter.

Lifts both:
  1. w2.exe      -> generated/exe/      (prefix="wwp", fn_prefix="")
  2. Landgen.exe -> generated/landgen/  (prefix="lg",  fn_prefix="lg_")
"""
from __future__ import annotations

import argparse
import hashlib
import struct
import sys
from pathlib import Path

TOOLS_DIR = Path(__file__).resolve().parent
sys.path.insert(0, str(TOOLS_DIR))

import pefile
from lift import lift_module

W2_EXE_NAME = "w2.exe"
W2_EXE_SHA256 = "af3468538afc6571710fdeff37f07e37ed169a421c98e06c2b4f230ce743292f"
W2_NUM_TUS = 20

LANDGEN_EXE_NAME = "Landgen.exe"
LANDGEN_EXE_SHA256 = "aae9dddc15d16ab27010b6af54e8649f65d26a6d7c0e1e0ed907353095a5ed0e"
LANDGEN_NUM_TUS = 2

# Extra entry points discovered dynamically (e.g., C++ CRT atexit thunks)
WWP_EXTRA_ENTRIES: set[int] = set()
WWP_ATEXIT_VA = 0x00797944

# Runtime hooks intercepted by runtime/wwp_hooks.c (recomp_cheat_hook)
WWP_HOOK_VAS: set[int] = {
    0x004310B0,  # Esc Pause Menu & Confirm Popup renderer (Hide Cursor)
    0x00438A40,  # CGameNet::Tick (real-time LAN flush: clamp dial-up flush_countdown to 0)
    0x00446F30,  # Weapon Panel pointer cursor sprite draw (Hide Cursor)
    0x00454F10,  # Camera manager tick (capture active_cam_mgr)
    0x004582C0,  # Turn / Weapon Panel manager tick (capture active_turn_mgr)
    0x00493AB0,  # CLandGen::PlotBridge (guard NULL bridge_left/mid/right when places==0)
    0x00493F10,  # CLandGen::PlaceBridges (guard NULL bridge sprites when places==0)
    0x004A3980,  # NetworkSession::Init (sanitize NULL Host peer_sockets[])
    0x004A3C10,  # NetworkSession::ClosePeerSocket (NULL socket guard)
    0x004A3CA0,  # NetworkSession::GetPeerQueueUsage (NULL socket guard)
    0x004A3D20,  # NetworkSession::SendBlock (NULL socket guard)
    0x004A4670,  # NetworkSession::HostTick (NULL Host peer_sockets[] guard)
    0x004A4860,  # NetworkSession::Tick (Client peer_sockets[0] NULL guard)
    0x004D7910,  # Guard [0x00a49dd4] callback slot if zero
    0x005D8E60,  # CPalette::Load (avoid uncaught CFileException on missing optional palettes)
}


def _collect_atexit_thunks(pe: pefile.PE, atexit_va: int) -> set[int]:
    """Discover all MSVC CRT dynamic atexit destructor thunks (`push imm32; ...; call _atexit`)."""
    img = pe.OPTIONAL_HEADER.ImageBase
    sec = next((s for s in pe.sections if s.Name.startswith(b".text")), None)
    if sec is None:
        return set()
    tva0 = sec.VirtualAddress + img
    data = pe.__data__[sec.PointerToRawData : sec.PointerToRawData + sec.SizeOfRawData]
    tsize = len(data)
    valid_starts = {0x55, 0x56, 0x57, 0x53, 0x51, 0x68, 0xB9, 0xC7, 0xE9, 0x83, 0x8B, 0xA1, 0x33, 0xC6, 0x80}
    thunks: set[int] = set()
    for i in range(5, tsize - 5):
        if data[i] == 0xE8:
            rel = struct.unpack_from("<i", data, i + 1)[0]
            if (tva0 + i + 5 + rel) == atexit_va:
                for back in range(5, min(64, i + 1)):
                    if data[i - back] == 0x68:
                        fn = struct.unpack_from("<I", data, i - back + 1)[0]
                        if tva0 <= fn < tva0 + tsize and data[fn - tva0] in valid_starts:
                            thunks.add(fn)
                            break
    return thunks


def _find_case_insensitive(directory: Path, target: str) -> Path:
    exact = directory / target
    if exact.is_file():
        return exact
    low = target.lower()
    for p in directory.iterdir():
        if p.is_file() and p.name.lower() == low:
            return p
    raise FileNotFoundError(f"Expected {target} in {directory}")


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument(
        "gamefiles",
        type=Path,
        help="Directory containing w2.exe, Landgen.exe, data/, and graphics/",
    )
    parser.add_argument("-o", "--out", type=Path, required=True, help="Output directory for generated C")
    args = parser.parse_args()

    w2_path = _find_case_insensitive(args.gamefiles, W2_EXE_NAME)
    lg_path = _find_case_insensitive(args.gamefiles, LANDGEN_EXE_NAME)

    w2_digest = hashlib.sha256(w2_path.read_bytes()).hexdigest()
    if w2_digest != W2_EXE_SHA256:
        raise ValueError(f"Unexpected w2.exe SHA-256: {w2_digest} (expected {W2_EXE_SHA256})")

    lg_digest = hashlib.sha256(lg_path.read_bytes()).hexdigest()
    if lg_digest != LANDGEN_EXE_SHA256:
        raise ValueError(f"Unexpected Landgen.exe SHA-256: {lg_digest} (expected {LANDGEN_EXE_SHA256})")

    args.out.mkdir(parents=True, exist_ok=True)

    w2_pe = pefile.PE(str(w2_path))
    w2_extra = set(WWP_EXTRA_ENTRIES) | _collect_atexit_thunks(w2_pe, WWP_ATEXIT_VA)
    w2_res = lift_module(
        w2_pe,
        "exe",
        args.out / "exe",
        w2_extra,
        {},
        W2_NUM_TUS,
        prefix="wwp",
        fn_prefix="",
        static_setjmp_va=0,
        static_longjmp_va=0,
        hook_vas=WWP_HOOK_VAS,
    )

    lg_pe = pefile.PE(str(lg_path))
    lg_res = lift_module(
        lg_pe,
        "landgen",
        args.out / "landgen",
        set(),
        {},
        LANDGEN_NUM_TUS,
        prefix="lg",
        fn_prefix="lg_",
        static_setjmp_va=0,
        static_longjmp_va=0,
        hook_vas=None,
    )

    header = [
        "#pragma once",
        f"#define WWP_EXE_IMAGE_BASE 0x{w2_res['image_base']:08x}u",
        f"#define WWP_EXE_IMAGE_SIZE 0x{w2_res['image_size']:08x}u",
        f"#define WWP_EXE_ENTRY {w2_res['oep']}u",
        f"#define WWP_LANDGEN_IMAGE_BASE 0x{lg_res['image_base']:08x}u",
        f"#define WWP_LANDGEN_IMAGE_SIZE 0x{lg_res['image_size']:08x}u",
        f"#define WWP_LANDGEN_ENTRY {lg_res['oep']}u",
    ]
    (args.out / "wwp_images.h").write_text("\n".join(header) + "\n", encoding="utf-8")
    print(
        f"wwp exe:     {w2_res['functions']} functions, {w2_res['emitted_instructions']} instructions, "
        f"{sum(w2_res['simd_emitted'].values())} vector operations",
        flush=True,
    )
    print(
        f"wwp landgen: {lg_res['functions']} functions, {lg_res['emitted_instructions']} instructions, "
        f"{sum(lg_res['simd_emitted'].values())} vector operations",
        flush=True,
    )


if __name__ == "__main__":
    main()
