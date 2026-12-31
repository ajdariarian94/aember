# System updates (A/B slots)

aember updates the whole system (PID 1, its services, libraries, the
board's configuration) by writing a new root file system next to the
running one and booting it on trial. If the new system doesn't come up
healthy, the device goes back to the old one by itself. Containers are not
part of it: they live on their own partition and are updated one by one
(`.aember` packages, [aember-format.md](aember-format.md), and aember-fleet).

## Disk layout

A board turns A/B on with `etc/aember/update.json` in its overlay
(`resources/<arch>/rootfs/`). `aember app pack` then writes a GPT disk
instead of the one-partition image:

| Partition (GPT name) | Holds |
|---|---|
| `aember-a` | a system (slot a): the root file system as packed |
| `aember-b` | the other slot, empty until the first update |
| `aember-data` | `/var/lib`: containers, device keys, fleet state, the A/B state |

The initramfs finds the partitions by their GPT names (`PARTNAME` in
`/sys/class/block/*/uevent`), not by a file system label: a half-written
slot has none. The kernel command line says `aember.ab` instead of
`root=...` (`aember app launch` adds it for an A/B disk by itself).

Everything the trees put under `var/lib` goes to `aember-data` at pack
time, so a system update never touches what the device keeps.

```json
{
  "slot_size_mb": 256,
  "data_size_mb": 512,
  "max_tries": 3,
  "commit_after_s": 20,
  "health_timeout_s": 180,
  "allow_unsigned": true
}
```

| Key | Default | Meaning |
|---|---|---|
| `slot_size_mb` | 256 | size of each slot (the packed file system must fit) |
| `data_size_mb` | 512 | size of the data partition |
| `max_tries` | 3 | boots a new system gets to prove itself |
| `commit_after_s` | 30 | how long it must be healthy before it's committed |
| `health_timeout_s` | 300 | a trial that isn't healthy by then is rebooted |
| `allow_unsigned` | false | accept unsigned system images (development boards) |
| `require_containers` | true | healthy means every container runs too, not only the services (one that is `disabled` on purpose is fine) |

The board must also start `aember-updated` (its `services.json`); the pack
fails otherwise, as nothing would ever commit an update.

## The state

`/var/lib/aember-slots/slots.json` (on `aember-data`), replaced atomically
(temp file, fsync, rename, fsync of the directory):

```json
{
  "primary": "a",
  "trial": {"slot": "b", "tries_left": 2},
  "booted": "b",
  "slots": {
    "a": {"state": "good", "version": "0.14.0"},
    "b": {"state": "ready", "version": "0.15.0"}
  },
  "last_event": "installed 0.15.0"
}
```

Slot states: `empty`, `writing` (garbage until finished), `ready`
(written and verified, not yet proved), `good` (committed once), `bad`
(rolled back).

## What happens when

```
aember-updated install x.aember-os
  verify signature + SHA-512           (refused: nothing changes)
  other slot := writing                (saved)
  stream rootfs.img onto it, fsync
  other slot := ready, trial = {other, max_tries}   (saved)
reboot
initramfs (every boot, libraries/root-manager PerformAbPivot)
  trial with tries left?  tries_left -= 1, boot the trial  (saved first)
  trial without tries?    slot := bad, boot the primary   ("rolled back")
  otherwise               boot the primary
  the slot doesn't mount? trial: give it up at once, boot the primary
  /usr/bin/aember fails?  on trial: reboot (uses a try), else emergency shell
aember-updated on the trial system
  healthy (every service, every container "running" in PID 1's status
  file) for commit_after_s  ->  primary := booted, trial := none ("committed")
  not healthy after health_timeout_s  ->  reboot (uses a try)
```

A hang is covered by the hardware watchdog (PID 1 feeds it only while its
loop runs): the board resets, which uses a try as well.

The transitions are pure functions in `libraries/utils/slots`
(`ChooseBoot`, `MountFailed`, `BeginWrite`, `FinishWrite`, `AbortWrite`,
`Commit`, `SwitchToPrevious`). A property test there runs thousands of
random histories (updates, healthy and broken systems, power losses at
every step, half-written slots) and checks after each step that the
primary slot is committed and really holds a working system, and that
nothing unverified is ever booted.

## System images (`.aember-os`)

The same footer as an `.aember` package (SHA-512 of the payload, Ed25519
signature, the same keys in `/etc/aember/keys/`), but signed under the
context `aember-os-v1`, so a container package never passes as a system
image or the other way round. The payload is one xz stream of a ustar tar:

```
manifest.json   {"format": 1, "version": "0.15.0", "arch": "x64-poky-linux"}
rootfs.img      the slot's ext4 file system, written to the partition as is
```

`aember app pack` writes `build/package/<arch>/<type>/aember-os-<arch>-v<V>.aember-os`
next to the disk, signed with `$AEMBER_PACKAGE_KEY` when that is set. The
device refuses an image for another architecture (`/etc/aember/release.json`,
written by the pack) or one larger than its slot.

```bash
aember os inspect build/package/x64-poky-linux/Release/aember-os-*.aember-os \
    --keys resources/x64-poky-linux/rootfs/etc/aember/keys
```

## On the device

```bash
aember-updated status                       # state, versions, install progress
aember-updated install /var/lib/x.aember-os # write the other slot (waits)
aember-updated install x.aember-os --reboot # ... and boot it
aember-updated rollback                     # boot the previous good system next
aember-updated reboot
```

The image must be on the device first (the data partition has room: it's
where aember-fleet puts downloads). The control socket is
`/run/aember-updated/control.sock` (SOCK_SEQPACKET, one JSON request per
connection: `{"op": "status" | "install" | "reboot" | "rollback"}`).

## Tests

- `libraries/utils/slots` and `services/updated` unit tests (`aember test`),
  with the property test above.
- System tests (`aember systemtest -k ab-update -k ab-rollback`):
  `ab-update` installs a signed image, reboots, checks the trial boot and
  the commit; `ab-rollback` installs an image without `/usr/bin/aember`
  and checks that every trial boot fails and reboots and the old system
  boots again once the tries are used up.

## Not yet

- Kernel and initramfs are shared by both slots. Updating them needs the
  bootloader's help (systemd-boot boot counting on x64, `tryboot` on the
  Raspberry Pi).
- The USB, Raspberry Pi and AppImage images still have one root partition.
- A whole slot is written on every update (no delta updates).
