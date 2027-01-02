Mobian on the Galaxy S10e (beyond0lte, SM-G970F)
===============================================

The userspace half of running this kernel on the phone: the boot loader, the initramfs, the services and
configuration the hardware needs on Debian with Mobian's repository, the daemon that puts the phone to sleep,
the camera stack, and the recovery zip, Neo launcher and apps of the Phosh image the phone ran before VibeOS.
[VibeOS](https://github.com/pulpoff/vibeos) does not use Phosh and builds its own images.
The kernel is the rest of this repository; see the top-level README.md.

`rootfs/` mirrors where each file goes on the phone. The build scripts take their folders from the environment:
`S10E` (the work directory, with `src/`, `kit/`, `backup/` and `out/`), `GTS4LV` (the Tab S5e's, whose
Debian packages and `kit/tools/` the debug recovery reuses), `ZIPSRC` (the folder with LineageOS's
`update-binary`) and `AUTHORIZED_KEYS` (the public key the debug recovery lets in as root).

U-Boot (`uboot/`)
=================

Built from [chiffathefox/u-boot](https://github.com/chiffathefox/u-boot) (branch exynos9820) with
`u-boot-s10e.patch` applied. The patch adds `exynos9820-beyond0lte.dts` (copied here too, with the
dtsi files it changes) and the boot environment `exynos-mobile.env`.
With `exynos9820_defconfig`, the patch on exynos9820 at `dec4927b4ad5` builds the U-Boot VibeOS 0.1.4.3 and 0.1.5
ship, and the DTB in it byte for byte.

* The DTB U-Boot is built with is the one Linux gets (`booti ... ${fdtcontroladdr}`). Besides the hardware it
  has the SoC watchdog, ramoops inside stock's debug-snapshot area (a watchdog reset keeps it), and the USB PHY's
  own supplies, which the PHY driver switches off in every sleep.
* `repack.py` wraps `u-boot.bin` into LineageOS's recovery image header, padded to the partition size;
  write the result to the recovery partition (`dd of=/dev/disk/by-partlabel/recovery`) from Linux, or
  from Android with root.
* The kernel command line lives in `/boot/s10e/bootargs.env` (`s10e_args=...`), so it changes without
  reflashing U-Boot. The rescue entry ignores that file.
* Samsung's S-Boot follows PMU INFORM3 for the next boot; only Samsung's kernel clears it, so the
  environment sets it before every reset (normal, download, Android).

initramfs (`initramfs/init`)
============================

Brings up the USB gadget (NCM + RNDIS, fixed MACs), finds the root by `s10e.root=PARTLABEL=linux`, grows
its file system to the partition, and switches to it. Nothing stops that boot but U-Boot's rescue entry
(`s10e.stay`) or a root that cannot be started at all: no partition named linux, a file system that mounts
neither after `e2fsck -fy` nor read-only, no systemd on it. A boot that died before multi-user (a flat
battery) leaves `/var/lib/s10e/boot-attempt` behind (`s10e-boot-ok.service` clears it on success); the next
boot only logs it. A root that does not mount gets `e2fsck -fy`, then a read-only mount. Only the rescue
shell (U-Boot menu, or a root that cannot be started) starts telnet and ssh on 172.16.42.1, over USB only; a
normal boot opens nothing. `uboot/build.sh` packs it with busybox and dropbear (`RAW=initramfs.cpio.gz`);
an ssh key for the rescue shell can be added with `$AUTHORIZED_KEYS`, the release has none. The script was written for one build machine and its
paths are absolute: adjust them before using it elsewhere.

Kernel
======

`kernel.config` is the configuration the phone runs. Modules install to `/lib/modules/7.2.15-s10e-2`.

Services and configuration
==========================

| File | What it does |
| --- | --- |
| `exynos-modem.service` | Loads `exynos9820-cp`, boots the CP from the `radio` partition (`exynos-cpboot`), then runs `exynos-cpd`. |
| `exynos-cpd` | The radio daemon in place of Samsung's rild: Samsung IPC over the shared-memory link, the CP's remote file system (NV writes go to its own copy, never the EFS partition), and an AT bridge (`/dev/wwan0at0`) through which ModemManager places calls and reads SMS. Sets the LTE attach APN only when the SIM does not register within 30 s; the APN comes from `/var/lib/exynos-cp/apn`, else from the provider database by the SIM's MCC/MNC. Holds a timed kernel wakelock (`/sys/power/wake_lock`) while a call rings or is up and for 10 s after an SMS arrives, so suspend cannot cut them off. |
| `exynos-callaudio`, `exynos-callaudiod`, `org.mobian_project.CallAudio.service` | Call audio. In a call the voice path runs in ABOX's firmware (calliope) with PipeWire stopped; `exynos-callaudio start\|stop` (called by `exynos-cpd`) sets that up, and `exynos-callaudiod` replaces callaudiod for Phosh's speaker and mute buttons. |
| `s10e-gpu-load(.service)`, `s10e-gpu-manual.conf`, `phosh.service.d/gpu.conf` | panfrost is blacklisted and loaded only after checking that the G3D power domain is up, then phoc renders on it (`/run/s10e-gpu.env`). |
| `s10e-touch-bind(.service)` | The S6SY761 can NAK its first probe on a fast boot; this rebinds it. |
| `s10e-bt-addr(.service)` | Sets the Bluetooth address from the `efs` partition's `bt_addr`. |
| `s10e-usb-net.service`, `s10e-usb-watch(.service)`, `s10e-usb-reconnect` | usb0 networking (172.16.42.1), and the gadget rebound after the port was in host mode. |
| `s10e-cpuinfo(.service)` | **Disabled, do not enable.** Bind-mounted a `/proc/cpuinfo` with a `model name` for GNOME Settings, but any mount over a `/proc` file stops bubblewrap sandboxes (WebKitGTK, glycin, Flatpak) from mounting `/proc`. |
| `*.service.d/boot-not-held.conf` | Start timeouts (5, 2 and 1 min) for `s10e-firstboot`, `s10e-gpu-load` and `s10e-touch-bind`: oneshots ordered before the display manager wait for ever by default, so a hang in one kept the GUI from starting. |
| `s10e-boot-ok.service` | Clears the boot-attempt marker the initramfs sets; one left behind is only logged by the next boot. |
| `s10e-tone` | The codec's tone generator on the 3.5 mm jack, for testing. |
| `61-s10e-sensors.rules` | Mount matrix for the hub's accelerometer (it reports X and Y in Android's sign) and the proximity near level. |
| `ucm2/conf.d/S10e` | ALSA UCM for the speaker and microphone. |
| `NetworkManager/conf.d` | Wi-Fi uses the chip's own MAC (the one Android uses); usb0/usb1 stay with the gadget. |
| `gmobile/display-panels/samsung,beyond0lte.json`, `phosh.service.d/user.conf` | The camera hole for Phosh (G_RESOURCE_OVERLAYS, since gmobile has no S10e entry). |
| `boot/s10e/bootargs.env` | The kernel command line U-Boot reads; its `reserved_mem_skip=` gives four of the vendor's carve-outs (449 MiB) to the kernel. |
| `s10e-firstboot(.service)` | First boot of a fresh install: copies the Wi-Fi, Bluetooth, audio and MFC firmware from the phone's own `/vendor` (mounted read-only), seeds the modem's NV data from `efs` (read-only), and reboots once so the drivers load it. |
| `neo-dock(.service)`, `71-neo-dock.rules`, `gnome-desktop.service` | Docked mode: with an HDMI display on USB-C, Phosh gives way to a GNOME desktop on the TV, and comes back on undock. |
| `neo-cec@.service`, `neo-cec-recheck.*`, `neo-cec-probe`, `72-neo-cec.rules`, `neo-cec.conf` | HDMI CEC through docks that tunnel it over DP AUX: the phone claims a playback address and becomes the active source. |
| `s10e-camera.conf`, `60-libcamera-softisp.conf`, `60-neo-snapshot.gschema.override` | Camera modules and libcamera's GPU software ISP; the camera app's defaults. |
| `60-s10e-audio.conf` | WirePlumber settings for the S10e card. |
| `s10e-sleepd(.service)`, `s10e-sleepd.conf` | Puts the phone to sleep when the screen is off; see Sleep below. logind's `sleep.target` and `suspend.target` are masked on the phone. |
| `brcmfmac-hostwake.conf` | `host_wake=gpa0:7`: the Wi-Fi dongle's out-of-band wake line, so Wi-Fi stays associated through a sleep and a unicast frame wakes the phone. |
| `90-s10e-watchdog.conf`, `90-s10e-watchdog.rules` | systemd feeds the SoC watchdog (`/dev/watchdog-s10e`: softdog races it for `watchdog0`) with a 60 s timeout; a stalled SoC resets by itself. |
| `s10e-arm-reset(.service)` | Points S-Boot at the recovery partition (U-Boot) for a reset the kernel does not announce (watchdog, panic): without it such a reset boots LineageOS. |
| `s10e-wifi-revive(.service)` | Wi-Fi back when its chip drops off PCIe (a brown-out at low battery): on brcmfmac's "the device is gone", or 3 control command timeouts within 30 s (a dead chip that sends no interrupt), it reloads the PCIe controller and brcmfmac the way the screen-off sleep does (`s10e-minimal`), under the same lock, never during a call, at most 3 times in 10 min. |
| `60-hang-panic.conf`, `61-s10e-hang.conf`, `s10e-persistent.conf` | A hung task, soft or hard lockup panics and reboots after 10 s, with the trace in pstore (systemd-pstore keeps it in `/var/lib/systemd/pstore`); a persistent journal. |
| `62-s10e-wake-gesture.rules`, `63-s10e-panel-aod.rules` | Give the user's session the touchscreen's `wake_gesture` (double tap to wake) and the panel's `lpm` and `self_clock` (the AOD on the panel's own clock). |
| `s10e-input` | Synthetic taps and swipes on the touchscreen, for testing. |

