#!/usr/bin/env python3
"""Audit a dumped Digimon World (USA) disc against the decomp expectations.

Modes:
    audit_disk.py <image>            Full audit of a fresh dump (image + disks/us).
    audit_disk.py --write-manifest <image>
                                     Full audit, plus write the per-file sha1
                                     manifest to disks/us.sha1.
    audit_disk.py --verify-manifest  Re-verify disks/us against the manifest
                                     without needing the original image.

The full audit checks that:
  1. Every binary referenced by a config/*.yaml exists in disks/us and
     matches the sha1 pinned in that config.
  2. The ISO-9660 file system of the disc image matches the game's own
     FILE_TABLE (lba, size, name) in src/main/file_table.c.
  3. Asset files in disks/us are structurally valid (TIM/TMD/STR magics,
     overlay headers).

Known FILE_TABLE discrepancies are expected and whitelisted below.
"""

import glob
import hashlib
import os
import re
import struct
import sys

TOP = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
DISK_DIR = os.path.join(TOP, "disks", "us")
MANIFEST = os.path.join(TOP, "disks", "us.sha1")
FILE_TABLE_PATH = os.path.join(TOP, "src", "main", "file_table.c")

SECTOR_SIZE = 2352
USER_DATA_OFFSET = 24

# FILE_TABLE entries that legitimately do not match the ISO-9660 records:
# - STR sizes are XA-mode sizes (2336 bytes/sector, no sync/header), not the
#   2048-byte user data the ISO-9660 directory reports.
# - The main executable is named SLUS_010.32 on the US disc, not PSX.EXE.
# - LBA 0 is the null entry / lead-in area, not a real file.
KNOWN_STR_MISMATCHES = {"ED2.STR", "EDR.STR", "OP1.STR", "OP2.STR"}
KNOWN_NAME_MISMATCHES = {"PSX.EXE": "SLUS_010.32"}
KNOWN_MISSING_FILES = {"NULL"}

# Overlays whose first embedded chunk is a TIM image (their HUD textures)
# instead of the "MWo1" overlay header used by the rest.
TIM_FIRST_OVERLAYS = {"BTL", "STD", "VS"}


