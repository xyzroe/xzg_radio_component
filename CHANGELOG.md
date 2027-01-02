# Changelog

## [Unreleased]

## [0.12.0] - 2027-01-02

- Write CC26x4 (CC2674) firmware through the TI ROM BSL (#12, #13).

## [0.11.1] - 2027-01-02

- Fix: CC2674P10 is reported as exactly `CC2674P10` (no ` PG2.x` suffix), so firmware repositories keyed by chip
  name match it (#9).

## [0.11.0] - 2026-12-30

- Fix: GBL `chk.crc32` is now the END-tag CRC (CRC-32 of the file without its last 4 bytes). The CRC-32 over a whole valid
  GBL is the constant 0x2144DF1C, so every image reported the same value. TI hex and ESP bin unchanged.
- Network backup and restore (`zb_backup.h`, Kconfig `XZG_ZIGBEE_RADIO_BACKUP`): zigpy open coordinator backup v1 JSON (the
  `coordinator_backup.json` of Z2M / ZHA, accepted by XZG-MT), over `zb_radio_cmd_t` or a raw UART (`*_uart`), with or
  without a coordinator. Streaming writer / small pull parser (no full file, no cJSON); the whole file is parsed and checked
  before the chip is touched (format, ranges, table sizes, chip family stamp `metadata.internal.xzg`; cross-family only on
  request). Frame counter margin 2500 on restore. Key material is never logged.
  - TI Z-Stack 3.x.0 (extended NV): NIB, keys, TCLK seed, NWK frame counter, address manager, APS / seed-derived link keys
    with counters; restore writes over a clean template made by the chip itself, plus the config items the stack forms from
    (PANID, EXT_PAN_ID, PRECFGKEY, CHANLIST, BDB on-network), coordinator IEEE through the NV override.
  - Silabs EZSP v8+ (frames per version documented in `src/zb_backup.c`): network parameters, key / TC key export, key info,
    key table; restore by security state + formNetwork + key import; with the token interface also update id, channel
    list, NONCE_COUNTER (units of 4096) and another coordinator IEEE (RESTORED_EUI64 + trust center EUI). The NWK frame
    counter is written rounded UP to a multiple of 4096 (the NCP persists it rounded down), so it never goes below the
    file value + 2500 after a reset.
  - Measured on CC2652P7 (Z-Stack 3.x.0) and EmberZNet 7.4.5 (EZSP v13, with and without tokens), 8.2.2 (v18), 9.1.0 (v19).

## [0.10.0] - 2026-12-29

- NV erase / network reset (`zb_nv.h`): `zb_nv_erase()` over `zb_radio_cmd_t`, `zb_nv_erase_uart()` on a raw UART, FULL
  (default) or QUICK, explicit confirm word, progress callback. TI: startup option clear + reset (+ one start and clear again
  for FULL, no item deletes, the chip stays restorable and this is checked). Silabs: leaveNetwork / tokenFactoryReset.
  `zb_nv_net_state()` reads the stored network fail-closed.
- IEEE address (`zb_ieee.h`): read with the methods the chip really supports; TI NV 0x0001, Silabs NVM3 RESTORED_EUI64
  (only with the token interface) and write-once MFG_CUSTOM_EUI_64 (extra confirm, address twice, never a second write);
  TI CCFG secondary address through the ROM bootloader as a separate explicit call (`zb_ieee_ccfg_*`, flash build only).
- `zb_scan_uart()` flag `ZB_SCAN_BLANK`: a proven-blank TI chip gets a temporary network for the scan and is cleared back;
  the stored items are compared before and after.
- `zb_radio_cmd_t.ezsp_ver`: the lender sets the EZSP protocol version (status width); `zb_radio_session()` opens a raw-UART
  command session.

## [0.9.0] - 2026-12-29

- Channel energy scan (`zb_scan.h`): EZSP and TI Z-Stack, ch 11-26, over the new command transport `zb_radio_cmd_t`
  (request id+payload, next unsolicited frame). `zb_scan_uart()` runs it on a raw UART (bridge mode: EZSP with an ASH reset
  before and after, Z-Stack only when the chip already runs as coordinator); a local coordinator lends its own transport.
  ZBOSS: unsupported. No channel change, no NV writes, the stack is never started.
- TI Z-Stack chip LED: `zb_radio_led()` (UTIL_LED_CONTROL) over any `zb_radio_cmd_t`; `zb_radio_znp_cmd()` builds one on a raw UART.

## [0.8.0] - 2026-12-28

First release as its own component: the radio code of
[xzg_zigbee_coordinator](https://github.com/xyzroe/xzg_zigbee_coordinator) 0.8.0 (`7e6b278`) moved here unchanged. File names,
Kconfig symbols (`XZG_ZIGBEE_RADIO`, `XZG_ZIGBEE_RADIO_FLASH`) and the `zb_*` API are the same; xzg_zigbee_coordinator depends
on this component.

- Radio detection (`zb_radio.h`): protocol, baud and BSL polarity autodetect; Z-Stack, EZSP and ZBOSS probes; TI ROM bootloader
  and Espressif ROM chip identification; Gecko bootloader menu; one table of reset / bootloader sequences per radio type.
- Firmware type probes for non-NCP radios (`zb_radio_fw.h`): OpenThread RCP (Spinel), Silabs multipan (CPC), Silabs router
  (CLI version); EFR32 series from the board / manufacturing tokens.
- Radio firmware flashing (`zb_flash.h`, `CONFIG_XZG_ZIGBEE_RADIO_FLASH`, default on), streamed with about 3 KB of state:
  TI ROM BSL (Intel HEX, CCFG bootloader pin check, CRC-checked second pass, CCFG written last), Silabs Gecko bootloader
  (GBL over XMODEM, entry by EZSP `launchStandaloneBootloader`), Espressif ROM (ESP32-H2 / C6 `.bin`). Images for another
  chip family, TI flash size or EFR32 flash base are refused even with `force`.
- Frame codecs shared with the coordinator: Z-Stack MT (`mt.h`), ZBOSS NCP frames (`zboss_frame.h`), ASH / EZSP (`zb_ash_codec.h`).
- `XZG_ZIGBEE_RADIO` now defaults to y on ESP32 / ESP32-S3: adding the component is the opt-in. No cJSON dependency.
- Builds alone (no coordinator): about 24 KB of flash; host tests and `examples/radio_only`.