Sleep (`sleepd/`)
=================

`s10e-sleepd` (C, GIO) suspends the phone to idle a few seconds after the screen goes off, whenever nothing needs
it awake, the way Android does it rather than through logind: logind's suspend targets stay masked, gsd-power's
idle suspend is set to nothing, and no program hears about a sleep, so a call that wakes the phone rings on a
screen only the call turns on. It stays awake for logind `sleep` block inhibitors, gnome-session's suspend
inhibitors, ModemManager calls, running ALSA PCMs, active kernel wakeup sources (`exynos-cpd`'s wakelocks, the
modem driver's), a few seconds after a wake, and the first two minutes after boot. With the AOD showing, an RTC
alarm wakes it every minute to draw the new time, or once an hour while the panel's own clock runs.
`/etc/s10e-sleepd.conf` has the settings; `s10e.nosleep` on the kernel command line turns it off.
`sleepd/README.md` has the rest.

Recovery zip (`zip/`)
=====================

`pack.sh IMG OUTDIR` makes `s10e-mobian-<date>.zip` for LineageOS recovery's "Apply from ADB":
LineageOS's own `update-binary` runs `updater-script`, which calls `install.sh`:

* `tools/s10e-part.c` (static, `make`) checks the GPT and, on a first install, moves the last 40 GiB of
  `userdata` into a new `linux` partition (Samsung keeps no backup GPT; the 5 MiB tail of `userdata` stays).
* `rootfs.img` goes to `linux`, U-Boot to `recovery`; then `e2fsck`, and on a first install a fresh f2fs
  `userdata` and ext4 `omr`, as Android formats them. The phone reboots into Linux.
* `build-image.sh` makes `rootfs.img` from a root file system tarball, `scrub.sh` takes out everything
  personal (accounts, keys, Wi-Fi networks, histories, location), `slim.sh` drops what the image does not need.

Display colour (`display/`)
===========================

The panel's colour comes from its own mDNIe engine, not the SoC. `s10e-dsi.c` sends and reads DSI
commands through DSIM0 from userspace (`w <bytes>`, `r <reg> <n>`); `gen.py` turns Samsung's mDNIe tables
into scripts per mode (Auto, Natural, Standard, Dynamic) and night-light levels. The panel driver loads
Natural at every power-up.

`aod/` makes the hand image for the panel's own AOD clock (`/lib/firmware/samsung/s6e3fa7-beyond0-aod-hands.bin`,
360x120 RGBA, three bands for the hour, minute and second hands): `hands-from-samsung.py` takes it out of
Samsung's GPL kernel header `s6e3fa7_analog_clock_img.h`, and `hands-clean-second.py IN OUT none` leaves the
second hand out (`line` draws it as a plain line instead of Samsung's, whose counterweight ring reads as a
second centre). `echo reload > .../self_clock` makes the driver read the file again.

