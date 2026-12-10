# UniXNU-r11 — OPPO R11 (CPH1707 / 16051, SDM660)

Device repository for the OPPO R11 running UniXNU. Everything board-specific is
here; the UEFI platform is the sibling [`uefi-r11`](../uefi-r11) tree.

| Item | Value |
| --- | --- |
| SoC | Qualcomm SDM660 + PM660 / PM660L (8 cores, 2 clusters, Adreno 512) |
| Model | CPH1707, firmware model id 16051 |
| Display | Samsung S6E3FA3 AMOLED, 1080x1920, command mode, single DSI |
| Touch | Synaptics S3508, I2C1 `0x0C175000`, address `0x20` |
| Storage | eMMC 5.1, 69 partitions, no A/B, `userdata` is a grow partition |
| UEFI FD | `0x9FC00000` + `0x300000` (the window the stock XBL reserves for `UEFI FD`) |
| OS profile | iOS 16.5 / 20F66, spoofed as iPhone10,3 |

## Where the numbers come from

Nothing in this repository is a guess about the hardware. `scripts/extract-inputs.py`
reads the device's own OFP package and writes `inputs/`:

| File | Content | Consumer |
| --- | --- | --- |
| `inputs/r11-stock.dtb` | the 16051 device tree appended to the stock `boot.img` | firmware DTB for `unixnu bootimg` |
| `inputs/r11-stock.dts` | readable dump of the same tree (peripheral addresses, panel node with 79 properties, reserved memory) | `dts/`, `uefi-r11` |
| `inputs/hw.json` | memory, CPUs, reserved memory, peripherals, I2C map, panel identity, boot image geometry | `board.toml`, `dts/` |
| `inputs/partitions.json` | GPT of both LUNs (`boot` 64 MiB, `userdata` grow) | `board.toml [userdata]` |

```sh
python3 scripts/extract-inputs.py --ofp ../ofp_extracted
```

Two values are not in the OFP and are marked as such in `board.toml`:

* **DRAM size.** The stock tree zeroes `/memory` because ABL patches it from
  SMEM. `0xFE4C0000` (3.98 GiB) is the measured 4 GiB layout; read the real
  value on the device and update `dts/r11.dts`, `[payload] dram_size` and
  `[payload.adt] owned_memory_size` together.
* **`userdata` end.** It is a grow partition, so its end depends on the eMMC
  capacity. The committed value is the 64 GiB mapping.

## Build

Prerequisites: Python 3.11+, Xcode command line tools, `dtc`, `mtools`,
`llvm` (`llvm-objcopy`, `llvm-nm`), and the UniXNU checkout with its submodules.

```sh
cd ../UniXNU
git submodule update --init --recursive          # components, kits, DarwinBoot

# 1. UEFI platform: Mu-Silicium checkout + r11Pkg + vendor DXE binaries
../uefi-r11/scripts/prepare-base.sh              # writes ../uefi-r11-base and ../Mu_Basecore

# 2. Configuration and sources
./unixnu defconfig r11_defconfig -D ../UniXNU-r11
./unixnu fetch -D ../UniXNU-r11

# 3. Firmware volume (must be exactly 0x300000 bytes)
./unixnu build firmware -D ../UniXNU-r11 --uefi ../uefi-r11-base --edk2 ../Mu_Basecore

# 4. Kernel, payload, boot image
./unixnu build kernel -D ../UniXNU-r11
./unixnu build payload -D ../UniXNU-r11 --unique-chip-id <hex> --trust-cache <bundle>
./unixnu bootimg -D ../UniXNU-r11 --uefi ../uefi-r11-base \
  --dtb ../uefi-r11-base/Platforms/OPPO/r11Pkg/DeviceTree/r11.dtb

# 5. Boot without touching flash (boot is only 64 MiB, the payload is 192 MiB)
fastboot boot out/r11/ios-16.5-20F66/r11/boot/boot.img
```

`../build-r11.sh` runs the same sequence: `inputs`, `base`, `config`, `kernel`,
`payload`, `firmware`, `bootimg`, or `all` for the host-runnable part.

### Host split: what this machine can and cannot build

