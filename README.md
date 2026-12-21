# sectorscrub

`sectorscrub` images a failing disk first, then writes and read-verifies every sector. It is a standalone C++20 command-line tool. Temperatures are reported in Fahrenheit.

Typical use: a data disk with SMART Current Pending Sectors (attribute C5), for example a 4 TB WD Purple. Store the rescue image on other healthy drives, verify it, then scrub the sick disk.

## Safety

- `image` opens the source read-only.
- `scrub` always requires a verified backup: `--image` or `--manifest`, plus `--map`.
- Before `scrub` writes, the tool checks that every backup file lives on a different physical disk from `--target`, that the manifest size (and serial, for physical disks) matches the target, that the map has no unfinished sectors, and that every chunk SHA-256 matches the manifest.
- Bad sectors in the map block `scrub` unless `--allow-partial-image` is passed.
- `scrub` and `restore` refuse to run unless `--i-understand-this-erases-target` and `--confirm-serial` match the target serial.
- The OS/boot disk is refused for writes (`C:` / the system physical drive on Windows, the disk that holds `/` on Linux).
- SSD and NVMe targets are refused for `scrub` unless `--allow-ssd` is passed.
- On Windows, volumes on the target disk are locked and dismounted before raw writes.

Do not write the only copy of recovered data. Keep the image, parts, manifest, and map on different healthy disks.

## Build

### Windows (MSVC)

```
cmake -S . -B build -G "Visual Studio 17 2022" -A x64
cmake --build build --config Release
```

The binary is `build\Release\sectorscrub.exe`. The MSVC build uses the static runtime (`/MT`).

### Windows (MinGW-w64)

```
cmake -S . -B build -G "MinGW Makefiles" -DCMAKE_BUILD_TYPE=Release
cmake --build build
```

### Cross-compile from Linux

```
cmake -S . -B build-win -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_TOOLCHAIN_FILE=cmake/mingw-w64-x86_64.cmake
cmake --build build-win
```

The toolchain links `-static -static-libgcc -static-libstdc++`. The result is `build-win/sectorscrub.exe`.

### Linux (tests)

```
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build
ctest --test-dir build --output-on-failure
```

`sectorscrub_tests` uses an in-memory disk that injects read errors, slow reads, pending sectors, dead sectors, and verify mismatches. It also covers container compression, spanning, hash verification, hardware profiles, and bounded container memory.

## Windows usage

Open an elevated Command Prompt. Run `list` and note the physical drive index and serial. Do not select the disk marked `boot/os: yes`.

```
sectorscrub list
```

`--profile auto` is the default. At startup the tool prints the detected bus, media type, CPU count, RAM, SMART temperature in F, and the balanced chunk, skip, timeout, pacing, and compression-thread values. Compression uses at most two worker threads. Any of those values can be overridden with the matching flag. Use `--profile manual` to keep the built-in defaults unless a flag is set.

`list` enumerates physical drives that are actually present and gives each probe a short timeout, so a missing letter or a stuck device does not stall the command.

### Phase 1 — image

A single `.img` path still writes a raw image and a sidecar `.img.manifest.json`. Use a directory, `--compress`, `--split-gb`, or `--format container` to write a `.ssimg` container.

Compressed multi-drive example for a 4 TB disk, with parts spread across two spare drives:

```
sectorscrub image --src \\.\PhysicalDrive1 --dst E:\wd-rescue,F:\wd-rescue --map E:\wd-rescue\wd.map --format container --compress auto --split-gb 900 --reserve-gb 5 --log E:\wd-rescue\image.log
```

The container stores all-zero chunks as metadata only. `--compress auto` compresses a chunk when a quick check says it will shrink, otherwise it stores the chunk raw. `--split-gb` starts a new numbered part after the given size. `--reserve-gb` keeps that much free space on every destination volume and spills to the next `--dst` path when a volume fills. The manifest records a SHA-256 for every chunk and for the full recovered data.

Imaging keeps a bounded RAM buffer so the source disk can keep reading while compressed chunks are written to the destination. `--buffer-mb auto` is the default: the tool uses about 25% of currently available RAM, leaves at least 4 GiB free for the OS (or 35% of total RAM on smaller machines), and clamps the buffer to 128–12288 MiB. `--buffer-mb N` sets an explicit cap. Completed container chunks are written and released immediately, so memory stays flat across a multi-terabyte disk. The chosen buffer size is printed at startup.

Raw image example:

