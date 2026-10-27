# Digimon World decomp

A work in progress decompilation of Digimon World for PS1.

## Dependencies

Install the following packages:
```
binutils-mipsel-linux-gnu gcc-mipsel-linux-gnu git make python3 python3-venv unzip wget
```

Install Python dependencies:
```
python3 -m venv .venv
. .venv/bin/activate
pip3 install -r requirements.txt
```

Download tools:
```
tools/dl_deps.sh
```

Download CodeWarrior for PlayStation Release 4 and copy cc_mips.dll to bin/cc_mips/cc_mips_40.dll.

## Build

```
# Update submodules
git submodule update --init --recursive

# Dump original PSX Digimon World (USA) ISO
bin/mkpsxiso-2.20-Linux/bin/dumpsxiso -x disks/us -s disks/us/us.xml "/path/to/Digimon World (USA).bin"

# (Windows) use the win64 build instead
bin/mkpsxiso-2.20-win64/mkpsxiso-2.20-win64/dumpsxiso.exe -x disks/us -s disks/us/us.xml "/path/to/Digimon World (USA).bin"

# Verify the dump against config sha1s, the game's FILE_TABLE, and asset
# structures; also writes disks/us.sha1 (per-file checksum manifest)
python3 tools/audit_disk.py --write-manifest "/path/to/Digimon World (USA).bin"

# Later, re-verify the extracted dump without the original image
python3 tools/audit_disk.py --verify-manifest

# Disassemble original binaries
make -j$(nproc) regenerate

# (Optional) Create file local.mk to override defaults
MWCCWRAP := /path/to/mwccwrap.exe
MWCCWRAP_FLAGS := -dll "/path/to/cc_mips.dll"
METROWRAP := /path/to/mw
METROWRAP_FLAGS := --use-wibo --wibo-path /path/to/wibo
TOOLCHAIN := /path/to/mipsel-linux-gnu-

# Build new binaries
make -j$(nproc)

# Compare original vs new binaries
make compare

# Generate objdiff config
make objdiff
```

## Port (PC now, Dreamcast later)

A non-matching port build lives in [`port/`](port/README.md). It
reimplements the PsyQ SDK on top of a small platform layer and runs the
game natively; Windows and Linux (32-bit, SDL2) work today, and the
Dreamcast backend is planned next. See [`port/README.md`](port/README.md)
for build instructions, status, and known issues.

```sh
make -C port PLATFORM=pc        # Windows: mingw32-make -C port PLATFORM=pc
./build/port-pc/dw              # from the repo root (finds disks/us)
```

The matching build is unaffected: game sources only change behind
`#ifdef DW_PORT`.

## Links

Symbols and reverse engineering is based on work by SydMontague:  
https://github.com/SydMontague/DW1-SydPatches  
https://github.com/SydMontague/DW1-Code
