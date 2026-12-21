# Tachi packages

Tachi is an Arch Linux ARM distribution for Apple Silicon Macs, built on Aurora Silicon.

Installed Tachi systems get Tachi's own packages from this page's
[aarch64 release](https://github.com/valkyr-rs/tachi-packages/releases/tag/aarch64),
which is a signed pacman repository. Some of Aurora's packages are rebuilt
here with Tachi's changes or newer code; the rest come from Aurora's own
repository.

## Connect an installed Tachi

If your Tachi doesn't get updates from here yet, open Konsole on the Mac and
run this once. It installs Tachi's signing key, adds this store ahead of
Aurora's, then updates everything to the current Tachi (pacman asks before it
changes anything). Your files and settings stay. Restart afterwards.

```sh
curl -fsSL https://raw.githubusercontent.com/valkyr-rs/tachi-packages/main/connect | sudo sh
```

After that, `sudo pacman -Syu` keeps Tachi up to date.

## Sources

`packages/` holds the build recipes (PKGBUILDs) and Tachi's changes for the
packages in the repository that are built from GPL-licensed code:

- `linux-tachi`: the Tachi kernel (Aurora's kernel with the BORE scheduler and Tachi's patches)
- `scx-tachi`: Tachi's scheduler for games
- `kwin-aurora`: Aurora's KWin with Tachi's changes
- `tachi-kwin-blur`: Tachi's window blur and rounded corners for KWin
- `tachi-focus`: app priorities that follow your windows
- `plasma-setup`: KDE's first-start setup with Tachi's look
- `tachi-plasma-look`, `plasma-theme-mokka`, `slot-ars-dark-icons`: Tachi's Plasma look, settings and icons
- `tachi-snap-pac`: snapshots before and after package changes
- `aura-tachi`, `aurora-stub-tools`, `bpftune`, `brave-origin`, `decky-loader`,
  `fex-emu-rootfs-arch`, `libva-v4l2-request-avd`, `octopi`, `purpose`,
  `qt-sudo`, `uboot-aurora`, `zed-bin`

Each recipe names where the original source is downloaded from. Each package
keeps its own licence; see the `license` line in its PKGBUILD and the licence
files shipped in the package.

The packages are signed with Tachi's key
(fingerprint BB893DC155D6EFAAC871819C4775D99DBC998688), shipped in `tachi-keyring`.
