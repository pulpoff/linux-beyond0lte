Linux 7.2.15 for the Samsung Galaxy S10e, S10 and S10+ (beyond0lte, beyond1lte, beyond2lte)
============================================================================================

Mainline Linux for the Samsung Galaxy S10e (SM-G970F, codename beyond0lte, Exynos 9820). It runs the
phone on **[VibeOS](https://github.com/pulpoff/vibeos)** (Debian with Mobian's repository and VibeOS's GNOME
Shell), next to LineageOS.

**This branch, `s10-series`, adds the Galaxy S10 (SM-G973F, beyond1lte) and S10+ (SM-G975F, beyond2lte)**
with the same kernel: one Image, one module set and one configuration for all three phones; only the device
tree differs, and U-Boot picks it. The S10 and S10+ support has **not run on either phone yet**. If you have
one, please try it and report what works in an issue here (see The Galaxy S10 and S10+ below). The S10e
part is unchanged and stays on `main`.

The tree is stable **v7.2.15**, plus the Exynos 9820 work of
[chiffathefox/exynos-9820-mainline-linux](https://github.com/chiffathefox/exynos-9820-mainline-linux)
(7.2-rc2 based, rebased here onto 7.2.13), plus the S10e changes listed below. The device tree is not in
this tree: it is built into U-Boot and handed to Linux from there (see `mobian/uboot/`).

7.2.15 is the last 7.2 stable release: kernel.org has marked 7.2 end of life, and this tree stays on it.
Use the `main` branch for the S10e; updates are commits on it, one per change. The S10 and S10+ support is
on the `s10-series` branch until it has run on those phones.

Releases
========

The source of the kernel each VibeOS release ships for the Galaxy S10e is tagged here; each tag's message says
what that release's build took from it:

- `vibeos-0.1.4.3`: VibeOS 0.1.4.3, kernel release `7.2.15-s10e` (a branch off the 2026-11-12 state of `main`).
- `vibeos-0.1.5`: VibeOS 0.1.5, kernel release `7.2.15-s10e-2`.
- `vibeos-0.1.6`: VibeOS 0.1.6, kernel release `7.2.15-s10e-2` with the display modules of the update below,
  which `main` contains.

The Galaxy S10 and S10+
=======================

Same SoC, modem, Wi-Fi, sound and sensors as the S10e; the screen is the main difference. What this branch
adds for them:

* **Display:** `panel-samsung-s6e3ha9-beyond1`, the 1440x3040 command-mode AMOLEDs of the S10 ("beyond1 A3
  S0") and S10+ ("beyond2 A3 S0"). Like the S10e's panel driver, it takes the panel over lit from S-Boot and
  sends only DCS commands (sleep in/out, display on/off, brightness); it never resets the panel or switches
  its supplies. It is a module, `CONFIG_DRM_PANEL_SAMSUNG_S6E3HA9_BEYOND1=m`; the S10e does not load it.
* **DECON takes over S-Boot's picture at 1440x3040.** It reads the size S-Boot programmed instead of assuming
  the S10e's 1080x2280, and accepts only the two sizes S-Boot of the S10 family sets up.
* **Device trees** (`mobian/uboot/`): `exynos9820-beyond1lte.dts` is the S10e's device tree plus what differs
  on the S10: the model, a 1440x3040 framebuffer, the S6E3HA9 panel, a 3300 mAh battery and the SoC sleep's
  pin states where stock's S10 table differs. `exynos9820-beyond2lte.dts` is the S10's plus the S10+'s 6.4"
  panel variant and 4000 mAh battery.
* **One U-Boot for all three.** It carries the three device trees and picks one by S-Boot's bootloader string
  (G970 = S10e, G973 = S10, G975 = S10+); the one it picks is the one Linux gets. The S10e's device tree it
  builds is byte for byte the one VibeOS 0.1.8 ships.

Not there yet on the S10 and S10+:

* **Cameras are off.** The S10 adds a telephoto camera that shares the wide camera's clock, and stock powers
  the wide camera differently there.
* **No install zip.** VibeOS 0.1.8's zip is for the S10e only. A zip for the whole series, which installs the
  part for the phone it runs on, is planned.
* **The fingerprint sensor** (Qualcomm's ultrasonic sensor under the screen) sits behind Samsung's secure world,
  as the S10e's does.

The panel driver and the DECON size change are from
[bmk-keyeast/linux-beyond1lte](https://github.com/bmk-keyeast/linux-beyond1lte) (branch `s10-kvm`), with
the panel's command bytes from [butztill/s10-linux](https://github.com/butztill/s10-linux). Thank you.

**Testing on an S10 or S10+:** what we would most like to hear is whether the screen comes up and stays
lit, then touch, Wi-Fi, sound, calls and sleep. A serial or USB-rescue log of the first boot helps most when
something fails. Open an issue on this repository with the model (SM-G973F or SM-G975F) and what you saw.

New in this version
===================

The display's stall recovery. Everything below except the last point was tried on the phone on 2026-11-28,
awake and in the AOD, with real stalls and with faults injected through `exynos9820-decon-kms.fault`.

* **The picture comes back after a display stall.** Now and then DECON started no frame again after a command
  to the panel, most often at the first AOD of a boot, and the screen stayed black until a reboot. A frame
  watchdog now sees frames wanted and none started, and recovers in steps: the TE trigger armed again, the
  panel's TE switched on again, then the panel's init sequence again: INVOFF, SWRESET, and the brightness
  registers as the bootloader left them, read back to check (`panel-samsung-s6e3fa7-beyond0.recover_swreset`,
  on). On the phone a stall that came by itself healed at the third step, and an injected one was gone 1.8 s
  after it was seen, with the brightness and colours unchanged.
* **The panel's state is read back over DSI** (power mode 0Ah, display mode 0Dh, the error count 05h) after each
  change of low power mode, each clock start and each recovery, and logged. The panel sometimes answers a read
  after DECON's turnaround timeout; that late answer is now waited for and read (tested at the desk against a
  stand-in DSIM; no late answer came during the phone's tests).
* **A stuck DSI packet no longer reaches the panel half sent:** after a command timeout DECON's command FIFOs are
  emptied and the link counts as dirty, and the next upload to the panel's side RAM runs the init sequence first.
  On the phone, with a stuck packet injected before an AOD, the init sequence ran, all seven brightness registers
  read back, and the AOD clock came up as usual.
* **The AOD's clock hands go into the panel's side RAM before the first AOD:** in normal mode, between frames,
  30 s after the panel comes up (`hands_early`; 0 restores the old behaviour), not at the first AOD's clock start,
  where the upload met the stall above. A first AOD before that waits for the upload, between frames.
* **Back into the AOD after a recovery in it**, at the same level and with the clock running: in the code, not
  yet run with a stall in the AOD on this version.

The previous update, with the TV through a USB-C dock and no grey noise after the screen goes off, is commit
e4852ec3 (`vibeos-0.1.5`) in this branch's history.

What works
==========

| Part | State |
| --- | --- |
| Display | 1080x2280 AMOLED (S6E3FA7) on DECON, taken over from the bootloader; brightness through `s10e_panel_bl`; calibrated "Natural" colour (the panel's mDNIe, set by the panel driver); panel self-refresh, so an idle screen sends no frames; an Always On Display whose analog clock the panel draws and ticks by itself in its low power mode, so the phone sleeps through it |
| GPU | Mali-G76 MP12 with panfrost, OpenGL ES 3.1, DVFS 156–702 MHz (simple_ondemand) |
| Touchscreen | S6SY761, double tap to wake |
| Wi-Fi | BCM4375 B1 on PCIe, 2.4 and 5 GHz (new Exynos 9820 PCIe driver, brcmfmac support for the 4375); stays associated while the phone sleeps and wakes it for unicast traffic |
| Bluetooth | BCM4375 B1 on UART, Bluetooth LE included |
| Sound | speaker and microphones through the CS47L93 codec and CS35L41 amps; media playback drives ABOX without its DSP firmware, calls use it; a call's downlink and uplink as PCMs of their own, at the rates the modem's voice path uses, for a GSM gateway; a system sleep waits until ABOX has been idle for a few seconds (a stopgap, see Sound below) |
| Modem | Shannon CP boots from the phone's own `radio` partition; voice calls with audio, SMS, LTE data (`rmnet0`, ~47/34 Mbit/s), APN from the SIM |
| Sensors | accelerometer (screen rotation), ambient light, proximity and compass through the BCM4775 sensor hub, through suspend and resume |
| Cameras | rear wide S5K2L4 with AK7375 autofocus, rear ultra-wide S5K3P9, front S5K3J1, through a new CSIS/write-DMA driver and libcamera's software ISP (tuning in `mobian/camera/`); the wide camera's full-size modes are off for now, so its photos are cut from 2016x1134 |
| Video | MFC hardware decode: H.264, HEVC, VP9; playback carries on through an s2idle; seeking keeps the queued frames |
| DisplayPort | USB-C DP alt mode to HDMI docks: 1080p60/120 with audio, a second CRTC on DECON2, HDMI CEC through docks that tunnel it; the link is trained again when a dock drops it |
| USB | device mode (networking), host mode with hubs, USB 3 SuperSpeed through docks, Type-C orientation from the MAX77705 |
| Battery | MAX77705 charger and fuel gauge; Qi wireless charging at 5 V through the charger's WCIN input; on a 0.5 A USB port it shows as charging, as Android does; without USB PD the input limit follows the Type-C current and BC1.2 detection (up to 1.8 A), as stock does |
| Suspend | the phone sleeps (s2idle) a few seconds after the screen goes off, whenever nothing needs it awake (`s10e-sleepd`); calls, SMS, Wi-Fi, the power key, a double tap and the charger wake it. Kernel timers stop while it sleeps (a WFI idle state for suspend to idle). About 200 mA asleep with Wi-Fi associated. The SoC's own sleep state is in the kernel but not used yet (below) |
| Flash | rear flash LED as torch and flash (`white:flash`); needs a device tree node that `mobian/uboot/` does not have yet |
| NFC | the S3NRN82 probes as `nfc0` (s3fwrn5); reading tags is untested; needs device tree nodes that `mobian/uboot/` does not have yet |
| Watchdog | the SoC watchdog, fed by systemd: a stalled SoC resets by itself, and the kernel log of a panic survives in pstore |
| RAM | 5464 MiB usable, after handing four of the vendor's camera and secure carve-outs (449 MiB) back to the kernel |
| RTC | S2MPS19 real-time clock |
| Buttons | power, volume, haptics |

Not done: the wide camera's full-resolution modes (the CSIS does not filter their phase detection data yet), GPS, the fingerprint sensor (S-Boot locks its SPI bus to the secure world, so Linux cannot reach it
at all), NFC beyond the driver probing, VoLTE, IPv6 on mobile data, the front camera's tuning, everyday use of
the SoC's own sleep state (s2idle keeps the SoC's rails up, so the phone still draws about 0.7 W asleep, far
from Android's standby), CPU idle states beyond WFI (C2 hangs the SoC), the display link's power-down in the
AOD (Samsung's DOZE_SUSPEND), MFC encode, fast (10 V) wireless charging and Wireless PowerShare. The charger's BC1.2
limits are checked on a PC port only.

Known issues
============

* One kernel panic in a resume from s2idle so far (2026-11-28): "stack-protector: Kernel stack is corrupted in:
  __schedule" on a big core, right after userspace was thawed; `panic=10` restarted the phone. The cause is not
  known yet.

Installing it
=============

`mobian/zip/` builds the LineageOS recovery zip (`adb sideload`): it moves the end of `userdata` into a 40 GiB
`linux` partition, writes the root filesystem and U-Boot, formats Android's data on a first install, and
reboots into Linux. `s10e-firstboot` then copies the phone's own firmware from `/vendor` (see Firmware).

Booting it
==========

The phone keeps LineageOS. **U-Boot goes into the recovery partition**, repacked into LineageOS's
recovery image header (`mobian/uboot/repack.py`). It loads `/boot/s10e/Image`, `initramfs.cpio.gz` and
`bootargs.env` from the partition labelled `linux` (the Debian root filesystem; on the test phone it was
carved out of `userdata`) and passes its own device tree. `adb reboot recovery` or a plain `reboot` from
Linux gets there. Volume Down in U-Boot opens the menu: Mobian, Mobian with the previous kernel
(`Image.prev`), a USB rescue shell, LineageOS, download mode, console, power off.

Build with:

```
make ARCH=arm64 LLVM=1 LOCALVERSION= olddefconfig      # starting from mobian/kernel.config as .config
make ARCH=arm64 LLVM=1 LOCALVERSION= Image modules
```

The kernel release is `7.2.15-s10e-2`. Pass `LOCALVERSION=` to every make, or it gains a `+`.

Changes for the Galaxy S10e
===========================

On top of chiffathefox's Exynos 9820 tree (clocks, pinctrl, UFS, ACPM, the PMIC, simple display):

* **Display:** `drivers/gpu/drm/tiny/exynos9820-decon-kms.c` keeps the bootloader's DECON/DSIM setup and
  turns it into a real KMS device; `panel-samsung-s6e3fa7-beyond0.c`, which also loads the panel's mDNIe
  colour tables (Samsung's "Natural" mode: the bootloader leaves a violet-tinted one); simpledrm reports a DSI connector
  so the shell treats the panel as built-in. Panel self-refresh (`exynos9820-decon-kms.psr`, on by default): the TE
  trigger starts a frame only when the picture has changed, so a still screen or the AOD clock costs no frames
  between updates. A frame watchdog brings the picture back after a stall, and the panel's state is read back
  over DSI after each change of low power mode (see "New in this version").
* **Always On Display:** the panel driver's `lpm` (sysfs: 0, or 2, 10, 30 or 60 nit) puts the S6E3FA7 in Samsung's
  HLPM, where it refreshes from its own memory at a low rate and voltage; `self_clock` (`analog X Y UTCOFF [12|24]`,
  `off`, `reload`) starts the panel's own analog clock there: it draws hour and minute hands over its frame memory and
  moves them on its own timer, so the AP sleeps for hours with the time right. The hands are a firmware image
  (`samsung/s6e3fa7-beyond0-aod-hands.bin`) made from Samsung's GPL source (`mobian/display/aod/`); a PM notifier
  sets the time again after a resume. The panel's self move is a module parameter (`self_move`, off). On the
  panel's clock the AOD costs 29 mA (about 0.12 W) over the panel being off. Commands go out through DECON's
  command FIFO, and a frame's packets could land between two of them: a B0h offset then went to the frame, and
  the hands came up out of shape in the top left corner. The panel now holds DECON's frames
  (`exynos9820_decon_hold_frames()`) around its offset commands and the side RAM upload, and sends each
  clock block as one packet.
* **Touchscreen:** `s6sy761.c` gets the controller's low power mode with its double tap gesture (`wake_gesture`
  in sysfs). Userspace turns it on when it blanks the screen; the double tap comes from a second input device as
  `KEY_WAKEUP`.
* **GPU:** panfrost on the G76 (the G3D power domain stays on: re-powering it needs a secure-world
  restore that mainline does not do).
* **Wi-Fi:** `drivers/pci/controller/dwc/pcie-exynos9820.c` (root complex and PHY), and brcmfmac support
  for the BCM4375 B1, including the shared `host_cap` the v7 PCIe protocol needs before the firmware
  consumes receive buffers. The 4375's firmware takes mailbox data (D3 inform, D0 inform) as control ring
  messages, as Broadcom's dhd sends it, not through the TCM mailbox, so suspend gets its D3 acknowledgement.
  Its deep sleep requests are left unanswered: brcmfmac has no device-wake handshake to wake it again.
  The 4375's firmware has no wowl, so the dongle wakes the host over its out-of-band line instead
  (`brcmfmac host_wake=gpa0:7`, as Broadcom's `BCMPCIE_OOB_HOST_WAKE`): the link stays up through a suspend,
  wowlan "any" is on by default, and while the phone sleeps the dongle passes only unicast frames (the firmware
  answers ARP and ND) and sends the access point a keepalive every 30 s. For that suspend the radio goes to
  strict power save (PM_MAX), as the WOWL path already did, and back to its earlier mode on resume. The PCIe
  driver can be unloaded: it had no remove, and the root port stayed on the bus unmapped.
* **Bluetooth:** CMU_PERIC1 clocks for UART_BT, the USI wrapper, hci_bcm power sequencing. hci_bcm sets
  `HCI_UART_NO_SUSPEND_NOTIFIER` for the BCM4375 when it has its host-wake interrupt, as hci_h5 does, so the
  Bluetooth core no longer disconnects every link and pauses scanning before a system sleep. Built and loaded on
  the phone; that a link survives the phone's sleep is not yet verified.
* **Sound:** `sound/soc/samsung/exynos9820-abox.c` drives ABOX's DMA and routing directly for media,
  and loads its DSP firmware (calliope) for the voice path of calls; `s10e_madera.c` machine driver; CS35L41 changes for the S10e amps.
  For a GSM gateway, two more PCMs work during a call: "Call Downlink" (`hw:0,2`, capture: the far end's voice
  as the CP sends it, before anything is mixed in) and "Call Uplink" (`hw:0,3`, playback: with the "Call Uplink
  Switch" control on it goes to the CP in place of the microphones). The downlink is 16 kHz, as the CP's voice
  frames are, and the uplink takes 4 channels, as ABOX's mixer reads them.
  Power: ABOX writes CMU_AUD's controller option and Q-channel settings back after every power-up, as stock's
  pmucal does, and switches PLL_AUD0 off at runtime suspend; before, only the first AUD power-off of a boot
  completed. `s10e_madera.c` starts the codec's FLL1 and SYSCLK only while the codec's DAPM context is up (as
  tm2_wm5110 does): a running FLL held a runtime PM reference, so the CS47L93 and its core supply never powered
  down. `mfd: madera` gets system sleep callbacks (`pm_runtime_force_suspend`/`_resume`): with runtime
  callbacks only, on a bus without PM callbacks, the PM core marked the codec active after every s2idle without
  resuming it, and the next runtime suspend disabled its supply a second time ("unbalanced disables for
  vdd_codec_1p2").
  **Stopgap:** ABOX refuses a system sleep (`-EBUSY` in `.prepare`) while it is runtime-active, which is for a
  few seconds after every sound (PipeWire keeps the PCM open about 5 s, then a 3 s autosuspend); `s10e-sleepd`
  tries again a second later. Without it, a sleep in that window powered AUD off under a running ABOX, and the
  failed power-off ended in an SError panic or a hard lockup. Force-suspending ABOX stops the crash too, but the
  next stream then never starts, so the refusal stays until streams survive a sleep. A program that keeps a
  PCM open keeps the phone awake.
* **Modem:** `drivers/misc/exynos9820-cp.c`, the boot and shared-memory link to the Shannon CP. The radio
  stack runs in userspace (`exynos-cpd`, `mobian/modem/`): ModemManager talks AT over a WWAN AT bridge,
  and `exynos-cpd` translates that to Samsung IPC. The CP's mailbox interrupt is a wakeup source: every
  message from the CP keeps the phone awake for `wake_ms` (1 s), the CP's own wakelock bit holds it awake as
  long as it is set, and `exynos-cpd` holds a kernel wakelock while a call rings or is up and for 10 s after an
  SMS, as rild and Android's in-call screen do. Around every suspend the driver tells the CP that the AP sleeps
  (stock's `pda_active`), so it holds back what can wait.
* **Suspend:** suspend to idle works. Pin-controller 7 (VTS) is left out of pinctrl-exynos: it sits in a power
  domain that is off, and saving its banks in the late suspend phase stalled the SoC. genpd no longer powers on
  the domain of a runtime-suspended device in resume: on the 9820 the power-off after it failed and left MFC and
  the ISP domains half on, and the next touch of them stalled the bus. With no idle states in the DT,
  cpuidle-psci registers a WFI state with `enter_s2idle`, so suspend to idle freezes the tick and kernel timers
  (and systemd's watchdogs) stop while the phone sleeps. The USB PHY's own supplies (S2MPS19 LDO10M-12M) go
  down with it, which saves some 150 mW in every sleep. The pin controllers save and restore their banks in
  the noirq phases, and the AUD banks (gpb0-2), whose domain is off whenever ABOX is idle, are typed without
  power-down registers so that the save leaves them alone (reading them with the domain off stalled the bus).
  The policy is userspace's: `mobian/sleepd/`, which uses s2idle. With Wi-Fi associated the phone draws about
  200 mA asleep.
* **SoC sleep (in the kernel, not used yet):** `drivers/soc/samsung/exynos9820-sleep.c` offers `deep` in
  `/sys/power/mem_sleep`. The kernel arms the PMU as stock's exynos-pm and PMUCAL SYS_SLEEP do and makes a PSCI
  CPU_SUSPEND for the whole system; EL3 and the APM take the SoC down, the MIF with it when no other master holds
  it. It is off until `exynos9820_sleep.mode=3` (1 and 2 are dry runs). By default the RTC alarm and the power
  key wake it (`eint_wake`); `wakeup_int_en=0x1500` adds the modem's mailboxes, so a call or an SMS wakes it.
  debugfs shows the PMU's sleep registers and the firmware's counters. What it took for every CPU and block to
  come back:
  * PSCI CPU_OFF passes affinity level 1 for the last CPU of a power cluster, and the PMU gets the matching CPD
    hint; CMU_CPUCL2's option goes back from a CPU hotplug callback (from syscore resume it was an SError).
  * Every memblock range is cleaned to the point of coherency first (about 0.75 s): the caches do not survive.
  * The UFS host's IO coherency setting is written again on resume.
  * The PCIe link to the Wi-Fi chip is taken down with PME_Turn_Off and PERST# and trained again after the wake.
    Its pads (PERST#, CLKREQ#) are let out of retention early for that
    (`exynos9820_sleep_release_pads()`), and WLAN_REG_ON keeps its level, so the BCM4375 stays powered. In
    s2idle the link stays up as before.
  * The watchdog uses its normal suspend and resume: the SoC sleep resets the block, and one left running bites
    about 5 s after the wake.

  On battery, with Wi-Fi and the sensor hub unloaded, a 600 s sleep cost 13 mAh, about 78 mA (0.32 W), against
  about 190 mA in s2idle. It is not ready for everyday use, and `mobian/sleepd/` does not use it:
  * Entering it takes up to 8 s, between the file system sync and the freezing of userspace (s2idle: under
    0.7 s). The cause is not found yet. Power key presses in that window are lost.
  * The modem's mailbox wakes it every 10 s or so.
  * After the PERST# brcmfmac keeps the Wi-Fi firmware if it still runs (the word it posted at the top of its
    RAM is still its shared area's address) instead of a reload of about 10 s; after long sleeps Wi-Fi still
    does not come back. The sensor hub's driver has to be unbound and bound again.
  * Sound after a SoC sleep needs the stock power-down settings of the amps' and codec's reset pins in the
    device tree; `mobian/uboot/` does not have them yet, and without them the amps fail after the sleep.
* **Watchdog:** `s3c2410_wdt` knows the 9820's CLUSTER0 watchdog; U-Boot's DT has the node, and systemd feeds it.
* **RAM:** `reserved_mem_skip=<node>[,...]` hands those `/reserved-memory` carve-outs to the kernel without
  changing the boot loader's DT. The phone's `bootargs.env` frees `sec_rdx_bootdev`, `secure_camera`,
  `camera_contig` and `camera`; freeing the debug-log regions as well moved CMA and swiotlb and crashed two boots in
  five.
* **Sensor hub:** `drivers/iio/common/bcm4775_shub/`. The BCM4775 boots from ROM and needs a RAM patch on
  every power-up; the driver loads it (`brcm/bcm4775-shub.patch`, from the phone's Android), speaks
  Broadcom's transport layer and Samsung's SSP protocol on top, and exposes the accelerometer, light and
  proximity sensors as IIO devices for iio-sensor-proxy. Each sensor runs only while it is read. The
  compass is a tilt-compensated heading worked out from the hub's calibrated magnetometer and the
  accelerometer, as the triggered buffer iio-sensor-proxy expects; it appears once the hub has booted.
  `mobian/sensorhub/` has the protocol notes and the userspace scripts it was worked out with. Through a
  suspend it follows stock's handshake (an AP_SLEEP pulse, then AP_STATUS_RESUME), and when its SPI
  controller comes back from a resume clocking nothing, the driver lets the controller autosuspend and boots
  the hub again, holding the phone awake meanwhile. That recovery now starts as soon as a resume's first
  transfer fails: it used to wait for more errors, a transfer that worked in between cleared the count, and
  the thread then polled without end with a wakeup source held, so the phone never slept and ran hot.
  The hub's GNSS engine is a misc device, `/dev/bcm4775-gnss`: one record per read() or write(),
  [RPC id][payload], with RPC 28 (GNSS on and off) and 30 going to the chip and 31 coming back; one opener at a
  time, and closing it with GNSS on switches GNSS off. On the phone the device node is there, and the
  accelerometer, light, proximity and compass all still reach iio-sensor-proxy. A position fix needs a GNSS host
  engine that is not part of this tree, and none is claimed here.
* **USB:** `drivers/usb/typec/max77705.c` (Type-C port and orientation); the USB 3 DRD PHY for the
  Exynos 9820 with orientation-aware lane setup; dwc3 quirks stock sets in GUSB3PIPECTL (elastic buffer
  mode, U-state exit in P1-P3, failed U1/U2 exit to Recovery).
* **Video:** MFC v12 decode in s5p-mfc. After a system sleep the wakeup path writes MFC_CLOCK_OFF (0x7120)
  = 0 with RISC_ON, as the init does on v10 and later (and = 1 after the sleep command, as the vendor driver
  does): an s2idle in the middle of a video left the MFC dead until the last instance closed. A real-time
  decode with an s2idle in it now plays through. Waiting for ABORT at a STREAMOFF drops the context's work bit,
  so try_run() no longer clears the interrupt flags first, and the capture planes are grown to whole lines of
  one height that is also reported (GStreamer's v4l2 pool sizes frames from bytesperline and the height).
* **Flash LED:** `drivers/leds/flash/leds-s2mpb02.c`, the S2MPB02's flash LED as a flash class LED
  (`white:flash`): torch through its brightness (12 steps of 20 mA, up to 240 mA), flash through `flash_strobe`
  (150-1250 mA, up to 1 s), the ceilings Samsung's kernel uses on this board. It is an MFD cell of the s2mpb02
  regulator driver. The device tree in `mobian/uboot/` does not have its node yet.
* **NFC:** the S3NRN82 (`s3fwrn5-i2c`) on hsi2c_20, which is USI08 in its USI configuration (CMU_PERIC1 gets
  its clocks); its 26 MHz reference is the PMU's CLKOUT1, which `exynos-clkout` now offers. s3fwrn5 asks for
  its firmware without the user-mode helper fallback, which stalled every power-up for 60 s; without the file
  the chip runs the firmware in its flash. The chip probes as `nfc0`; reading tags is untested. The device
  tree in `mobian/uboot/` does not have its nodes yet.
* **Cameras:** `drivers/media/platform/samsung/exynos9820-csis/` (MIPI CSI-2 receivers, the PHYs and the write
  DMA, as a V4L2 capture device), `drivers/media/i2c/s5k3p9.c` (data-driven: S5K2L4, S5K3P9 and S5K3J1, with
  register tables), AK7375 changes for the wide camera's lens (powered only while the camera streams), the S2MPB02/S2MPB03 camera PMICs, and CMU_ISPPRE.
  libcamera's simple pipeline and software ISP do the rest (`mobian/camera/libcamera-0.7.2-s10e.patch`).
  The S5K2L4's 4032-wide modes carry phase detection data on virtual channel 1, which the CSIS does not drop
  yet, so `s5k3p9` offers them only with `full_modes=1`; the selection rectangles still describe the whole array.
* **DisplayPort:** `drivers/gpu/drm/tiny/exynos9820-dp.c` (link controller, AUX, EDID, training, CEC over AUX)
  as a bridge on a second CRTC (DECON2) in `exynos9820-decon-kms.c`; DP alt mode and HPD in `max77705.c`.
* **USB hubs:** dwc3 on the 9820 resets GFLADJ with REFCLK_LPM_SEL set while no 24 MHz reference is there, so the
  xHCI frame counter ran almost 3x too fast and every hub failed to enumerate; the bit is cleared now.
* **Power:** MAX77705 charger and MAX17042-family fuel gauge changes, including the WCIN input the IDT
  wireless receiver feeds (selected, limited to 820 mA after a ramp from 480 mA as stock does, reported
  as online). Without a PD contract the input limit is the Type-C current the source advertises or what the
  chip's BC1.2 detection found (a charging port 1.5 A, a dedicated charger 1.8 A), as stock's cable table has it.
  A supplied battery that is not full reports Charging even while a 0.5 A port cannot keep up
  with the screen (`max17042_battery.supplied_is_charging`), as Android shows "charging slowly". When the
  charger changes state too often in a short window the input limit steps down 100 mA (to 500 mA at the least)
  until the cable is pulled: stock does this on each AICL interrupt. S2MPS19 RTC
  and 32 kHz clock over ACPM; Exynos 9820 PMU and power domains.

Firmware
========

None is in this tree. On the phone, `s10e-firstboot` copies it from the phone's own Android
(`/vendor/firmware`) on the first boot: the BCM4375 Wi-Fi firmware, CLM blob and NVRAM, the Bluetooth `.hcd`,
`s5p-mfc-v13.fw`, and the ABOX `calliope_*` and audio files. The sensor hub patch
(`bbd_patch_file_beyond.h` in Samsung's kernel source, converted to text) is not on `/vendor`, so the release
zip carries it. The modem image is read from the `radio` partition at boot. The AOD's hand image is made from
Samsung's GPL kernel source by `mobian/display/aod/` (hour and minute hands only: `hands-clean-second.py ... none`)
into `/lib/firmware/samsung/s6e3fa7-beyond0-aod-hands.bin`; without it the AOD shows the time as text.

mobian/
=======

The userspace half: U-Boot's boot menu and the S10e device tree, the initramfs init, the kernel config,
the services and configuration the hardware needs on Debian with Mobian's repository, the sleep daemon, the
camera stack, and the recovery zip, Neo launcher and apps of the Phosh image the phone ran before VibeOS. See
`mobian/README.md`.

`mobian/` is as it was in the 7.2.13 release (2026-11-03), apart from `kernel.config`, which is now the 7.2.15
configuration the phone runs (it has `CONFIG_EXYNOS9820_SLEEP` and the flash LED driver). Its device tree
therefore still lacks the flash LED and NFC nodes and the stock power-down pin settings mentioned above.
