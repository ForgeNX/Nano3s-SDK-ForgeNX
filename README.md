# Canaan SDK (canaan_sdk_for_linux)

## About this branch (`ForgeNX`)

ForgeNX's build of the firmware for the Avalon Nano 3S. It is built on Scott Walter's `nan1` branch
(MMFP Solutions, described below), which is built on Canaan's open SDK. It is not made, tested or
supported by Canaan, and ForgeNX is not affiliated with Canaan. Use it at your own risk, and please
do not report problems with it to Canaan.

What `ForgeNX` adds on top of `nan1`:

| Change | Detail |
|---|---|
| Stratum V2 | Pool URLs of the form `stratum2+tcp://host:port/<authority key>` connect over Stratum V2, encrypted, after checking the pool's key. For the ForgeNX Mesh, use the Stratum V2 address from the engine's Mesh settings. `stratum+tcp://` pools work as before. Code: `apps/miner/miner_core/stratum/sv2.c`, `sv2_noise.c`, with libsecp256k1 v0.7.1 (MIT) in `apps/miner/third_party/secp256k1`. |
| USB Ethernet | ASIX AX88179/178A (such as the TP-Link UE306) and AX88772 adapters, and CDC Ethernet and NCM adapters, in the USB port. |
| ForgeNX logo | On the wallpaper screen, the boot screen, the clock face and the web pages. Canaan's TRADEMARKS.md does not allow its logos to be used without permission, so they are replaced. |
| SSH by key only | The image's root password is public, so SSH accepts keys only. The serial console still accepts the password. |

