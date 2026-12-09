# kshare-linux

Share your Linux screen through a **Horion HG-2S** wireless presentation dongle (the "KShare" USB transmitter, USB ID `022b:3001`).

The vendor only ships Windows and macOS apps. `kshare` is a small, from-scratch Linux sender that speaks the dongle's USB protocol, worked out from the macOS app for interoperability.

> Unofficial. Not affiliated with or endorsed by Horion. "KShare" and "HG-2S" are used only to say which hardware this works with.

## Features

- Screen video to the receiver: hardware H.264 from the GPU via `gpu-screen-recorder`, about 0.2 s end-to-end delay
- Desktop audio (AAC) to the receiver's speakers
- Follows the receiver's quality requests (1080p, or 900p on weak links)
- Touch on the receiver's display works as a touchscreen out of the box (Linux `hid-multitouch`)
- No root needed (udev rule), clean stop on Ctrl-C

## Requirements

- Linux with a Wayland compositor or X11 that `gpu-screen-recorder` supports (tested on Arch + Hyprland)
- [`gpu-screen-recorder`](https://git.dec05eba.com/gpu-screen-recorder/about/), `ffmpeg`, PulseAudio or PipeWire (`pactl`)
- An HG-2S dongle paired with its receiver

## Install

### Arch Linux

```sh
git clone https://github.com/atasanbratan/kshare-linux
cd kshare-linux
makepkg -si
```

This installs `/usr/bin/kshare`, the udev rule and an app-launcher entry. Replug the dongle afterwards.

### Other distributions

```sh
make
sudo install -Dm755 kshare /usr/local/bin/kshare
sudo install -Dm644 70-kshare.rules /etc/udev/rules.d/70-kshare.rules
sudo udevadm control --reload
```

Then replug the dongle.

## Usage

```sh
kshare            # share the first monitor, with audio
kshare -f 30      # 30 fps instead of 15
kshare -n         # no audio
kshare -m HDMI-A-1   # pick a monitor (or "portal" to choose in a dialog)
kshare -b 6000    # video bitrate in kbit/s
kshare -x         # software x264 encoder (higher delay; use if the picture breaks)
kshare -v         # print every message from the dongle
```

Press Ctrl-C to stop sharing. On Hyprland, the monitor is detected with `hyprctl`. Elsewhere, pass `-m`.

## How it works

`gpu-screen-recorder` captures the screen and encodes H.264 on the GPU. `kshare` splits the stream into NAL units and sends each one to the dongle over its vendor HID interface. Audio comes from the default sink's monitor through `ffmpeg` as AAC/ADTS.

### Protocol notes

The vendor HID interface uses usage page `0xff00`, report ID 8 and 4096-byte reports. Each message is split into chunks with a 32-byte header:

| offset | size | field |
|---|---|---|
| 0 | 1 | report ID (`0x08`) |
| 1 | 1 | message type |
| 2 | 6 | magic `"HENGAI"` |
| 8 | 2 | sequence number (per message) |
| 10 | 2 | chunk count |
| 12 | 2 | chunk index |
| 14 | 2 | payload length in this chunk (≤ 4064) |
| 16 | 16 | zero |
| 32 | … | payload |

All integers are little-endian.

| type | direction | meaning |
|---|---|---|
| `0x00` | → dongle | hello (OS name, user name, screen size) |
| `0x03` | → dongle | start video `{0x1c, 1, w, h, 0, 1, 0}` / stop (all zero) |
| `0x04` | → dongle | exit |
| `0x0b` | → dongle | one H.264 NAL unit with a `00 00 00 01` start code |
| `0x0c` | → dongle | one AAC ADTS frame |
| `0x66` | both | heartbeat (about once a second) |
| `0xc9` | → dongle | "TV data"; subtype `0x200c` = audio format (AAC-LC 44.1 kHz stereo) |
| `0x65` | ← dongle | status: receiver name, receiver IP, link and "showing" flags |
| `0x68` | ← dongle | firmware version |
| `0x6b` | ← dongle | quality request: receiver display size and quality level |

## Troubleshooting

- **`cannot open /dev/hidrawN: Permission denied`**: the udev rule isn't installed, or the dongle wasn't replugged afterwards.
- **Green picture with stripes** (`-x` mode only): the receiver decodes one slice per frame. `kshare` already forces this; keep `sliced-threads=0`.
- **`receiver not connected`**: the dongle isn't paired with, or can't reach, its receiver. Pair it with the receiver as the manual describes.

## License

MIT. See [LICENSE](LICENSE).