| Step | Host requirement | macOS 12 / Xcode 14.2 |
| --- | --- | --- |
| `defconfig`, `fetch`, `tree` | Python 3.11+ | ok |
| `build firmware` | `lld-link` (llvm@15 here) | ok, FD is exactly `0x300000` |
| `bootimg` | `llvm-objcopy`, `llvm-nm` | ok |
| `build kernel` | Apple clang, plus `scripts/xnu-clang` | builds and prelinks: 15.5 MB `mach.development.bcm2837`, 53.8 MB `kernel.macho` |

`xnu-10063` expects Xcode 15's compiler, but the three arguments it chokes on
here are all rewritable. `scripts/xnu-clang` (and its `xnu-clang++` symlink) drop
`-mach_msg2` — which the host's `migcom` forwards to the compiler — and supply the
gate Xcode 14 needs for `-ftrivial-auto-var-init=zero`. Two board patches fix
compile-time assertions that only a newer clang folds. What is left is a version
mismatch between the host's `iig` and `iokit/DriverKit/IORPC.h`. See
`docs/host-toolchain.md` for the evidence and both ways out.

### Firmware log

The board has no exposed UART, so the firmware keeps a 1 MiB in-memory log at
`0x9D300000` and ships `AdvancedLogDxe`, which exports it as QR codes under
**Tools → Advanced Logger**. Recording works today; reading it back needs a
payload, and a payload needs the kernel. `docs/firmware-log.md` has the details
and the rollback image path.

### Building the kernel on a GitHub macOS runner

The project's `macOS build` workflow (`.github/workflows/macos.yml` in the
UniXNU checkout) runs the kernel step on `macos-26` with Xcode 26.6:

```sh
git remote add origin git@github.com:<owner>/UniXNU-r11.git
git push -u origin main
# then, in the UniXNU fork's Actions tab: "macOS build"
#   device_repository = <owner>/UniXNU-r11
#   device_ref        = main
#   defconfig         = r11_defconfig
#   steps             = kernel
```

Add the `UNIXNU_UNIQUE_CHIP_ID` secret before using `steps=kernel payload`: this
board sets `[payload.adt] unique_chip_id = "required"`.

## State

Board inputs, firmware integration and boot image assembly are in place. The
kernel-side storage, display, input and power drivers are not written; see
`porting.toml` for the per-area status, limits and next action.

| Stage | Status |
| --- | --- |
| Hardware inputs from the OFP package | done (`inputs/`) |
| Format 2 board configuration, DTS, defconfig | done; `defconfig` resolves all four layers |
| UEFI platform package, FD layout, BootShim | builds here; boots on hardware (`fastboot boot`) |
| Firmware log (`Advanced Logger` + QR exporter) | builds and ships in the FD; readable once a payload exists |
| Vendor SDM660 DXE set | reused from a sibling UEFI device, profiles not R11-specific |
| Display | simple framebuffer over the stock splash buffer; no MDSS/DSI driver |
| Storage / input / power | no XNU driver (UEFI side works through vendor drivers) |
| Kernel | builds and prelinks on this host; `build/xnu/.../mach.development.bcm2837` 15.5 MB, `kernel/kernel.macho` 53.8 MB |
| Payload / boot image | payload 192 MiB holding `kernel.macho` and its ADT; `boot.img` 202,670,080 bytes carries it as the ramdisk (`fastboot boot` only) |

### Bring-up checkpoint — 2026-11-16

The eMMC warm handoff now reaches the block layer:

- UEFI passive handoff reads LBA1 and returns `EFI PART`; the same state was
  used to read LBA2 (`R11|stage=passive|...|el=2|ne=72|es=128|l2=Success`).
- The XNU panel reaches `qcom_emmc_init`, selects `userdata`, and reports
  `part=0x70000/... ok=1` plus the GPT partition names.
- The iOS 16.5 OS DMG was converted to a raw APFS container (5.2 GiB) and
  written to `userdata` with a sparse fastboot image. A raw 5.2 GiB image cannot
  be sent directly because the bootloader's `max-download-size` is 512 MiB.
- Root now mounts, but process 1 still fails with
  `exec /sbin/launchd: errno 8 (ENOEXEC)`. `launchd` is a valid arm64 Mach-O;
  decompressing it and `dyld` does not change the result. The next check is the
  XNU code-signing/AMFI path, not another rootfs rewrite.

