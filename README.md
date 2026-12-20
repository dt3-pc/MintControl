

# MintControl

A modern, lightweight quick-settings and control center application for Linux Mint.

MintControl aims to bring a clean, convenient control-panel experience to the Linux desktop, inspired by the quick settings found on Android and iOS.

## Features

- **Wi-Fi** — Enable or disable Wi-Fi, scan for networks, and connect using a password.
- **Bluetooth** — Toggle Bluetooth.
- **Airplane Mode** — Quickly manage wireless connectivity.
- **Mute** — Mute or unmute system audio.
- **Notifications** — Enable or disable desktop notifications.
- **Brightness** — Adjust display brightness.
- **Volume** — Adjust system audio volume.
- **Media Controls** — Control media playback.
## Requirements

- Linux Mint (Cinnamon only)
- GTK 3
- NetworkManager
- `libnm`
- `pactl`
- `brightnessctl`
- GCC
- `pkg-config`

On Linux Mint, install the development dependencies:

```bash
sudo apt install gcc pkg-config libgtk-3-dev libnm-dev \
    network-manager pulseaudio-utils brightnessctl
```

## Build

Clone the repository:

```bash
git clone https://github.com/dt3-pc/MintControl.git
cd MintControl
```

Compile:

```bash
gcc main.c -o mintcontrol $(pkg-config --cflags --libs gtk+-3.0 libnm)
```

Run:

```bash
./mintcontrol
```

## Project Structure

```text
MintControl/
├── main.c
├── control-center.ui
├── style.css
└── README.md
```

## Goals

- Provide a simple and modern quick-settings experience.
- Keep the interface lightweight.
- Integrate with existing Linux desktop services.
- Work well with Linux Mint Cinnamon.

## License

License information will be added before the first public release.

## Disclaimer

MintControl is an independent community project. It is not an official Linux Mint application and is not affiliated with or endorsed by the Linux Mint team.

## Author

Created by **dt3**.

