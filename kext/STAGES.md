# Kernel driver track (branch exp/kext)

Experimental. Nothing here is in the package yet. Intel Macs only (Apple Silicon keeps the user-space driver).

## Why

v0.4.1 measures about 1060 samples round trip at 44.1 kHz with a 128-frame buffer. About 2 x 128 + 100 of that is
CoreAudio's two buffers and the hardware (Avid's driver on Windows: 356 at 128). The other ~700 frames are this
driver's own margins (driver/proto.h): output safety 192, write slack 128, send look-ahead 24 slots (~132),
input read target 256. They exist because a user-space IO thread services the FireWire DMA (wakes every 1 ms,
pauses up to 1.8 ms) and because audio crosses two processes.

Avid's own Mac driver (MboxPro_OSX 1.3.6, looked at through its Info.plist and file types only, no code) is an
IOKit kext on IOAudioFamily + IOFireWireFamily, matched on the FireWire device (vendor 0xA07E, model 4), with a
small HAL helper plug-in. Its control panel and helper are 32-bit only, so on Ventura the device shows up but
stays silent (nothing sets up routing).

## Stages

0. Load test: a kext that only logs. Done (Ventura 13.7.8, SIP kext signing off; first load needs approval
   in Privacy & Security and a restart; every new build needs that again).
1. Receive timing: a multi-isoch receive listener next to the daemon (0.5.0d1/d2). Result (60 s, latency 4 cycles):
   when it receives, the kernel sees a packet on average ~0.2 ms after it was on the bus, 99.99 % within 1 ms
   (d2: 24 of 278k packets took 1-2 ms). The listener loses the stream for ~2.8 s every ~6-7 s whatever its
   buffer size, while the daemon's own receive is unaffected: most likely two receivers on one channel in the
   controller. Not pursued: in stage 2 the kext owns the stream.
2. Audio in the kernel, like Avid's: an IOAudioEngine kext with its own DCL programs.
   - Output: the sample buffer is one lap of the send ring (640 slots = 80 ms; 3528 frames at 44.1 kHz, 3840 at
     48 kHz), so frame f always sits in the same data slot; clipOutputSamples converts float to AM824 straight
     into the packet payloads. CIP headers as in lib/mbox3.c tx_fill_slot (DBC per lap, SYT from the slot pattern).
     takeTimeStamp when slot 0 goes out. Sample offset ~1 ms.
   - Input: decode received packets in the DCL callbacks (every 4 cycles) into the input buffer, placed by the
     data block counter; convertInputSamples reads it.
   - Control stays in the daemon (owner, clock, router, stream format, mixer, panel). New daemon mode
     ("engine kernel" in mbox3d.conf): allocate the iso channels with IRM only, write them to the device, hand
     channel/node/rate to the kext, start; no shared-memory audio, and the HAL plug-in hides its device.
     The kext must not open the IOFireWireDevice (the daemon has it open).
   - First 44.1 kHz only; then 48 / 88.2 / 96.
3. Tighten the sample offset and measure with RTL Utility against v0.4.1.
4. Decide about the package (kext optional, uninstall, OCLP notes).

## Trying stage 2 (0.6.0d1)

1. Install the package from the exp/kext Build run (Mbox3-pkg, version 0.5.0-kext.1): a daemon with the
   kernel engine mode; otherwise the same as v0.4.1.
2. From the Kext probe run (Mbox3FW-kext): `sudo sh engine-test.sh`. The first time a new kext build needs
   approval in Privacy & Security and a restart, then run it again.
3. Pick "Mbox 3 Pro (kernel)" in Audio MIDI Setup (44.1 kHz). The old "Mbox 3 Pro" device stays silent in this mode.
4. `sudo sh engine-test.sh report` shows the kext's counters; `sudo sh engine-test.sh off` goes back
   (also the first thing to do after a panic: the kext is not loaded at boot, but the daemon would wait for it).

### Stage 2 results so far (44.1 kHz, Intel MacBook Air 2017, Ventura 13.7.8)

- 0.6.0d3: clean playback; RTL Utility round trip **522 samples** at buffer 128 (four runs, all 522), against 1050 to 1070
  for v0.4.1. Offsets were out 88 / in 96, latencies 64 / 64 (reported 568). Closest output write 176 frames ahead of the
  send position; send 0 late.
