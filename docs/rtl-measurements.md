# Round-trip latency measurements

All rows: Avid Mbox 3 Pro, Intel MacBook Air (13-inch, 2017), macOS 13 Ventura (OCLP), 44.1 kHz, loopback cable Out 1 -> In 1,
Oblique RTL Utility alone (Pro Tools closed), November 2026. "Reported" is what the driver tells CoreAudio
(2 x buffer + 1280 frames with the defaults). Values in samples; 44.1 samples = 1 ms.

Settings columns: `tune.sh` = PREFILL QUEUE AHEAD SLACK (`-` = the version had no SLACK), input target = the read margin the
input cursor is held at (`-` = no input controller yet).

| # | Build | tune.sh | Input target | Buffer | Measured RTL | Reported | Notes |
|---|---|---|---|---|---|---|---|
| 1 | v0.3.0-beta.1 | 384 320 64 - (assumed defaults) | - | 512 | 3984 | 2304 | |
| 2 | v0.3.0-beta.1 | 384 320 64 - | - | 64 | 3074 | 1408 | |
| 3 | v0.3.0-beta.1 | 384 320 64 - | - | 128 | 1421 | 1536 | once; the next four were about 3000 |
| 4 | v0.3.0-beta.1 | 384 320 64 - | - | 128 | 2973, 3076, 3103, 3263 | 1536 | output cursor about 1350 frames ahead of the daemon (DESIGN §35) |
| 5 | output lead fix | 384 320 64 128 | - | 128 | 1553, 1609, 1640, 1740, 1769 | 1536 | grows between measurements (cursor drift) |
| 6 | + input controller | 384 320 64 128 | 384 | 128 | 1927, 1934, 1935, 1936, 1936 | 1536 | stable within the session |
| 7 | + input target 256 | 384 320 64 64 | 256 | 128 | 3206, 3207, 3204, 3205, 3206; later 3208, 3205, 3206 | 1536 | one input jump of about 1660 frames when the measurement started; margins normal (write about 300, read about 145) |
| 8 | = v0.3.0-beta.2 | 384 320 64 128 (defaults) | 256 | 128 | 1426 | 1536 | after `tune.sh` with no arguments |
| 9 | = v0.3.0-beta.2 | 384 320 64 128 (defaults) | 256 | 128 | 1522, 2006, 1630 | 1536 | after a daemon restart; the times of the three are not recorded |
| 10 | = v0.3.0-beta.2 | 384 320 64 128 (defaults) | 256 | 128 | 1625, 1625, 1624 | 1536 | |

What the rows show:

- Within one session the value is steady (rows 6, 7, 10). Between sessions it moves by up to about 580 samples with the same settings
  (rows 8 to 10: 1426 to 2006), and once by about 1600 (row 7, with SLACK 64; not repeated). The cause is not found.
- Row 7 was not repeated with SLACK 64 after the defaults came back, so it is not known whether SLACK 64 or the session caused it.
- Not measured with beta.2: buffer 64, 256 and 512; 48 / 88.2 / 96 kHz; long sessions; other Macs.

For comparison, Avid's own driver on Windows 7 (third-party test, DESIGN §36): 225 samples at buffer 64, 356 at 128.

## Kernel version (v0.5.0, Intel)

Same machine and cable, RTL Utility alone, December 2026. Output / input sample offsets 48 / 64 frames (at 44.1 kHz, the same time at
other rates). "Reported" is what the kext tells CoreAudio.

| Build | Rate | Buffer | Measured RTL | Reported | Notes |
|---|---|---|---|---|---|
| kext 0.6.0d3 | 44.1 kHz | 128 | 522, 522, 522, 522 | 568 | offsets 88 / 96 |
| kext 0.6.0d4 | 44.1 kHz | 128 | 447 | 450 | offsets 48 / 64 from here on |
| kext 0.6.0d4 | 44.1 kHz | 64 | 319; 319, 319 after 69 minutes | 322 | no late packets in the 69 minutes |
| kext 0.7.0d4 | 44.1 kHz | 64 | 322 | 322 (0.7.0d5) | input place centred on 256 packets |
| kext 0.7.0d4 | 48 kHz | 64 | 336 | 336 (0.7.0d5) | |
| kext 0.7.0d4 | 88.2 kHz | 64 | 469 | 469 (0.7.0d5) | |
| kext 0.7.0d4 | 96 kHz | 64 | 499, 499; 501, 501 after an engine restart | 500 (0.7.0d5) | |

Before 0.7.0d4 the input place was set from one packet, so it could differ by up to two packets between sessions (96 kHz once
measured 598 instead of about 500). Since 0.7.0d4 the same value comes back after every restart. v0.5.0's kext is 0.7.0d6 with the
devices renamed and the version set to 0.5.0.

## Kernel version, smaller margins (v0.5.1, Intel)

Same machine and cable, RTL Utility, December 2026 and January 2027, 44.1 kHz, buffer 64. "Calculated" is 2 x buffer + out offset +
in offset + 82. v0.5.1's defaults are offsets 24 / 16 with a receive callback per packet.

| Build | Offsets | Measured RTL | Calculated |
|---|---|---|---|
| kext 0.5.0 | 8 / 32 | 249, 249, 249 | 250 |
| kext 0.5.1d1 | 8 / 16 | 234, 234, 234 | 234 |
| kext 0.5.1d2 | 24 / 16 | 249, 249, 249, 249 | 250 |

v0.5.1 itself, which also has a longer send ring, and the other rates and buffer sizes have not been measured with these margins yet.

## Adding a measurement

Please open an issue with one row in this format, plus:

- the output of `sudo build/m3_shm_check watch 30 | grep -E "frames per cycle|margin"` taken while RTL Utility measures,
- `cat /var/db/mbox3d.conf` (no file = defaults),
- how long after the daemon start (or Mac start) you measured, and whether anything else was playing.