Temporary bring-up patches currently in `patches/xnu/series`:
`zzz-emmc-gptread`, `zzz-emmc-gptvals`, `zzz-emmc-partrow`,
`zzz-emmc-partstatus`, `zzz-emmc-rootforce`, `zzz-emmc-rootauth`,
`zzz-emmc-rootauth2`. The minimal panel is enabled by
`r11-panel-minimal=1` in `board.toml`; it keeps the title/time/eMMC rows,
the partition row, and the kernel console.

The modified TWRP boot image and the APFS/rootfs staging files live in the
sibling work tree `../twrp-work` and are intentionally not committed here.

### Standard userdata / SHNGROOT test — 2026-11-16

`./unixnu build userdata` produced the standard 7.78 GiB image (SHNGROOT
manifest, OS at `0x100000`, SystemOS at `0x14fa00000`). The eMMC driver now
detects `SHNGROOT` at the userdata start and advances the root window by
`0x100000`; on hardware the panel reported:

```text
part=70800/111196127 ok=1 gpt=72@2
Process exits: total=1 nonzero-status-or-reason=0
p1 init status=0 sig=0 exit=0
```

`launchd` therefore executes from the standard OS APFS window and no longer
fails with `ENOEXEC`. The remaining Stage 7 gap is the Data volume: the current
kernel has `CONFIG_XNU_NATIVE_RAM_BLOCK=n` and
`CONFIG_XNU_OWNER_DATA_MOUNT=n`, so `launchd` still exits because
`/private/var` is not backed by the Data seed. `panic_screen=false` is
temporary while `ld.lld` is unavailable; it only skips re-running the entry
probe, not the existing panic screen in `kernel.macho`.

Boot image: `boot-control/boot-r11-xnu-shngroot.img`
(`sha256 413f1a758146c0cbd97ede978eb966be44e6e5fe94880aa564273efac74f09e3`),
kernel `396e7e5f…`.

### APFS Data volume mount breakthrough — 2026-12-09 (`diag125`)

The full IOKit storage and APFS container stack is now working on hardware, and
the APFS Data volume mounts read-write onto `/private/var`:

- **IOKit ABI & eMMC block path**: Fixed `IOService`/`IOMedia` vtable mismatches
  (header ordering `-idirafter` for macOS kernel headers + iOS `IOStorage.h`
  overlay in `drivers/storage-abi/`), eliminated publish re-entrancy and SDHCI
  lock contention (`qcom_emmc_read_blocks_locked`), and stabilized PIO reads
  with CMD+DAT reset and retry (`NXSB` verified at `0xa70822`, synthesizing
  `/dev/disk2s1` `SydneyF20F66.D` via `AppleAPFSContainerScheme` →
  `AppleAPFSContainer`).
- **Writable RAM-backed APFS Data volume**: Added a second, writable
  `WayneBlockDevice` instance (`r11_publish_ram_data`) backed by the DarwinBoot
  4 MiB Data seed (`/chosen/memory-map/RAMDisk`), which synthesizes `/dev/disk3s1`
  (`Data`, UUID `9AFDD6E6...`) and mounts read-write on `/private/var` on the
  first `mount(2)` call.

Hardware panel evidence (`diag125`, `f029.7.jpg`):

```text
time=87s idle=0s IRQ=19530898 monitor=28 lost=1943575 root=0 procs=2 free=749888
emmc d1=4546492050415254 sig=EFI PART part=a70822/111196093 ok=1 gpt=7202
part mnt /dev/disk3s1(Data/9AFDD6E6) e1=0 e2=0 e3=-1 km=-1/0
data1 st=4 err=0 vp=0 de=0 bs=73 wt=2 fn=apfs
data2 pc=2 pn=111196093 es=7 bd=3/14
```

Boot image: `boot-control/boot-r11-data-diag125.img`
(`sha256 2ada4726da449abb40d9dc5c1ea4d9a465e1409c101a6338759c6e5efcf9ab70`),
kernel `e56ab138…`.

### iOS 16.5 userland & SpringBoard process running — 2026-12-10 (`diag158`)

The full iOS 16.5 (20F66) userland boot chain now runs on hardware up to
**`procs=84`** with **`pid=26 SpringBoard`** actively executing and zero kernel
panics:

- **3-volume APFS mount (`diag126`–`diag136`)**: Published `OS` (`97A3EB1A`),
  `SystemOS` (`Cryptex1,SystemOS` at `userdata + 0x14fa00000`, `556915A0`), and
  writable RAM `Data` (`9AFDD6E6`) in phase 1 before touching `devfs`, then
  mounted `OS` (`MNT_RDONLY | MNT_UNION`) → `SystemOS` (`MNT_RDONLY | MNT_UNION`
  + `dyld_flags |= 8`) → `Data` (read-write on `/private/var`). Verified real
  525,088-byte `/sbin/launchd` and `dyld_shared_cache` on APFS.
- **CPU & eMMC speedup (`diag137`–`diag148`)**: Fixed `IOConfigThread` 100% CPU
  spin on `IODTNVRAMDiags` (`zzz-match-trace.patch`), disabled synchronous panel
  redraw (`boot-progress-sync=0`), and added self-tuning 25 MHz eMMC clock boost
  (`25 → 12.5 → 4 → 0.4 MHz` verified against LBA 1 `EFI PART`), cutting boot to
  `launchd` from 124 s down to **66 s**.
- **On-screen panic banner & AMFI/CS bring-up (`diag142`–`diag153`)**: Added
  lockless on-screen panic banner (`boot_progress_panic_msg` in
  `panic_trap_to_debugger`), guarded NULL `amfi` dereferences in
  `ubc_subr.c` / `kern_cs.c` / `kern_proc.c` / `IOKitBSDInit.cpp` /
  `IOUserClient.cpp`, bypassed upfront 2.5 GiB `cs_native4k_prepare` hashing
  under `cs_enforcement_disable=1`, set `CS_PLATFORM_BINARY` when AMFI is
  skipped, and added `/chosen/boot-manifest-hash` + `ephemeral-storage=1` in
  `board.toml`.
- **Early boot complete → `SpringBoard` (`diag154`–`diag158`)**: Populated the
  writable Data seed with the real iOS 16.5 `/private/var` tree (36 files +
  symlinks, 576 KiB) and passed `launchd_unsecure_cache=1` so
  `/sbin/fsck`, `mount-phase-1`, `mount-phase-2`, `tzinit`,
  `launchd_cache_loader` (`exit=0`) all succeed and `launchd` spawns 84 system
  processes including `pid=26 SpringBoard`.

Hardware panel evidence (`diag158`, `f149.5.jpg`):

```text
time=236s idle=0s IRQ=56757429 monitor=138 lost=1156383 root=0 procs=84 free=713127
EMMC step=2279 ver=6b02 caps=742dc8b2 st=01f800f1 clk=0307 pwr=0f h=dead0020
PC 229s p26 SpringBoar fffffff007445afc/80000204
PC 235s p26 SpringBoar fffffff007445afc/80000204
p22 launchd_cache_loader status=0 sig=0 exit=0 ns=0 sub=0
MEM totalMiB=3072 free4K=713214 active=5255 inactive=1874 wired=42425 speculative=20746
```

Boot image: `boot-control/boot-r11-data-diag158.img`
(`sha256 bad21b2380f4c439db43fc98491691dfa83db29d02e415498e729ed23cd18604`),
kernel `ae8502ee…`.

Next step: adapt and link `GopFramebuffer` (`IOMobileFramebufferLegacy`) +
`AppleKeyStoreState` for iOS 16.5 (`20F66`) so `backboardd` / `SpringBoard` can
take over the `0x9D400000` (1080x1920) framebuffer and render the UI on screen.

## Related

* [`docs/emmc-test-log.md`](docs/emmc-test-log.md) — irq50–irq94 eMMC/USB bring-up test table.
* `porting.toml` — the porting record: inputs, findings, limits, next actions.
* [`../uefi-r11`](../uefi-r11) — the Mu-Silicium platform package for this board.
* `soc/` — the SDM660 layer vendored in this repository so a clone builds without siblings\n  (`../UniXNU-sdm660-common` is the same content, kept for a future published repository).
* UniXNU documentation: [porting](https://unixnu.com/porting/), [UEFI firmware](https://unixnu.com/porting/uefi-firmware), [device repository](https://unixnu.com/porting/device-repository).
