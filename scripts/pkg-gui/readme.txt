Mbox 3 Pro driver for macOS 12 to 15 (tested on macOS 13 Ventura, Intel Mac; Apple Silicon is expected to work with the daemon version but has not been tested yet)

An unofficial driver for the Avid Mbox 3 Pro (FireWire). It is not made, endorsed or supported by Avid.

This installer puts these in place:
  - the Audio Server plug-in  /Library/Audio/Plug-Ins/HAL/Mbox3.driver
  - the daemon                /usr/local/libexec/mbox3d  (a LaunchDaemon that starts at boot)
  - the control panel page    /usr/local/share/mbox3pro/ui/index.html
  - the uninstall script      /usr/local/share/mbox3pro/uninstall.sh

This is the exp/kext test build. It also installs the kernel engine (lower latency):
  - the kext                  /Library/Extensions/Mbox3FW.kext  (Intel Macs, macOS 12 to 13)
  - the switch                /usr/local/bin/mbox3-engine
  Turn it on with "sudo mbox3-engine on" and pick "Mbox 3 Pro" (the daemon's "Mbox 3 Pro (daemon)" is hidden
  while it is on); "sudo mbox3-engine off" goes back to "Mbox 3 Pro (daemon)". A new kext build has to be allowed
  once in System Settings > Privacy & Security and the Mac restarted. The daemon falls back to the normal path only
  at startup: when the kext cannot be loaded, when the kernel engine fails three times before it has run once, or
  when the Mac went down within a minute of starting it; never while it is in use. The setting you had before the
  installation is kept.

The sound system (coreaudiod) is restarted at the end, so audio stops for a moment. Quit your audio apps first.

After the installation:
  - Choose "Mbox 3 Pro" (kernel engine) or "Mbox 3 Pro (daemon)" (normal path) as the output / input device in
    System Settings > Sound or in your DAW.
  - The control panel is at http://127.0.0.1:47310/ (open it in a browser on this Mac).
  - Log file: /var/log/mbox3d.log

To remove it:  sudo /usr/local/share/mbox3pro/uninstall.sh   (then power-cycle the Mbox 3 Pro)