- 0.6.0d4: offsets out 48 / in 64, latencies 41 / 41 (the measured device part, 82, split evenly), so the reported round
  trip (2 x buffer + 194) should match the measurement (expected about 450 at buffer 128). The report now also shows how
  close input reads come to the received frames. `sudo sh engine-test.sh tune OUT IN [OUTLAT INLAT]` changes the values
  without a new build.
- 0.6.0d4 measured: round trip 447 at buffer 128 (reported 450) and 319 at buffer 64 (reported 322); 319 again after
  69 minutes at buffer 64 with send 0 late, 0 late writes or reads (closest output write 20 frames ahead, closest
  input read 40 behind). The output offset stays at 48 (the user's choice); `tune` widens it without a rebuild.
- 0.7.0d1 (with package 0.5.0-kext.4): 48, 88.2 and 96 kHz. The kext offers all four rates; when CoreAudio picks
  another one, the kext records it (sysctl debug.mbox3fw.req_rate) and the daemon restarts the device and the engine
  at that rate, so "Mbox 3 Pro (kernel)" goes away for a moment and comes back at the new rate. The offsets and
  latencies are kept as time (frames at 44.1 kHz, scaled with the rate).
- 0.7.0d1 measured at buffer 64: 48 kHz 334, 88.2 kHz 473, 96 kHz 477 (about 7.0, 5.4 and 5.0 ms). The device's own
  part is not the same time at every rate (82 / 84 / 121 / 106 frames), so 0.7.0d2 reports the latencies from that
  table: reported = measured at all four rates (322 vs 319 at 44.1 kHz).

### Stage 4: the installer (branch only, not published)

The exp/kext package (0.5.0-kext.5 and later) installs Mbox3FW.kext in /Library/Extensions and the switch
/usr/local/bin/mbox3-engine (on / off / status / tune). In kernel engine mode the daemon loads the kext itself (the
kext has no personalities, so nothing else loads it at boot) and tries for about 30 s; when it cannot (a new build not
yet allowed in Privacy & Security, or no kext installed), it uses the normal path for that run and says so in the log.
The installer keeps the setting in /var/db/mbox3d.conf as it was; uninstall.sh removes the kext and the switch too.
- 0.5.0-kext.5 after a restart: the daemon loaded 0.7.0d2 by itself, the engine came up at 96 kHz (CoreAudio's last
  rate). That session's input place was 96 frames ahead of the send position (usually -16 to +8), probably a jump of
  the device's data block counter; it would make the round trip about 1 ms longer for the session. 0.7.0d3 (package
  0.5.0-kext.6) checks every packet's place against its arrival cycle and sets it again after 16 packets in a row
  that disagree by more than two packets; the report shows the largest difference and how often it was set again.
- Measured on that session: 598 at 96 kHz / buffer 64 instead of 477, so the input place moves the round trip one
  for one. 0.7.0d4 (package 0.5.0-kext.7) also centres the place on the average of 256 packets after each anchor,
  so it is the same in every session (a single packet can be up to a packet off, which is why sessions differed by
  up to two packets before).
- 0.7.0d4 measured at buffer 64: 44.1 kHz 322, 48 kHz 336, 88.2 kHz 469, 96 kHz 499 / 501 (before and after a
  restart of the engine). 0.7.0d5 (package 0.5.0-kext.8) reports from these: device part 82 / 86 / 117 / 129 frames.
- Package 0.5.0-kext.9: while the kernel engine runs, the daemon sets hide_device in the shared memory and the
  plug-in lists no device, so only "Mbox 3 Pro (kernel)" shows; with the normal path (or no daemon) "Mbox 3 Pro" is
  back. The kext is unchanged (0.7.0d5).
