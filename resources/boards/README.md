# Board profiles

`aember app pack --architecture <arch> --board <name>` copies
`<name>/rootfs/` over `resources/<arch>/rootfs/` (a board's file replaces
the architecture's) and packs from that. The kernel is the architecture's
one (aember-resources); a board picks the modules it loads, the opt-in
packages it ships and, on a Raspberry Pi, the device-tree overlays
(`aember rpi image --overlay`).

| Board | Arch | What |
|---|---|---|
| `rpi-zero2w-clock` | aarch64-poky-linux | The aember-clock device: Pi Zero 2 W, HDMI touch screen (USB, dwc2), Wi-Fi, Bluetooth (PAN), MAX98357A speaker, PWM backlight, DS3231. Image: `aember rpi image --overlay aember-max98357a --overlay aember-pwm-backlight --overlay aember-ds3231`. Needs aember-resources v0.1.18+ (kernel features, Zero 2 W device tree, `bluetooth`/`sound` packages). Internet over Wi-Fi (`wlan0`, networks joined on the clock kept in `/var/lib/aember-wifi`) or a phone over Bluetooth (`bnep0`); D-Bus, wpa_supplicant and bluetoothd as services. Containers: `aember-clock` (`aember-cli/run.py install -a aarch64-poky-linux ../aember` in aember-clock first); for a fleet add aember-auth and aember-fleet-agent with their `auth.json`/`fleet.json`. |