Downloads: [Releases](https://github.com/ForgeNX/Nano3s-SDK-ForgeNX/releases), with
`forgenx-nano3s-<version>.aup` (the in-place update), `forgenx-nano3s-<version>.kdimg.gz` (the
flash image) and `SHA256SUMS`. Install instructions: <https://forgenx.io/nano3s/>.

To build it, run `git checkout ForgeNX` before `./build.sh setup`. Everything in the `nan1` notes
below (the first install is a flash that erases calibration, later versions install in place, the
published signing key) applies to this branch too.

## About this branch (`nan1`)

This is an unofficial, modified build of Canaan's SDK firmware for the Avalon Nano3s. It is not made,
tested or supported by Canaan. The `main` branch of this fork is Canaan's code unchanged; the changes
below exist only on `nan1`. Use it at your own risk: please do not report problems with it to Canaan.

What `nan1` changes:

| Change | Detail |
|---|---|
| Target temperature | New `fantarget` setting: the fan holds a temperature you choose, from 50 °C up to the work mode's own target (Low 80, Medium 85, High 90). Proposed to Canaan, not merged. |
| Blocks found | The API reports the number of blocks found; upstream always reports 0. Proposed to Canaan, not merged. |
| Ships activated | A freshly flashed unit skips the activation step. |
| 24-hour clock | The LCD shows time as `HH:MM:SS` with no AM/PM. |
| Pool user agent | The miner identifies itself to the pool as `Nano3s/A3197S`. |
| Wallpaper screen | With no wallpaper uploaded, the wallpaper screen shows the MMFP Solutions logo. Replace `product/k230/miner/avalon-home/nano3s/files/lcd_img/screen_pic/logo_b.png` (240 × 240 PNG) with your own before building. |

Set the target temperature over the REST API (see [Upgrade](#upgrade) for the token), with a number or
`auto`; it is not kept across a reboot:

```sh
curl -sk -X POST https://<miner_ip>:8443/api/v1/fan -H "Token: <token>" \
  -H 'Content-Type: application/json' -d '{"command":"fantarget","parameter":"set,85"}'
```

Before you flash:

- **Build this branch, not `main`:** clone this fork and run `git checkout nan1` before
  `./build.sh setup`.
- **The first install is a flash, and it erases the unit's calibration.** Each work mode calibrates
  again the first time it runs, about an hour per mode, and the work mode cannot be changed while that
  runs. Going back to factory firmware is another flash and another calibration.
- **Later versions install in place.** Once a unit runs this firmware, upload the new `.aup` as
  described under [Upgrade](#upgrade); calibration, pools and settings are kept.
- **This is a debug build signed with a published key.** Anyone who has the web password can install
  firmware on the unit, and that password starts as `admin`. Change it, and keep the miner on a
  trusted network.

The rest of this file is Canaan's README.

---

Canaan SDK (canaan_sdk_for_linux) is a Yocto/OpenEmbedded SDK that builds the Linux firmware of the
Avalon Miners on the Canaan K230 RISC-V SoC. It holds the Canaan Yocto layers with the K230 patches,
U-Boot, OpenSBI and Linux as Git submodules, the miner applications and the host-side tests.
The board boots from SPI-NAND with A/B slots: ROM → SPL → U-Boot 2025.07 → OpenSBI 1.7 →
Linux 6.6.36 → root file system → miner applications.

Supported products: Avalon Nano3s (`./build.sh nano3s`).

## Build

```sh
git clone https://github.com/Canaan-Creative/canaan_sdk_for_linux.git
cd canaan_sdk_for_linux
./build.sh setup             # once
./build.sh nano3s
```

The build writes the flash image `build/images/<name>.kdimg.gz` and the OTA package
`build/images/<name>.aup`; `<name>` is described in
[docs/BUILD.md](docs/BUILD.md#output-images). Build options:
[docs/BUILD.md](docs/BUILD.md).

The default build is a debug image with root login `root`/`root` and sshd.
The committed OTA signing key is public; production firmware needs a key pair of its own
([docs/miner/KEYS.md](docs/miner/KEYS.md)).

## Flash

Run `gunzip -k build/images/<name>.kdimg.gz`, hold the BOOT button while powering the board, and
write `build/images/<name>.kdimg` to SPI-NAND with `kburn -m nand` or the K230 burning tool,
as [Avalon_Nano3s](https://github.com/Canaan-Creative/Avalon_Nano3s#31-flash-image) describes.
Flashing replaces the factory firmware; a unit that does not boot is recovered only by reflashing.

## Upgrade

Upload `build/images/<name>.aup` on the Upgrade page of `https://<miner_ip>/` (login
`admin`/`admin`), or run `apps/miner/tools/mmupgrade build/images/<name>.aup <miner_ip> [password]`
(the password preferably in `$MMUPGRADE_PASS`), which takes a token from
`https://<miner_ip>:8443/api/v1/token` and uploads to `https://<miner_ip>:8443/api/v1/upgrade`
([docs/miner-web/MINER-WEB.md](docs/miner-web/MINER-WEB.md#mmupgrade)). The miner writes the
inactive A/B slot and reboots into it.

The `:4028` API accepts connections without authentication and only reads. Settings change on the
web pages or through the HTTPS REST API on ports 443 and 8443, which needs the web login or a token
([docs/miner-web/MINER-WEB.md](docs/miner-web/MINER-WEB.md#rest)). Keep miners on a trusted network.

## Documentation

| Document | Contents |
|---|---|
| [docs/BUILD.md](docs/BUILD.md) | build flow, Docker, output images |
| [docs/BOOT.md](docs/BOOT.md) | boot sequence, SPI-NAND A/B layout, slot selection, image header check |
| [docs/CROSS-LAYER-RULES.md](docs/CROSS-LAYER-RULES.md) | A/B layout, OTA, U-Boot environment, miner API, factory defaults, watchdog |
| [docs/TESTING.md](docs/TESTING.md) | host tests, their requirements and results |
| [docs/miner/KEYS.md](docs/miner/KEYS.md) | OTA and API signing keys |
| [docs/miner/MINER.md](docs/miner/MINER.md) | miner architecture and external interfaces |
| [docs/miner-web/MINER-WEB.md](docs/miner-web/MINER-WEB.md) | web server: ports, authentication, routes, REST API |
| [CHANGELOG.md](CHANGELOG.md) | changes per version |
| [CONTRIBUTING.md](CONTRIBUTING.md) | how to contribute |
| [docs/HOWTO-NANO3S.md](docs/HOWTO-NANO3S.md) | Nano3s how-to: activation, pools, reboot, mining state and hash rate over the API |

## Support

- Questions, bug reports and other inquiries: the repository's issue tracker, or e-mail
  linux-sdk@canaan-creative.com.
- Official website: https://www.canaan.io

## License

Unless a file states otherwise, the Canaan-authored software in this repository is licensed under
the [MIT License](LICENSE).

- Third-party components and their licenses are listed in [NOTICE](NOTICE); their license texts are
  in [third-party-license/](third-party-license/).
- Copyright licenses do not grant trademark rights; see [TRADEMARKS.md](TRADEMARKS.md).
- Whoever redistributes a built image must provide the corresponding source of its GPL and LGPL
  components, or a written offer for it, and keep the license texts in
  `/usr/share/common-licenses/`.