Cameras (`camera/`)
===================

* `libcamera-0.7.2-s10e.patch`: the simple pipeline and software ISP changes the phone runs, against the
  0.7.2 release: the CSIS capture device, sensor helpers for the three sensors, contrast autofocus through
  the lens driver, faster AGC/AWB, denoised binning, and frame-duration control.
* `tuning/`: the software ISP's tuning files (`/usr/share/libcamera/ipa/simple/`).
* `snapshot/`: GNOME Snapshot with pinch-to-zoom and 60 fps preview. `pipewire/`: PipeWire's libcamera
  plugin honouring the requested frame rate.

Launcher and apps (`apps/`)
===========================

From the Phosh image the phone ran before VibeOS; VibeOS ships neither Phosh nor these apps.

* `neo-launcher/`: the Neo home screen for Phosh (`c/` is the C/GTK 3 launcher the image runs; `src/` is
  the older GJS one), with its schema, icon packs and parallax wallpaper support.
* `neo-settings/`: Neo Settings, a GTK 4 settings app. `neo-weather/`: the weather app and widget.
* `compass/`, `neo-browser/`: the compass and the browser (GJS).
* `phosh/debian/patches/`, `phoc/debian/patches/`: patches on Debian's Phosh and phoc 0.58.0 (the launcher
  hooks, Neo's recents, the pattern lock, the Always On Display, on the panel's own clock where it has one,
  and double tap to wake, rotation without a modeset...). `README.md` describes each one and
  how they are built; `build-debs.sh` builds the packages.

