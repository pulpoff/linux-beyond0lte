# s10e-powercap: less heat, less drain

Caps the clock of each CPU cluster and of the GPU, and lets the Wi-Fi doze. A lower clock needs a lower
voltage in the same step, so the power falls faster than the speed (power goes roughly with f times V²). The caps
are not measured on the phone yet; the numbers in the config are a first guess.

- `/etc/s10e-powercap.conf`: the caps in kHz. Empty leaves a part alone.
- `s10e-powercap.service`: applies them at boot, after `s10e-gpu-load`.
- `60-s10e-wifi-powersave.conf`: `wifi.powersave = 3` in NetworkManager.

Trade-off: sustained heavy work (compiles, video encode, big games) runs slower. Raise a cap, or set it
empty, if that matters more. Check the current values with
`cat /sys/devices/system/cpu/cpufreq/policy*/scaling_max_freq`.

Install: `mobian/powercap/install.sh root@phone`.
