# Radio firmware flashing

`CONFIG_XZG_ZIGBEE_RADIO_FLASH` (default y with `CONFIG_XZG_ZIGBEE_RADIO`), header `zb_flash.h`, about 12 KB of code.

## Engines

| Engine | Chips | File | Protocol |
|---|---|---|---|
| TI (`src/zb_flash_ti.c`) | CC2538, CC26x2 / CC13x2 (352 KB and 704 KB) | Intel HEX | ROM BSL: erase per page, DOWNLOAD + SEND_DATA, CRC32 per region |
| Silabs (`src/zb_flash_gecko.c`) | EFR32 Series 2 (MG21, MG24) | GBL | Gecko bootloader menu, XMODEM-CRC at 115200 |
| Espressif (`src/zb_flash_esp.c`) | ESP32-H2, ESP32-C6 | merged (`0x0`) or app `.bin` | ROM loader (no stub): SLIP FLASH_BEGIN / DATA / END at 460800, SPI_FLASH_MD5 |

CC26x4 / CC2674 (1 MB, Cortex-M33) HEX files are written as follows (never a bank/chip erase):
- right after BSL entry (chip id `120af000` required) the live CCFG sector `0x50000000` (2 KB) is read and CRC-checked;
  refused before any erase if it is write protected (`0x58030004` bit 0), disables erase (`ERASE_CONF`) or has no ROM bootloader;
- main flash (`< 0x100000`) is written sector by sector (2 KB) and CRC-verified first;
- the CCFG is written last as one merged sector: image bytes over the live sector, the device secondary IEEE (`+0x18`) and
  live bytes beyond the image kept; refused if the image changes `BL_CONFIG` (`+0x28`), `ERASE_CONF` or the protection
  ranges `0x2C..0x40` / `0x44..0x7C`; CRC read-back, one retry with the BSL still open.
Any failure before the CCFG step leaves the old CCFG (bootloader on), so the chip can be flashed again.

## A job

```c
zb_fw_check_t chk;
zb_flash_cfg_t cfg = {.io = &io, .kind = ZB_FW_KIND_UNKNOWN, .chip = "CC2652P2", .total = size, .bl_pin = -1, .bl_level = -1,
                      .progress = on_progress};
zb_flash_t *j = zb_flash_begin(&cfg, &chk);
while (j && (n = read_chunk(buf, sizeof(buf))) > 0)
    if (zb_flash_feed(j, buf, n) < 0) { zb_flash_end(j, true); j = NULL; }   // chk.err says why
int rc = j ? zb_flash_end(j, false) : -1;                                    // 0 = written, verified, running
```

- The caller owns the UART: stop whatever else uses it (a coordinator stack, a TCP bridge) before the job and restart it after.
- The bootloader is entered lazily, on the first fed bytes that passed the header checks.
- `dry_run = true` checks a file without any UART traffic (`io` may be NULL); `chk` then describes the file: `kind`, `family`,
  address range, `size`, `crc32` (GBL: the END-tag CRC = CRC-32 of the file without its last 4 bytes; the CRC over a whole valid GBL is always 0x2144DF1C), TI CCFG (`bl_pin`, `bl_level`, `bl_enabled`), GBL flags, ESP chip id / merged, `err`, `warn`.
- Progress: `progress(ctx, phase, done, total)` with phases check, enter, erase, write, verify, done, error.
- `zb_flash_end(j, true)` stops writing and leaves the radio in its bootloader when it was entered: flashing again recovers it.

## TI: two passes

The CCFG (bootloader configuration) is at the end of the HEX file, and nothing may be erased before it is known to be good:

1. Pass 1, `dry_run`: decode the whole file, take `chk.crc32`, check the CCFG.
2. Pass 2, writing, with `expect_crc32 = chk.crc32`: pages are erased right before their first write; the CCFG page is held
   back in RAM and written only in `zb_flash_end()`, after the CRC of this pass matched and the checks passed. Then CRC32 per
   region and the `RUN` sequence.

`.chip` must be known for writing ("ti: chip unknown, identify it first"): use `zb_radio_ti_identify()` or `zb_radio_probe(..., ti_bsl = true, ...)`.

## Safety rules (checked before anything is erased)

| Check | Result | `force` |
|---|---|---|
| TI file disables the ROM bootloader (CCFG) | refused | never |
| TI BL pin differs from `bl_pin` (-1 = DIO15; CC26x2 / CC13x2) | refused | never |
| TI BL level differs from `bl_level` (-1 = active low) | warning only | - |
| TI file for another chip class or flash size | refused | never (the image cannot run and the radio stays in its BSL) |
| TI chip unknown | warning (check only) | - |
| HEX syntax, unsorted records, data beyond flash, CC2538 and CC26xx ranges mixed, no EOF | refused | never |
| GBL encrypted | refused | never |
| GBL with a bootloader upgrade | refused | allowed |
| GBL for another flash base (MG21 0x0 vs MG24 0x08000000) | refused | never (the bootloader accepts it and writes nothing usable) |
| EFR32 series unknown | warning | - |
| ESP image for another chip | refused | never |
| ESP image with an unknown chip id | refused | allowed only when the radio chip is unknown too |
| Merged ESP image without a partition table at 0x8000 | refused | never |

After writing: TI compares CRC32 per region, the Gecko bootloader validates the GBL itself, the ESP engine compares
SPI_FLASH_MD5 with the MD5 of the streamed data.

## Wiring

The engines use the sequences of `zb_radio.h` (see [RADIO_API.md](RADIO_API.md#control-line-sequences)): TI needs RST and the
BSL pin (DIO15 by default), EFR32 can enter the Gecko bootloader by EZSP command (`app_baud > 0`) and falls back to the BSL
line, ESP32-H2 / C6 need RST and GPIO9 (boot strap).

## Offline check of the XZG-MT files

`host_test/fwcheck_ti.sh` and `host_test/fwcheck_sl.sh` download every file of the XZG-MT TI / Silabs manifests into
`/tmp/zbfw-files/` and run the engines in check mode on them (data only, nothing executed).
