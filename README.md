# Mbox3pro-Ventura-intelmac

An unofficial macOS driver for the **Avid Mbox 3 Pro** (FireWire, TCAT DICE) for macOS 12 to 15, where Apple removed its FireWire
audio support. Tested on macOS 13 Ventura on an Intel Mac. Since v0.5.0, Intel Macs run a **kernel version** with less than half
the latency (see [Kernel version](#kernel-version-intel-macs)); Apple Silicon Macs are expected to work with the daemon version.

> **Apple Silicon (expected to work, untested).** Since v0.3.0-beta.1 the package is universal (Intel + Apple Silicon). The Intel part is the
> tested one (MacBook Air 2017). On Apple Silicon the daemon version is expected to work: it is the same code as the tested Intel daemon
> version, built for arm64, but it **has not been run on an Apple Silicon Mac yet**. Apple Silicon Macs have no FireWire port, so you need Thunderbolt adapters (Thunderbolt 3 to Thunderbolt 2, then Thunderbolt 2 to
> FireWire), and the macOS you use must still have Apple's FireWire stack: **macOS 13 to 15**. On **macOS 26 (Tahoe)** Apple removed the FireWire
> stack, so this driver cannot work there; use [ASFireWire](https://www.asfw.net/) (a separate, open-source project) instead.
> **Testers are very welcome**: please report on the [Issues page](https://github.com/mackie1985/Mbox3pro-Ventura-intelmac/issues), also when it does not work. See
> [Testing on Apple Silicon](#testing-on-apple-silicon-beta) for what to send.

It makes the interface show up as a normal CoreAudio device and adds a control panel for the mixer, routing and reverb,
as an app (**Mbox3Mixer** in the Applications folder) or in a browser.

> **Status: experimental.** It has been developed and tested on exactly one setup (see [Tested on](#tested-on)).
> It talks to the hardware by writing device registers. Use it at your own risk (see [Disclaimer](#disclaimer)).

## What works

- 8 in / 8 out audio at **44.1, 48, 88.2 and 96 kHz** (analog 1-6 and S/PDIF), switchable from Audio MIDI Setup.
  The daemon restarts the stream at the new rate in about 3 seconds. All four rates are verified on hardware
  (see [DESIGN.md](DESIGN.md) section 30); 176.4 / 192 kHz are not supported.
- Clock-locked full duplex streaming, tested with Pro Tools and with system audio / a browser.
- Small buffers: 64, 128 and 256 frames were tested without distortion in Pro Tools; 512 frames is the default of
  system audio. See [DESIGN.md](DESIGN.md) section 27 for how the 128-frame problem was solved.
- Low latency. Kernel version (v0.5.1, Intel): round trip **249 samples (5.6 ms) at 44.1 kHz with a 64-frame buffer** (v0.5.0: 322).
  The other rates were measured with v0.5.0 only: 336 at 48 kHz, 469 at 88.2 kHz and about 500 at 96 kHz (buffer 64); v0.5.1 should
  give about 257, 325 and 344 there, which is calculated, not measured. The daemon version (v0.4.1, and Apple Silicon)
  measures about **1050 to 1070 samples (about 24 ms) at 44.1 kHz with a 128-frame buffer**. RTL Utility, on the test machine.
  - For comparison, a third-party test of Avid's own driver (Windows 7, 44.1 kHz) measured 225 samples (5.1 ms) at a 64-frame
    buffer and 356 samples (8.1 ms) at 128. Measurements so far: [docs/rtl-measurements.md](docs/rtl-measurements.md).
  - The margins can be changed, see [Latency settings](#latency-settings).
  - The control panel only sends settings; no audio goes through it, so opening, closing or replacing it does not change the latency.
- A control panel, in the **Mbox3Mixer** app or at `http://127.0.0.1:47310/` in a browser:
  - output volumes (Out 1-8, headphones A/B) with stereo link,
  - input / S/PDIF / reverb-return faders with pan and mute (fed to Out 1-2 and both headphone outputs),
  - reverb type and parameters, and a reverb ON/OFF switch (off by default on the first visit),
  - 48 V phantom power with a confirmation dialog,
  - peak meters.
- The last mixer and reverb state is saved and restored automatically at every start of streaming.

## What does not work (yet)

- 176.4 / 192 kHz, ADAT, MIDI.
- External clock sources (S/PDIF, word clock).
- Hot-plug is handled by polling: if the audio stops (cable or power removed), the daemon logs `no device ... waiting`, retries every 2 s and resumes streaming when the device is back (`device found again`). Checked on hardware: unplugging during playback, power cycling, and plugging back in at a different sample rate.
- While the daemon is running the host owns the device and the firmware's standalone routing is off.
  To get standalone mode back, uninstall (or stop the daemon) and **power-cycle the Mbox 3 Pro**.
- The hardware knob / DIM / mute state is shown by the firmware only; the panel does not control it.
- Right after the daemon starts (boot, install, restart), the first start often fails with `clock did not lock` in the log and works on the retry
  a few seconds later. This is expected (see [DESIGN.md](DESIGN.md) section 31).
- Only the Mbox 3 Pro has been tried. Other DICE devices will not work without changes.
- The XPC peer check is by user ID only (root and `_coreaudiod`), not by code signature.

## Requirements

- macOS 12 to 15 are expected to work; only macOS 13 Ventura on Intel has been tested. Apple Silicon (macOS 13 to 15): expected to work with the daemon version, untested.
  On macOS 12 another driver (Apple's own, or Avid's) may hold the device first. The FireWire stack (IOFireWireFamily) is gone in macOS 26.
- Kernel version (Intel only): System Integrity Protection's kext signing off, see [Kernel version](#kernel-version-intel-macs).
- Xcode Command Line Tools (`xcode-select --install`) for `cc`, `make` and `codesign`.
- A working FireWire connection to the Mbox 3 Pro (FireWire 400 port, or a Thunderbolt-to-FireWire adapter chain).

## Install from a package (easiest)

Download `Mbox3pro-Ventura-intelmac-<version>.pkg` from the [Releases page](https://github.com/mackie1985/Mbox3pro-Ventura-intelmac/releases) and open it. The installer puts the plug-in, the daemon and the
control panel in place, adds the **Mbox3Mixer** app to the Applications folder, starts the daemon and restarts the sound system
(quit your audio apps first). The package is **not signed or
notarised**, so macOS refuses a double-click on a downloaded copy: right-click it and choose **Open**, or use
System Settings > Privacy & Security > **Open Anyway**. In a terminal it also works without that:

```sh
sudo installer -pkg Mbox3pro-Ventura-intelmac-<version>.pkg -target /
```

To remove it (the app too): `sudo /usr/local/share/mbox3pro/uninstall.sh`, then power-cycle the Mbox 3 Pro.

To build the package yourself (on any Mac with the command line tools; the package is universal, Intel + Apple Silicon beta):

```sh
make pkg                        # -> build/Mbox3pro-Ventura-intelmac-<version>.pkg
```

## Build and install from the sources

```sh
make daemon driver shmcheck
scripts/install.sh all          # asks for your password (sudo)
```

`install.sh` installs

| what | where |
|---|---|
| daemon `mbox3d` | `/usr/local/libexec/mbox3d`, LaunchDaemon `com.mbox3pro.driver.daemon` |
| control panel page | `/usr/local/share/mbox3pro/ui/index.html` |
| Audio Server plug-in | `/Library/Audio/Plug-Ins/HAL/Mbox3.driver` (ad-hoc signed) |

and restarts `coreaudiod`. Restart the audio applications afterwards. Open `http://127.0.0.1:47310/`. The Mbox3Mixer app is only in the
package; from the sources, `make mixer` builds `build/Mbox3Mixer.app`, which you can copy to the Applications folder.

Always rebuild (`make ...`) before `install.sh` after unpacking a new copy of the sources, and always install the
daemon and the plug-in **together** (`install.sh all`): they share a memory layout that is versioned
(`M3_VERSION` in `driver/proto.h`), and mixed versions produce silence.

Uninstall:

```sh
scripts/uninstall.sh
```

Then power-cycle the interface to restore its standalone routing. Saved state files
(`/var/db/mbox3d-last.state`, `/var/db/mbox3d.rate*`, `/var/db/mbox3d.conf`) are kept; delete them by hand if you want.

## Kernel version (Intel Macs)

Since v0.5.0 the package also installs `Mbox3FW.kext` (in `/Library/Extensions`) and the switch `/usr/local/bin/mbox3-engine`.
On an Intel Mac the kernel version runs the FireWire stream in the kernel, as an IOAudioFamily driver, and is the device
**Mbox 3 Pro**. The daemon still owns the device (clock, routing, mixer, control panel). The daemon version's device,
**Mbox 3 Pro (daemon)**, is hidden while the kernel version runs.

- **What it needs:** macOS must load a kext that is not signed by Apple's kext program, so System Integrity Protection's kext
  signing has to be off (`csrutil enable --without kext` in the Recovery terminal). Lowering the security this way is your decision.
  The first time, and after each update of the kext, allow it in System Settings > Privacy & Security and restart the Mac.
- **Falling back:** if the kernel version cannot start, the daemon version runs instead, decided at startup only: when the kext
  cannot be loaded (kext signing on, not allowed yet, Apple Silicon), when the kernel version fails three times before it has run
  once, or when the Mac went down within a minute of starting it the last time. It never switches while it is in use.
- **Switching by hand:** `sudo mbox3-engine on` / `sudo mbox3-engine off` (kept across updates), `sudo mbox3-engine status`.
- **If the Mac panics with it:** start in safe mode (hold Shift), which does not load the kext, and run `sudo mbox3-engine off`.
- Design and measurements: [kext/STAGES.md](kext/STAGES.md).

## Using it

Choose **Mbox 3 Pro** (or **Mbox 3 Pro (daemon)** when the daemon version runs) as the output / input device in System Settings or
in your DAW. Logs are in `/var/log/mbox3d.log`.

![The control panel: mixer, meters and reverb settings](docs/control-panel.png)

The control panel: mixer, level meters, reverb settings, 48 V phantom power. Open it with the **Mbox3Mixer** app in the Applications
folder, or at `http://127.0.0.1:47310/` in a browser on the same Mac. The app's window opens sized to the mixer, resizing the window
scales the page, and closing the window quits the app. Audio keeps playing without it. The panel is in English.

### Latency settings

**Kernel version (Intel).** The margins are two numbers, output and input, in samples at 44.1 kHz. The defaults are 24 and 16. If you
hear clicks, or have gaps in recordings, go back to the wider margins of v0.5.0 (72 samples more round trip at 44.1 kHz):

```sh
sudo mbox3-engine tune 48 64        # wider margins
sudo mbox3-engine tune default      # back to 24 / 16
```

Close your audio apps first: the device goes away for about 10 seconds. The setting lasts until the Mac restarts. `sudo mbox3-engine status`
shows the margins in use and how many reads and writes came late.

**Daemon version.** The defaults need no settings file. To change them, put one setting per line in `/var/db/mbox3d.conf` and restart the daemon
(`sudo launchctl kickstart -k system/com.mbox3pro.driver.daemon`):

| setting | default | what it does |
|---|---|---|
| `direct 1` / `direct 0` | `1` | direct mode (the library's IO thread reads and writes the plug-in's rings itself), or the older ring mode with a pump thread (`prefill` and `queue` apply there) |
| `ahead N` | 24 (direct), 64 (ring) | send look-ahead in slots of 125 us (5.5 frames each), 24 to 480. More survives longer pauses of the IO thread |
| `slack N` | 128 | extra frames the plug-in's output cursor keeps ahead. More gives more room against crackles, at that many frames of delay |

- v0.4.0's margins: `ahead 48` and `slack 256` (about 220 samples more round trip).
- The ring mode of v0.3.0-beta.2: `direct 0`.
- Back to the defaults: `sudo rm /var/db/mbox3d.conf`, then restart the daemon.
- To check a setting, play something and watch `late writes` in `sudo build/m3_shm_check watch 30` (it should not grow).

## Troubleshooting

Check the data path with the included tool (it needs no sudo):

```sh
sudo build/m3_shm_check watch 10    # needs root: the daemon only accepts root and coreaudiod
```

The lines to look at: `under`, `late`, `dbc` (should stay at 0 once running), `playback peak` (should follow
`CoreAudio output peak` while something plays), and `write margin min` (should stay positive).

- **`no FireWire device found` forever, and `system_profiler SPFireWireDataType` prints nothing**: the Mac itself does not see the FireWire controller in the
  adapter (the Thunderbolt link can still be fine: check `system_profiler SPThunderboltDataType`). Restarting the daemon does not help. Restart the Mac with the adapter
  plugged in; if that is not enough, shut down, unplug the adapters, wait 30 seconds, plug them in, and start the Mac. This was seen once and a restart fixed it.
- **Silence after an upgrade**: you probably replaced only one of the daemon and the plug-in. Run `scripts/install.sh all`
  and restart the audio application.
- **`start failed: clock did not lock` in the log, or silence with pops**: stop the daemon
  (`sudo launchctl bootout system/com.mbox3pro.driver.daemon`), power-cycle the interface, reinstall with
  `scripts/install.sh all`. To test the device without CoreAudio (daemon stopped): `make demo && build/mbox3_demo tone 6 440`.
- **`Open failed: 0xe00002c5`** (exclusive access): another process, usually the daemon, still holds the device. Killing
  the process is not enough because launchd restarts it; use `launchctl bootout` as above.
- **88.2 / 96 kHz problems**: stop the daemon (`sudo launchctl bootout system/com.mbox3pro.driver.daemon`) and test the device directly:
  `make demo && build/mbox3_demo tone 6 440 rate=96000`, then reinstall with `scripts/install.sh all`. Please report the
  `router` and `rx:` lines of `/var/log/mbox3d.log` together with the result.
- Latency / dropout tuning: see [Latency settings](#latency-settings). If you hear crackles, try `slack 256`, then also `ahead 48`.
  If you measure the round trip (for example with Oblique RTL Utility), please add your numbers and settings to an issue in the format of
  [docs/rtl-measurements.md](docs/rtl-measurements.md).
- Monitoring through the DAW (input monitoring of a record-armed track) may crackle in Pro Tools even when recordings are clean; use the control panel mixer for direct monitoring.
  More background is in [DESIGN.md](DESIGN.md) sections 12-15.

## Architecture in short

```
CoreAudio (coreaudiod)
  └─ Mbox3.driver  (Audio Server plug-in)   float32 <-> 24 bit, time base, drift handling
        │  XPC (mach service) + shared memory rings
  mbox3d  (LaunchDaemon, root)              owns the device, runs the isochronous streams, hosts the control panel
        │  libmbox3
  IOFireWireLib  ->  Mbox 3 Pro  (TCAT DICE)
```

- `lib/` libmbox3: DICE register access, isochronous (IEC 61883-6 / AM824) receive and transmit, clock handling.
- `daemon/` the LaunchDaemon and the control-panel HTTP server.
- `driver/` the Audio Server plug-in and the shared-memory protocol (`proto.h`).
- `src/` platform-independent protocol parts (application section, DICE helpers) with unit tests in `tests/`.
- `tools/` investigation tools (`dice_probe`, `dice_ctl`, `mbox3_demo`, `m3_shm_check`) and a mock server for UI work.
- `ui/` the single-file control panel.
- `mixer/` the Mbox3Mixer app (a window that shows the control panel).

The library's IO thread is woken by the FireWire send-completion reports every 1 ms (since v0.4.1) and fills the device directly from the
plug-in's shared rings (direct mode, the default since v0.4.0).

The unit tests of the platform-independent part run on any host: `make test`.

[DESIGN.md](DESIGN.md) is the full engineering log: register map findings, how the streams were brought up,
and the measured problems and fixes. A Japanese version is in [DESIGN.ja.md](DESIGN.ja.md).

## Security notes

- The control panel listens on `127.0.0.1` only, checks the `Host` header and requires a custom header on every POST.
  The panel can switch on 48 V phantom power; the page asks for confirmation first.
- The daemon accepts XPC connections only from root and the `_coreaudiod` user (the one coreaudiod and its plug-ins run as). Any other process is refused
  (log: `refused an XPC connection from uid ...`), so an ordinary user process cannot read the device's input audio or play through the device.
  It does not check the code signature of the peer.
- The daemon runs as root. The plug-in is ad-hoc signed, not notarised.

## Tested on

- Avid Mbox 3 Pro, firmware as shipped, FireWire 400.
- MacBook Air (13-inch, 2017), running macOS 13 Ventura via OpenCore Legacy Patcher (OCLP), at 44.1, 48, 88.2 and 96 kHz.
- Pro Tools (buffers 64 to 512), and system audio (browser, `afplay`).

That is one machine and one interface, so **testing on other setups is very welcome**: other Intel Macs, Apple Silicon Macs (beta), other macOS versions,
other FireWire adapters or a second Mbox 3 Pro, long sessions, other DAWs. Whether it works or not, please [open an issue](https://github.com/mackie1985/Mbox3pro-Ventura-intelmac/issues) and include
`sudo build/m3_shm_check watch 10` output and `/var/log/mbox3d.log`, the Mac model, the macOS version and how the Mac is connected to the Mbox
(a native FireWire port, or an adapter chain).

## Testing on Apple Silicon (beta)

If you have an Apple Silicon Mac **running macOS 13 to 15** (not 26: see the note at the top), a Mbox 3 Pro and the Thunderbolt-to-FireWire adapters, please try the package and tell me what happens, **also when
it does not work**. Step by step, stopping at the first step that fails:

1. Does macOS see the FireWire device? `system_profiler SPFireWireDataType` should list the Mbox 3 Pro. If it does not, the problem is below this driver (adapters, cables, macOS).
2. After installing the package: `file /usr/local/libexec/mbox3d` should say `Mach-O universal binary with 2 architectures`, and `tail -n 40 /var/log/mbox3d.log` should show `streaming at 44100 Hz`.
3. Is "Mbox 3 Pro (daemon)" in System Settings > Sound? Does sound play, and does recording work?
4. After a few minutes of playback: `grep "rates over" /var/log/mbox3d.log | tail -n 3`.

Please [open an issue](https://github.com/mackie1985/Mbox3pro-Ventura-intelmac/issues) with the Mac model, the macOS version, the adapters, `/var/log/mbox3d.log`
and the output of the commands above. Known unknowns: memory ordering on arm64 (memory barriers were added but not tried), 16 KB pages, and whether FireWire works
on your macOS version at all.

## Testing on older macOS (Intel)

The package is built for macOS 12 Monterey and later. If you run Monterey, please try it and report, also when it fails. Check first that no other driver holds the Mbox
(Avid's or Apple's: `ioreg -l | grep -i -E "AppleFWAudio|Mbox"`). Please [open an issue](https://github.com/mackie1985/Mbox3pro-Ventura-intelmac/issues) with the macOS version and `/var/log/mbox3d.log`.

## Disclaimer

This is an independent project and is **not affiliated with, endorsed by or supported by Avid Technology**.
"Avid", "Mbox" and "Pro Tools" are trademarks of their respective owners; they are used here only to say what the
software works with.

The driver writes to the registers of the audio interface and to the audio server of your computer. It is provided
**without any warranty** (see the license). Check what is connected before using 48 V phantom power: ribbon
microphones and unbalanced equipment can be damaged. Turn the monitor level down when you first try it.

## Credits and license

The protocol knowledge builds on the reverse-engineering work of the Linux `snd-dice` driver and the
`firewire-dice-protocols` project (LGPL-3.0-or-later).

Copyright (C) 2026 Mackie.

Licensed under the **GNU Lesser General Public License, version 3 or later** (`LGPL-3.0-or-later`).
The full text of the LGPL-3.0 is in [LICENSE](LICENSE). The LGPL-3.0 supplements the GNU GPL version 3,
whose full text is in [COPYING](COPYING).
