#!/usr/bin/env python3
"""
Pack Worms World Party Remastered (GOG v1.1.34) retail assets for Android APK bundling:
- Copies required game asset directories: data/, graphics/, FESfx/, defaultSave/, langset/, language/
- Excludes desktop tools/binaries (w2.exe, Landgen.exe, wwpeditor.exe, BankEditor.exe,
  language_setup.*, MissionEditor/, __support/, *.dll, *.bpl, goggame-*, webcache.zip)
- Converts large uncompressed WAV files (>= 128 KB, e.g. data/Streams/*.wav, Speech/*.wav)
  to 100% bit-exact lossless FLAC (-compression_level 8) when ffmpeg is present,
  preserving 100% original audio quality while shrinking the APK by ~200+ MB.
- Copies BOTH generated/exe/image.bin -> <out>/exe/image.bin AND
  generated/landgen/image.bin -> <out>/landgen/image.bin
- Generates <out>/dir_index.txt for O(1) zero-extraction AAssetManager VFS lookup.
"""
import argparse
import concurrent.futures
import os
import shutil
import subprocess
import sys
from pathlib import Path

KEEP_TOP_DIRS = {
    "data",
    "graphics",
    "fesfx",
    "defaultsave",
    "langset",
    "language",
}


def should_keep_top_dir(name: str) -> bool:
    return name.lower() in KEEP_TOP_DIRS


def convert_wav_to_flac(task):
    src, dst = task
    dst.parent.mkdir(parents=True, exist_ok=True)
    cmd = [
        "ffmpeg", "-y", "-v", "error",
        "-i", str(src),
        "-c:a", "flac", "-compression_level", "8",
        str(dst),
    ]
    res = subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
    if res.returncode != 0 or not dst.exists() or dst.stat().st_size == 0:
        if dst.exists():
            dst.unlink()
        wav_dst = dst.with_suffix(".wav")
        shutil.copy2(src, wav_dst)
        return (src.stat().st_size, wav_dst.stat().st_size, False)
    return (src.stat().st_size, dst.stat().st_size, True)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("game_dir", type=Path, help="Path to unpacked Worms World Party Remastered directory")
    ap.add_argument("out_dir", type=Path, help="Output Android assets/wwp directory")
    ap.add_argument("--image-bin", type=Path, required=True, help="Path to generated/exe/image.bin")
    ap.add_argument("--landgen-bin", type=Path, required=True, help="Path to generated/landgen/image.bin")
    ap.add_argument("--no-flac", action="store_true", help="Copy WAVs unmodified instead of lossless FLAC")
    ap.add_argument("--min-wav-kb", type=int, default=128, help="Only convert WAVs >= this size in KB to FLAC")
    ap.add_argument("--jobs", type=int, default=os.cpu_count() or 4)
    args = ap.parse_args()

    game_dir = args.game_dir.resolve()
    out_dir = args.out_dir.resolve()
    assets_root = out_dir / "assets"
    exe_out = out_dir / "exe" / "image.bin"
    lg_out = out_dir / "landgen" / "image.bin"

    if out_dir.exists():
        shutil.rmtree(out_dir)
    assets_root.mkdir(parents=True, exist_ok=True)
    exe_out.parent.mkdir(parents=True, exist_ok=True)
    lg_out.parent.mkdir(parents=True, exist_ok=True)
    shutil.copy2(args.image_bin, exe_out)
    shutil.copy2(args.landgen_bin, lg_out)

    has_ffmpeg = (not args.no_flac) and (shutil.which("ffmpeg") is not None)
    if not args.no_flac and not has_ffmpeg:
        print("[pack_android_assets] WARNING: ffmpeg not found; copying WAVs raw", file=sys.stderr)

    flac_tasks = []
    copied_files = 0
    copied_bytes = 0
    min_wav_bytes = args.min_wav_kb * 1024

    for root, dirs, files in os.walk(game_dir):
        rel_dir = Path(root).relative_to(game_dir)
        if str(rel_dir) == ".":
            dirs[:] = [d for d in dirs if should_keep_top_dir(d)]
            # Skip desktop binaries/installers at the root directory
            continue

        dst_dir = assets_root / rel_dir
        dst_dir.mkdir(parents=True, exist_ok=True)

        is_fesfx = rel_dir.parts and rel_dir.parts[0].lower() == "fesfx"
        for fname in files:
            low = fname.lower()
            if low.endswith((".exe", ".dll", ".bpl")):
                continue
            src = Path(root) / fname
            sz = src.stat().st_size
            if has_ffmpeg and low.endswith(".wav") and sz >= min_wav_bytes and not is_fesfx:
                dst = dst_dir / (fname[:-4] + ".flac")
                flac_tasks.append((src, dst))
            else:
                dst = dst_dir / fname
                shutil.copy2(src, dst)
                copied_files += 1
                copied_bytes += sz

    flac_orig = 0
    flac_new = 0
    flac_ok = 0
    if flac_tasks:
        print(f"[pack_android_assets] Converting {len(flac_tasks)} WAV files to 100% lossless FLAC ({args.jobs} threads)...")
        with concurrent.futures.ThreadPoolExecutor(max_workers=args.jobs) as ex:
            for orig_sz, new_sz, ok in ex.map(convert_wav_to_flac, flac_tasks):
                flac_orig += orig_sz
                flac_new += new_sz
                if ok:
                    flac_ok += 1

    # Generate dir_index.txt
    lines = []
    total_entries = 0
    for root, dirs, files in os.walk(assets_root):
        dirs.sort(key=str.lower)
        files.sort(key=str.lower)
        rel_dir = Path(root).relative_to(assets_root)
        parent_str = "" if str(rel_dir) == "." else rel_dir.as_posix()
        for d in dirs:
            lines.append(f"D\t{parent_str}\t{d}")
            total_entries += 1
        for f in files:
            sz = (Path(root) / f).stat().st_size
            lines.append(f"F\t{parent_str}\t{f}\t{sz}")
            total_entries += 1

    (out_dir / "dir_index.txt").write_text("\n".join(lines) + "\n", encoding="utf-8")
    print(f"[pack_android_assets] Done: {copied_files} raw files ({copied_bytes/1e6:.1f} MB), "
          f"{flac_ok}/{len(flac_tasks)} lossless FLAC ({flac_orig/1e6:.1f} MB -> {flac_new/1e6:.1f} MB), "
          f"{total_entries} dir_index entries.")


if __name__ == "__main__":
    main()
