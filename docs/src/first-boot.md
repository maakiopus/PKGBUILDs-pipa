# First boot

> **Related articles:** [Installation guide](install.md), [Package repository](packages.md), [Tips and tricks](tips.md)

> **Note:** The image boots with a default root account: user `root`, password
> `root`. Change it right after the first login.

## 1. Log in

Connect a USB keyboard (or the Xiaomi keyboard) and boot. A getty is started on
`tty1`. Log in as `root` with the password `root`, then change it:

```bash
passwd
```

The `alarm` account is locked.

## 2. Grow the root filesystem

The image is smaller than the partition. Resize it once:

```bash
resize2fs /dev/disk/by-label/arch_rootfs
df -h /
```

## 3. Network

NetworkManager is preinstalled. Use `nmtui` for network configuration:

```bash
systemctl enable --now NetworkManager
nmtui
```

In `nmtui`, choose **Activate a connection** to join Wi-Fi or bring up
Ethernet. **Edit a connection** manages saved profiles. `nmcli` is the
scriptable equivalent, and `iwd` (`iwctl`) is a lighter alternative.

### dhcpcd

`dhcpcd` is included as an alternative. Connect a USB-C Ethernet adapter or use
USB tethering from an Android phone:

```bash
dhcpcd
ping -c1 1.1.1.1
```

Stop `dhcpcd` before starting NetworkManager: `systemctl disable --now dhcpcd`.

## 4. Set the time

pipa's RTC is not writable, so the image uses `swclock-offset`. After the first
network connection, wait approximately 15 seconds for NTP to set the clock.

To set the clock manually:

```bash
sudo timedatectl set-ntp false
sudo timedatectl set-time 'YYYY-MM-DD HH:MM:SS'
sudo timedatectl set-ntp true
```

`timedatectl` shows the current time, time zone and NTP state. pacman rejects an
obviously incorrect date.

## 5. Initialize the keyring and update

```bash
pacman-key --init
pacman-key --populate archlinuxarm
pacman -Syu
```

The base image already includes the pipa-alarm repository in
`/etc/pacman.conf`.

## 6. Add the teto boot menu (recommended, dual-boot only)

If you installed Linux alongside Android (slot B), install teto now. It adds a
boot menu for choosing Android or Linux. Skip this step for single-boot installs.

1. Install teto and the kernel hooks:

   ```bash
   sudo pacman -S teto-boot pipa-kernel-hooks
   ```

2. Check that the Linux files teto will load are present:

   ```bash
   ls -l /boot/linux-pipa/Image /boot/linux-pipa/initramfs.img \
     /boot/linux-pipa/dtbs/qcom/sm8250-xiaomi-pipa.dtb \
     /boot/linux-pipa/cmdline.txt
   ```

3. Back up the current `boot.img`, then flash teto to `boot_b` (the command asks
   for confirmation):

   ```bash
   sudo teto-flash-bootloader
   ```

4. On the tablet, reboot to fastboot: power off, then hold **Volume Down + Power**.
   Then, from the connected computer, set slot B active and reboot:

   ```bash
   fastboot set_active b
   fastboot reboot
   ```

   The teto menu appears. Select Android or Arch Linux. If it does not appear,
   select slot A from fastboot and check the backup before trying again.

   > **Note:** Use fastboot to activate slot B. Older `qbootctl` versions have
   > corrupted the GPT; do not use it for this step.

After the first Linux boot through teto, `/proc/cmdline` contains
`bootloader=teto`. Do not run `flashkernel.sh` after flashing teto but before
that first reboot through its menu.

## 7. Create a user

```bash
useradd -m -G wheel,video,render,input,audio -s /bin/bash yourname
passwd yourname
pacman -S sudo
visudo   # uncomment: %wheel ALL=(ALL:ALL) ALL
```

## 8. Install a desktop environment

The image is a console system. Install a desktop environment if desired, for
example:

```bash
pacman -S plasma-meta sddm
# or
pacman -S gnome gnome-extra gdm
```

On a tablet, display rotation, the on-screen keyboard and touch-friendly
scaling are relevant. See [Tips and tricks](tips.md).

## 9. Kernel updates

`pipa-kernel-hooks` (installed with `device-xiaomi-pipa`) handles boot image
updates when the kernel, initramfs, firmware, or cmdline changes.

Every kernel installs into its own folder:

```
/boot/linux-pipa/
  Image
  Image.gz
  initramfs.img
  cmdline.txt
  dtbs/qcom/sm8250-xiaomi-pipa.dtb
```

Only the pipa DTB is built and packaged; other vendor DTBs are skipped.

### Which kernel boots

With one kernel installed, updates apply to it with no prompt.

With more than one kernel installed (for example `linux-pipa` and
`linux-pipa-dev`), `flashkernel.sh` asks which kernel to flash and whether to
set it as primary when run from a terminal. Setting primary records
`kernel=<name>` in `/boot/.autoflash` and updates the `default` entry in
`/boot/teto/teto.cfg`. Editing `.autoflash` directly sets the hook's primary
kernel; an existing `default` in `teto.cfg` is preserved so manual menu choices
are not overwritten.

Without a terminal, the hook keeps the current primary from `.autoflash`, then
falls back to the running kernel and finally the first installed kernel. It
never guesses a new primary.

### `/boot/.autoflash`

The file is optional. Its format is one setting per line:

```
kernel=linux-pipa
slot=a
```

| Setting | Behaviour |
|---|---|
| `kernel=<name>` | Primary kernel and default teto entry |
| `slot=a` / `slot=b` | Auto-flash that boot slot on updates |
| Empty file | Auto-flash the active slot (legacy behaviour) |
| `a` / `b` on a line | Auto-flash that slot (legacy behaviour) |

Legacy `.autoflash` files with a single `a`/`b` or a bare kernel name are
migrated automatically to `kernel=<name>` / `slot=<a|b>` on the next hook run.

A file containing only `kernel=<name>` sets the primary without enabling auto
flashing. When auto flashing is off, updates still generate `/boot/boot.img`;
run `sudo /usr/bin/flashkernel.sh` to flash it, or add `slot=a` (or `slot=b`)
to `/boot/.autoflash`.

### With and without teto

- With teto installed, `flashkernel.sh` keeps `/boot/teto/teto.cfg` in sync with
  the installed kernels. It preserves `timeout`, `pass_fbcon_rotate`,
  custom entries, and the title/description of managed entries, and only
  rewrites its own managed entries when they change. If a user entry already
  uses a managed id, it is left untouched instead of duplicated or replaced;
  managed entries are sanity-checked for exactly one entry per kernel and
  valid paths before the config is written.
  The default config boots the selected entry after `timeout 3` seconds;
  set `timeout 0` to wait for a key press instead.
- With `bootloader=teto` in `/proc/cmdline`, hooks never write `boot_a` or
  `boot_b`; teto reads the files from `/boot/<kernel>/` on the next boot.
- Without teto, hooks build and optionally flash `boot.img` as described above.
  Teto is optional: installing `pipa-kernel-hooks` alone uses the default
  `flashkernel.sh` path.
- If teto is installed but the current boot did not start through it, auto
  flashing refuses to overwrite `boot_b` so the bootloader is not destroyed.
  Boot through teto, or confirm interactively to overwrite `boot_b`.

> **Warning:** Changing `cmdline.txt` under `/boot/<kernel>/` changes the
> command line only for that kernel. Edit the folder of the kernel you boot.

On upgrade from the old flat layout, `flashkernel.sh` moves a modified
`/boot/cmdline.txt` (or `/boot/cmdline.txt.pacsave`) into the installed kernel
folders once, so display rotation and other cmdline edits survive.