- Package 0.5.0-kext.10 (kext 0.7.0d6): the kernel engine's device is now plain "Mbox 3 Pro" and the plug-in's is
  "Mbox 3 Pro (daemon)" (the user's choice; Pro Tools did not show the "(kernel)" part). Fallback to the normal path
  only at startup, never mid-use: kext not loadable; three failed starts before the engine has run once; or the
  marker /var/db/mbox3d.kext-starting older than the boot (the Mac went down within a minute of starting the engine).
  Apple silicon: the kext is x86_64 only. The installer removes it there, `mbox3-engine on` refuses, and the daemon
  uses the normal path at once (no 30 s of load attempts) even with "engine 1" in the conf.

### Smaller margins (0.5.1d1 to 0.5.1, branch exp/kext-latency)

At 44.1 kHz / buffer 64 the measured 322 is 2 x 64 + out offset 48 + in offset 64 + 82 (SYT offset, converters, cable).
In the trial builds the defaults were those of 0.5.0; every limit below is a setting, so one build covers all steps:
- Output offset 0 to 1024 (was 8 to 1024). Distance to the send position = buffer + out offset - the time CoreAudio and the
  app take: 32 to 48 frames in the short runs, 92 once in 69 minutes. The controller also reads a packet ahead of its
  cycle (assumed 1 to 2 cycles, not measured). A write that is already late is dropped instead of going out a lap later.
- Input offset 0 to 1024. Received packets count as complete when their DCL has a time stamp, and `rx_every` (4, 2 or 1
  packets per receive callback) shortens the wait. About 8 frames (one packet) is the least that can work with 1.
- `syt_cycles` 1 to 10 (0 = the daemon's 6), 5.5 frames each at 44.1 kHz. Whether the device follows it is not known. If the clock
  does not lock three times, the daemon falls back to the daemon version until the next `tune`.
- The send callback grouping (8) does not add to the round trip: the audio is written straight into the packets.
- The report counts how often a margin falls below 8 / 16 / 32 frames.
- A late receive callback could leave a time stamp behind that was read one ring (512 packets) later; it now skips packets
  already consumed.
`sudo mbox3-engine tune 0 8 41 41 1 0` = out 0, in 8, a callback per packet (2 x buffer + 90, 218 at buffer 64);
`sudo mbox3-engine tune default` = as 0.5.0 in the trial builds.

Measured with 0.5.1d1 (44.1 kHz, buffer 64, a callback per packet): out 8 / in 16 gives 234 samples. Out 16 / in 16 (242 by
calculation) recorded 5 minutes twice, with four input dropouts of 4 to 12 samples in one recording and none in the other.
Each dropout was the audio of one lap (80 ms) earlier: the packets had not been taken in yet when CoreAudio read.

0.5.1d2:
- A read that comes before its receive callback takes in the packets that are already in memory ("saved" in the report).
  The callback and the read share a try-only flag that is never waited on for more than 20 us.
- What is still missing is faded out to silence and the next read fades in ("patched"). Frames of lost packets are silent too.
- The report lists the last 16 late reads and writes with their time, in a fixed ring; the audio path does no logging.
- Checked in a host simulation with the audio itself compared (late callbacks, missing packets, buffers 14 to 2048, separate
  threads). Not on the Mac yet.

Measured with 0.5.1d2 (out 16 / in 16, 19 minutes of audio at buffer 64): 9 input reads were late, all saved, none patched.
Three late output writes: two in CoreAudio's first cycle after a start (the Mac's log has the same overload, 483 frames
late) and one 4 frames ahead of the send position while playing.

0.5.1d2 with out 24 / in 16 gives 249 samples (four runs, 250 by calculation). In everyday use on the same Mac it has seemed
stable so far.

0.5.1 (package 0.5.1):
- Defaults: out 24 / in 16, a receive callback per packet (`rx_every` 1). `sudo mbox3-engine tune 48 64` gives the margins of 0.5.0.
- The send ring has 1280 slots (160 ms) instead of 640, so CoreAudio's buffer is 7056 frames at 44.1 kHz (7680 at 48, 14112 at
  88.2, 15360 at 96). A write reaches up to 2 x the I/O buffer + the output offset ahead; with 640 slots an I/O buffer of 2048 at
  44.1 / 48 kHz wrote over audio that had not been sent yet. Found in the host simulation, where 2048 now works at every rate.
  4096 still does not fit at 44.1 / 48 kHz. Which sizes CoreAudio offers for this device has not been checked.
- Late reads and writes in the first second after CoreAudio starts the engine are counted and listed apart.
- Times in the report are read from the wall clock when the event happens. 0.5.1d2 worked back from the time of the
  report and came out about 150 ms too early on the Mac: macOS had set its clock back by 140 ms in between.
- A lap that begins while CoreAudio's start is being handled is counted (a window of microseconds in every lap; the second time
  stamp would have come two laps after the first). Found by reading the code, never seen on the Mac.
- Every write that is already late is dropped, also by more than 1/8 of a lap.