```
sectorscrub image --src \\.\PhysicalDrive1 --dst E:\wd-purple-4tb.img --map E:\wd-purple-4tb.map --chunk-kb 1024 --slow-ms 2500 --skip-kb 4096 --log E:\wd-purple-4tb-image.log
```

Sweep reads large chunks. A read error or a read slower than `--slow-ms` marks the failed range `non-trimmed`, skips ahead, and continues so healthy areas are copied first. Trim then narrows each `non-trimmed` range from both ends. Scrape retries remaining sectors (`--max-retries`, `--retry-delay-ms`). `--no-scrape` stops after trim.

Ctrl+C writes the mapfile and exits. Re-run the same command to resume.

Map states: `untried` (`?`), `non-trimmed` (`*`), `non-scraped` (`/`), `bad` (`-`), `finished` (`+`).

### Phase 2 — scrub

This erases the target. Confirm the serial printed by `list`. Point `--image` at the raw `.img` or the container prefix, and `--map` at the completed mapfile.

```
sectorscrub scrub --target \\.\PhysicalDrive1 --confirm-serial WD-WCC4E1234567 --i-understand-this-erases-target --image E:\wd-rescue\wd --manifest E:\wd-rescue\wd.manifest.json --map E:\wd-rescue\wd.map --patterns zero,alt,zero --max-temp-f 118 --resume-temp-f 110 --log E:\wd-rescue\scrub.log --scrubmap E:\wd-rescue\wd.scrubmap
```

Raw backup:

```
sectorscrub scrub --target \\.\PhysicalDrive1 --confirm-serial WD-WCC4E1234567 --i-understand-this-erases-target --image E:\wd-purple-4tb.img --map E:\wd-purple-4tb.map --patterns zero,alt,zero
```

I/O is sequential and unbuffered. Optional `--max-mbps` and `--pace-ms` limit load. If chunk latency spikes or temperature trends toward `--max-temp-f`, the run adds a short rest between chunks. SMART is polled every `--smart-interval-sec` (default 60). If temperature exceeds `--max-temp-f` (default 118 F), the run pauses until the drive is at or below `--resume-temp-f` (default 110 F).

Patterns: `zero`, `ones`, `alt` (0xAA/0x55), `prng`, or a comma-separated list.

`--verify-mode immediate` writes, flushes, then read-verifies each chunk. `--verify-mode full-pass` writes the whole disk, flushes, drops cache, then read-verifies the whole disk. If `--verify-mode` is omitted, disks larger than 256 MiB use `full-pass`.

A failed chunk is retried one sector at a time. Failed and recovered LBAs are appended to `--log`. Progress is stored in the `.scrubmap` file. The report lists sectors written and verified, write/read/mismatch errors, recovered LBAs, SMART 05/C5/C6, and peak temperature in F.

### Phase 3 — restore (optional)

Restore verifies the manifest hashes, then writes either a raw `.img` or a compressed/split container back to the target.

```
sectorscrub restore --src E:\wd-rescue\wd --manifest E:\wd-rescue\wd.manifest.json --target \\.\PhysicalDrive1 --confirm-serial WD-WCC4E1234567 --i-understand-this-erases-target --log E:\wd-rescue\restore.log
```

```
sectorscrub restore --src E:\wd-purple-4tb.img --target \\.\PhysicalDrive1 --confirm-serial WD-WCC4E1234567 --i-understand-this-erases-target
```

### Combined run

```
sectorscrub rescue-and-scrub --src \\.\PhysicalDrive1 --dst E:\wd-rescue,F:\wd-rescue --map E:\wd-rescue\wd.map --format container --compress auto --confirm-serial WD-WCC4E1234567 --i-understand-this-erases-target --restore
```

Phases run in order: image, scrub, then restore if `--restore` is set. A failed phase stops the sequence. Scrub automatically requires the image and map produced in phase 1.

## File targets (testing)

```
sectorscrub image --src disk.bin --dst disk.img --map disk.map
sectorscrub scrub --target copy.bin --allow-file-target --confirm-serial FILE:/absolute/path/copy.bin --i-understand-this-erases-target --image disk.img --map disk.map --verify-mode immediate
```

File serials are reported as `FILE:` plus the absolute path. Keep the backup image separate from the file being scrubbed.

## SMART

Temperature and attributes 05, C5, and C6 are read from `smartctl -j` when `smartctl` is on `PATH`. Otherwise the tool tries ATA SMART via OS ioctls. If neither source works, status shows `temp n/a`.
