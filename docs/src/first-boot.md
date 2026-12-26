# First boot

> **Related articles:** [Installation guide](install.md), [Package repository](packages.md), [Tips and tricks](tips.md)

> **Note:** The image boots with a default root account: user `root`, password
> `root`. Change it right after the first login.

## Log in

Connect a USB keyboard (or the Xiaomi keyboard) and boot. A getty is started on
`tty1`. Log in as `root` with the password `root`, then change it:

```bash
passwd
```

The `alarm` account is locked.

## Grow the root filesystem

The image is smaller than the partition. Resize it once:

```bash
resize2fs /dev/disk/by-label/arch_rootfs
df -h /
```

## Network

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

## Time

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

## Keyring and update

```bash
pacman-key --init
pacman-key --populate archlinuxarm
pacman -Syu
```

The base image already includes the pipa-alarm repository in
`/etc/pacman.conf`.

## Create a user

```bash
useradd -m -G wheel,video,render,input,audio -s /bin/bash yourname
passwd yourname
pacman -S sudo
visudo   # uncomment: %wheel ALL=(ALL:ALL) ALL
```

## Desktop environment

The image is a console system. Install a desktop environment if desired, for
example:

```bash
pacman -S plasma-meta sddm
# or
pacman -S gnome gnome-extra gdm
```

On a tablet, display rotation, the on-screen keyboard and touch-friendly
scaling are relevant. See [Tips and tricks](tips.md).

## Kernel updates

`pipa-kernel-hooks` rebuilds `boot.img` and writes it to the active slot when
the kernel changes.

- Default: the hook reports the change and takes no action. Flash manually
  with `sudo /usr/bin/flashkernel.sh`.
- Automatic: `sudo touch /boot/.autoflash`
- Force a slot: write `a` or `b` into `/boot/.autoflash`
- Check the active slot: `sudo qbootctl -a`

If the system booted through teto (`bootloader=teto` in `/proc/cmdline`),
`flashkernel.sh` leaves `boot_a` and `boot_b` alone and keeps
`/boot/teto/teto.cfg` in place. See [Dual boot](dualboot.md).

The recommended dual-boot layout is Android on slot A and Linux on slot B. In
that layout, forcing `a` writes the Linux boot image over Android's, so do it
deliberately. Other layouts are possible; check which slot Android uses first.
