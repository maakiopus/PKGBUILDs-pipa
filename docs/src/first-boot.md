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

   The `teto-boot` installation asks whether to switch bootloader management
   to teto-boot. Accept to set `bootloader=teto` in `/boot/.autoflash` and
   generate `/boot/teto/teto.cfg`. To switch later, run
   `sudo pipa-boot-update --bootloader teto`.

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
`bootloader=teto`. Do not run `pipa-boot-update` after flashing teto but before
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

`pipa-kernel-hooks` updates the configured bootloader when the kernel,
initramfs, or cmdline changes. Select the bootloader in `/boot/.autoflash`,
or create `/boot/.external-bootloader` to manage it manually.

Each kernel has its own folder:

```
/boot/linux-pipa/
/boot/linux-pipa-dev/
```

See [Kernel and boot configuration](boot.md) for kernel selection,
`.autoflash`, teto, U-Boot, and externally managed bootloaders.