def sha1_of(path):
    h = hashlib.sha1()
    with open(path, "rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def check_config_bins():
    print("== config binaries ==")
    ok = True
    for cfg in sorted(glob.glob(os.path.join(TOP, "config", "*.yaml"))):
        text = open(cfg).read()
        expected = re.search(r"^sha1:\s*([0-9a-f]{40})$", text, re.M)
        target = re.search(r"target_path:\s*(\S+)", text)
        if not expected or not target:
            continue
        path = os.path.join(TOP, target.group(1))
        if not os.path.exists(path):
            print(f"MISSING  {target.group(1)}")
            ok = False
            continue
        got = sha1_of(path)
        if got == expected.group(1):
            print(f"OK       {target.group(1)}")
        else:
            print(f"MISMATCH {target.group(1)}: expected {expected.group(1)}, got {got}")
            ok = False
    return ok


def read_sectors(f, lba, count):
    data = b""
    for i in range(count):
        f.seek((lba + i) * SECTOR_SIZE + USER_DATA_OFFSET)
        data += f.read(2048)
    return data


def read_iso_files(image_path):
    """Walk the ISO-9660 directory tree, returning {lba: (path, size)}."""
    with open(image_path, "rb") as f:
        pvd = read_sectors(f, 16, 1)
        if pvd[1:6] != b"CD001":
            raise ValueError("not an ISO-9660 image")
        root = pvd[156:190]
        pending = [(("", struct.unpack("<I", root[2:6])[0],
                     struct.unpack("<I", root[10:14])[0]))]
        files = {}
        while pending:
            prefix, lba, size = pending.pop()
            data = read_sectors(f, lba, (size + 2047) // 2048)[:size]
            off = 0
            while off < len(data):
                rec_len = data[off]
                if rec_len == 0:
                    off = (off // 2048 + 1) * 2048
                    continue
                rec = data[off:off + rec_len]
                if len(rec) < 34:
                    break
                off += rec_len
                name_len = rec[32]
                raw_name = rec[33:33 + name_len]
                if raw_name in (b"\x00", b"\x01"):
                    continue
                name = raw_name.split(b";1")[0].decode("ascii")
                extent = struct.unpack("<I", rec[2:6])[0]
                fsize = struct.unpack("<I", rec[10:14])[0]
                path = f"{prefix}/{name}" if prefix else name
                if rec[25] & 2:
                    pending.append((path, extent, fsize))
                else:
                    files[extent] = (path, fsize)
        return files


def check_file_table(image_path):
    print("\n== FILE_TABLE vs ISO-9660 ==")
    src = open(FILE_TABLE_PATH).read()
    entries = re.findall(
        r"\{\s*(0x[0-9A-Fa-f]+),\s*(0x[0-9A-Fa-f]+),\s*\"([^\"]+)\"\s*\}", src)
    files = read_iso_files(image_path)
    print(f"disc: {len(files)} files, FILE_TABLE: {len(entries)} entries")

    ok = True
    verified = 0
    for lba_text, size_text, name in entries:
        lba, size = int(lba_text, 16), int(size_text, 16)
        hit = files.get(lba)
        if hit is None:
            if name in KNOWN_MISSING_FILES:
                continue
            print(f"MISSING  {name}: nothing at LBA {lba}")
            ok = False
            continue
        path, disc_size = hit
        if disc_size != size:
            if name in KNOWN_STR_MISMATCHES:
                continue
            print(f"SIZE     {name}: disc {disc_size}, table {size}")
            ok = False
            continue
        if os.path.basename(path) != name:
            if KNOWN_NAME_MISMATCHES.get(name) == os.path.basename(path):
                verified += 1
                continue
            print(f"NAME     {name}: disc has {path}")
            ok = False
            continue
        verified += 1
    print(f"verified {verified}/{len(entries)} entries"
          f" (known exceptions: STR XA sizes, PSX.EXE name, NULL entry)")
    return ok


def check_asset_structures():
    """Validate magic bytes of the extracted assets in disks/us."""
    print("\n== asset structures ==")
    ok = True
    counts = {"tim": 0, "tmd": 0, "str": 0, "overlay": 0}

    for root, _, files in os.walk(DISK_DIR):
        for fn in sorted(files):
            path = os.path.join(root, fn)
            rel = os.path.relpath(path, DISK_DIR)
            upper = fn.upper()
            with open(path, "rb") as f:
                head = f.read(16)

            if upper.endswith(".TIM"):
                counts["tim"] += 1
                if head[:4] != b"\x10\x00\x00\x00" or head[5] != 0:
                    print(f"BAD TIM  {rel}")
                    ok = False
            elif upper.endswith(".TMD"):
                counts["tmd"] += 1
                if head[:4] != b"\x41\x00\x00\x00":
                    print(f"BAD TMD  {rel}")
                    ok = False
            elif upper.endswith(".STR"):
                counts["str"] += 1
                if head[:4] != head[4:8]:
                    print(f"BAD STR  {rel}: XA subheader not duplicated")
                    ok = False
            elif re.fullmatch(r"[A-Z0-9]+_REL\.BIN", upper) and "/" not in rel.replace("\\", "/"):
                counts["overlay"] += 1
                name = upper.split("_")[0]
                if name in TIM_FIRST_OVERLAYS:
                    if head[:4] != b"\x10\x00\x00\x00":
                        print(f"BAD REL  {rel}: expected embedded TIM first")
                        ok = False
                else:
                    if head[:4] != b"MWo1" or head[4] > 0x0F:
                        print(f"BAD REL  {rel}: expected MWo1 overlay header")
                        ok = False

    print(f"checked {counts['tim']} TIM, {counts['tmd']} TMD, {counts['str']} STR,"
          f" {counts['overlay']} overlays")
    print("(BTL/STD/VS overlays legitimately start with an embedded TIM;")
    print(" ETCTIM.BIN, STDTIM.BIN and CARD.ALL are TIMs despite their names)")
    return ok


def disk_files():
    """Map of relative file name -> sha1 for everything extracted from the disc."""
    out = {}
    for root, _, files in os.walk(DISK_DIR):
        for fn in files:
            path = os.path.join(root, fn)
            rel = os.path.relpath(path, DISK_DIR).replace("\\", "/")
            out[rel] = sha1_of(path)
    return out


def write_manifest(image_path):
    """Hash every file of the ISO-9660 tree straight from the image."""
    files = read_iso_files(image_path)
    entries = sorted((path, size) for path, size in files.values())
    lines = []
    for path, size in entries:
        rel = path
        dest = os.path.join(DISK_DIR, rel)
        if not os.path.exists(dest):
            print(f"MISSING  {rel} (not extracted)")
            return False
        extracted = os.path.getsize(dest)
        # STR files are extracted as raw XA data: 2336 bytes per 2048-byte
        # user-data sector (subheader + data + EDC/ECC), matching FILE_TABLE.
        if rel.upper().endswith(".STR"):
            expected_size = ((size + 2047) // 2048) * 2336
        else:
            expected_size = size
        if extracted != expected_size:
            print(f"SIZE     {rel}: extracted {extracted}, expected {expected_size}")
            return False
        lines.append(f"{sha1_of(dest)}  {rel}")
    with open(MANIFEST, "w", newline="\n") as f:
        f.write("\n".join(lines) + "\n")
    print(f"wrote {len(lines)} entries to {os.path.relpath(MANIFEST, TOP)}")
    return True


def verify_manifest():
    print(f"== manifest {os.path.relpath(MANIFEST, TOP)} ==")
    if not os.path.exists(MANIFEST):
        print("manifest not found (run --write-manifest once with the image)")
        return False
    expected = {}
    for line in open(MANIFEST):
        line = line.rstrip("\n")
        if line:
            sha1, rel = line.split("  ", 1)
            expected[rel] = sha1
    actual = disk_files()
    # dumpsxiso artifacts that are not disc files
    for rel in ("us.xml", "license_data.dat"):
        actual.pop(rel, None)
    ok = True
    for rel in sorted(set(expected) | set(actual)):
        if rel not in actual:
            print(f"MISSING  {rel}")
            ok = False
        elif rel not in expected:
            print(f"EXTRA    {rel}")
            ok = False
        elif actual[rel] != expected[rel]:
            print(f"CHANGED  {rel}")
            ok = False
    print(f"verified {len(expected)} files against manifest")
    return ok


def main():
    write = "--write-manifest" in sys.argv
    verify = "--verify-manifest" in sys.argv
    args = [a for a in sys.argv[1:] if not a.startswith("--")]

    ok = True
    if verify:
        ok = verify_manifest() and check_asset_structures()
    else:
        if len(args) != 1:
            sys.exit(__doc__)
        image = args[0]
        if not os.path.exists(image):
            sys.exit(f"image not found: {image}")
        ok = check_config_bins()
        ok = check_file_table(image) and ok
        ok = check_asset_structures() and ok
        if write:
            print()
            ok = write_manifest(image) and ok

    print()
    print("AUDIT PASSED" if ok else "AUDIT FAILED")
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
