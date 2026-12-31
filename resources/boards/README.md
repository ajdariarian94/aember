# Board profiles

`aember app pack --architecture <arch> --board <name>` copies
`<name>/rootfs/` over `resources/<arch>/rootfs/` (a board's file replaces
the architecture's) and packs from that. The kernel is the architecture's
one (aember-resources); a board picks the modules it loads, the opt-in
packages it ships and, on a Raspberry Pi, the device-tree overlays
(`aember rpi image --overlay`).

What belongs to one installation and not in this repository (a server's
address, its CA) comes from `--overlay <dir>`, copied over the board's files.

| Board | Arch | What |
|---|---|---|
| `rpi-zero2w-clock` | aarch64-poky-linux | The aember-clock device: Pi Zero 2 W, HDMI touch screen (USB, dwc2), Wi-Fi, Bluetooth (PAN), MAX98357A speaker, PWM backlight, DS3231. Image: `aember rpi image --overlay aember-max98357a --overlay aember-pwm-backlight --overlay aember-ds3231`. Needs aember-resources v0.1.18+ (kernel features, Zero 2 W device tree, `bluetooth`/`sound` packages). Internet over Wi-Fi (`wlan0`, networks joined on the clock kept in `/var/lib/aember-wifi`) or a phone over Bluetooth (`bnep0`); D-Bus, wpa_supplicant and bluetoothd as services. Containers: `aember-clock` (`aember-cli/run.py install -a aarch64-poky-linux ../aember` in aember-clock first); for a fleet add aember-auth and aember-fleet-agent with their `auth.json`/`fleet.json`. |
| `fleet` | any with releases of the two containers | The OS and its services, `aember-auth` and `aember-fleet-agent`, no apps: claim the device on the aember-fleet page and install its containers from there. Needs an overlay, see below. |

## The `fleet` board

Make a directory with the three files of your aember-fleet server, then pack:

```
my-fleet/etc/aember/auth/auth.json    {"server": "https://fleet.example:8443", "ca": "/etc/aember-auth/ca.pem", "name": "gateway"}
my-fleet/etc/aember/auth/ca.pem       the server's data/tls/ca.crt
my-fleet/etc/aember/fleet/fleet.json  {"release_public_key": "<the server's data/release.pub>", "arch": "x64-poky-linux", "health_seconds": 20}
```

```bash
aember app pack --board fleet --overlay my-fleet
```

For a server on this machine, `tools/fleet-device.sh` does all of this and
boots the device in QEMU.

Without a `join_token` in auth.json every device can have the same image: it
shows up on the page and waits to be claimed. Containers from the fleet must
be signed by a key in `etc/aember/keys` (the overlay can add yours).