Out-of-tree modules (`modules/`)
================================

* `s10e-panel-bl`: panel brightness (AOR) over the DSIM command FIFO, as `/sys/class/backlight/s10e-panel`.
* `s10e-aud-probe`: a register probe for the audio block, for debugging.
* `s10e-dp-audio`: sound to a TV through a USB-C dock, a test module: the DisplayPort controller's audio, fed by
  PDMA0, as the ALSA card "S10eHDMI" with an "HDMI Jack". PDMA0 is not in U-Boot's device tree, so the module
  carries it as an overlay: `build.sh` compiles `dp-audio.dtso` into `dp-audio-dtbo.h` and builds the module.
* `s10e-mif-sleep`: the DRAM controller (MIF) at its lowest level while the phone sleeps (`sleep_mhz`, 421 by
  default), its old rate back on resume.
  Awake, it lowers it to `rest_mhz` (676) whenever all CPU clusters run at their lowest clock, and brings it back before one
  speeds up: about 130 mW less at rest (1654 to 1523 mW, 2 January 2027), no later frames.
* `s10e-wake-guard`: a deep sleep whose way down or up hangs ends in a restart after `guard_s` seconds (20 by default),
  by the chip's own watchdog. `test_hang` hangs the next wake, to see it. s10e-sleepd keeps deep sleep on while it is
  loaded, unless it hangs four times in a week.

Build against the kernel with `make -C <build> M=$PWD LOCALVERSION=`.

Bring-up notes (`docs/`, `modem/`, `sensorhub/`)
================================================

How each part was worked out, with the register and protocol details: display (DPU), GPU, MFC, sound
and ABOX, the cameras, the modem (IPC, shared-memory link, `cpboot.py`, `cpd.py`, trace decoders), the sensor hub
(the transport layer and SSP, and the userspace scripts `shub-s1/s2/s3.py` that proved it before the
kernel driver), the RTC, USB 3, and a survey of the sensors, cameras and NFC the phone has.

Firmware
========

None is in this repository. On the phone `s10e-firstboot` copies it from the phone's own Android; the
sensor hub patch is not on `/vendor` and comes with the release zip:

* `/lib/firmware/brcm/`: `brcmfmac4375b1-pcie.bin`, `.clm_blob`, `.txt` (Wi-Fi), the BCM4375 `.hcd`
  (Bluetooth), `bcm4775-shub.patch` (the sensor hub RAM patch, as text: Samsung's
  `bbd_patch_file_beyond.h` with the C string quoting removed).
* `/lib/firmware/`: `s5p-mfc-v13.fw`, `calliope_*.bin`, `calliope2.dt`.
