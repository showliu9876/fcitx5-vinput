<div align="center">

# Vinput

**Voice input for Linux desktops (Fcitx5, Fcitx4, IBus) — local and cloud ASR, LLM rewriting, cross-distro packages**

[![License](https://img.shields.io/github/license/vinput-universe/vinput)](LICENSE)
[![CI](https://github.com/vinput-universe/vinput/actions/workflows/release.yml/badge.svg)](https://github.com/vinput-universe/vinput/actions/workflows/release.yml)
[![Release](https://img.shields.io/github/v/release/vinput-universe/vinput)](https://github.com/vinput-universe/vinput/releases)
[![AUR](https://img.shields.io/aur/version/fcitx5-vinput-bin)](https://aur.archlinux.org/packages/fcitx5-vinput-bin)
[![Downloads](https://img.shields.io/github/downloads/vinput-universe/vinput/total)](https://github.com/vinput-universe/vinput/releases)

[English](README.md) | [中文](README_zh.md) | [Documentation](https://vinput-universe.github.io/)

https://github.com/user-attachments/assets/5a548a68-153c-4842-bab6-926f30bb720e

</div>

## Features

- **Multi-frontend architecture** — decoupled `vinput-daemon` (`org.vinput.Daemon` D-Bus) with modular frontends for **Fcitx5** (`fcitx5-vinput`), **Fcitx4** (`fcitx4-vinput`), and **IBus** (`ibus-vinput`)
- **Two trigger modes** — tap to toggle recording, or hold to push-to-talk
- **Local & cloud ASR** — offline [sherpa-onnx](https://github.com/k2-fsa/sherpa-onnx) models or cloud providers (Doubao, Aliyun Bailian, ElevenLabs, OpenAI-compatible)
- **LLM post-processing** — error correction, formatting, translation via scenes
- **Command mode** — select text, speak an instruction, release to apply
- **GUI & CLI** — `vinput-gui` (with automatic IM environment adaptation) and `vinput` CLI
- **Cross-distro** — Arch, Fedora, openSUSE, Ubuntu/Debian, Nix, Flatpak

## Package Structure

Vinput 3.0 publishes **self-contained single packages** per input method framework (each bundles `vinput-daemon`, `vinput` CLI, `vinput-gui`, and its IM frontend). Just install the **one** package matching your desktop input method:

| Package | Input Method | Variants |
|---------|--------------|----------|
| `fcitx5-vinput` / `fcitx5-vinput-lite` | Fcitx5 | Full (local `sherpa-onnx` ASR) / Lite (cloud ASR + LLM only) |
| `ibus-vinput` / `ibus-vinput-lite` | IBus | Full / Lite |
| `fcitx4-vinput` / `fcitx4-vinput-lite` | Fcitx4 | Full / Lite (Debian 11 / Kylin V10 / UOS V20 & Arch AUR template) |

## Installation

### Fedora (COPR)

```bash
sudo dnf copr enable xifan/fcitx5-vinput-bin

# Fcitx5 (Full or Lite):
sudo dnf install fcitx5-vinput
sudo dnf install fcitx5-vinput-lite

# IBus (Full or Lite):
sudo dnf install ibus-vinput
sudo dnf install ibus-vinput-lite
```

### openSUSE Leap

Download `fcitx5-vinput` or `ibus-vinput` (or their `-lite` variants) from [GitHub Releases](https://github.com/vinput-universe/vinput/releases/latest):

```bash
sudo zypper install ./fcitx5-vinput-*.rpm
# Or for IBus:
sudo zypper install ./ibus-vinput-*.rpm
```

### Ubuntu 24.04 (PPA)

```bash
sudo add-apt-repository ppa:xifan233/ppa
sudo apt update

# Fcitx5 (Full or Lite):
sudo apt install fcitx5-vinput
sudo apt install fcitx5-vinput-lite

# IBus (Full or Lite):
sudo apt install ibus-vinput
sudo apt install ibus-vinput-lite
```

### Ubuntu / Debian (manual)

Download a single `.deb` from [GitHub Releases](https://github.com/vinput-universe/vinput/releases/latest):

```bash
# Ubuntu 24.04 / Debian 12 / Debian 11 (Fcitx5 or IBus):
sudo apt install ./fcitx5-vinput_*.deb
sudo apt install ./ibus-vinput_*.deb

# Debian 11 / Kylin V10 / UOS V20 (Fcitx4):
sudo apt install ./fcitx4-vinput_*.deb
```

### Arch Linux

Download a single `.pkg.tar.zst` from [GitHub Releases](https://github.com/vinput-universe/vinput/releases/latest) (or install via [archlinuxcn](https://www.archlinuxcn.org/archlinux-cn-repo-and-mirror/) / AUR):

```bash
sudo pacman -U fcitx5-vinput-*.pkg.tar.zst
# Or for IBus / Lite:
sudo pacman -U ibus-vinput-*.pkg.tar.zst
sudo pacman -U fcitx5-vinput-lite-*.pkg.tar.zst
```

For Fcitx4 on Arch Linux (requires `fcitx` from AUR), build `fcitx4-vinput` using `packaging/arch/PKGBUILD.fcitx4.in`.

### Nix (nixpkgs)

The Fcitx5 addon is maintained in nixpkgs as `fcitx5-vinput` (local and cloud ASR) and `fcitx5-vinput-lite` (cloud-only ASR). Choose one. These instructions cover NixOS and Home Manager when it is part of a NixOS configuration; standalone Home Manager and `nix profile` installations are outside the scope of this guide. The Home Manager definition below mirrors the unit shipped by the current Vinput release. If your nixpkgs package has not been updated to that release yet, wait for the package update or adapt the service definition to the unit shipped by the version you installed; compatibility with older package versions is intentionally out of scope. Enable Fcitx5 and add the package through `i18n.inputMethod.fcitx5.addons`:

```nix
i18n.inputMethod = {
  enable = true;
  type = "fcitx5";
  fcitx5.addons = with pkgs; [
    fcitx5-vinput # or fcitx5-vinput-lite
  ];
};
```

Adding the addon makes the package's `vinput-gui` and `vinput-daemon.service` available in the user environment. The service is not enabled automatically. Enable it once so the first recording does not hit the 5-second D-Bus timeout while ASR cold-starts.

On NixOS without Home Manager, enable the package-provided unit in your user session:

```bash
systemctl --user enable --now vinput-daemon.service
```

When using Home Manager as part of a NixOS configuration, define the unit in your Home Manager configuration instead so Home Manager owns and enables it (replace `fcitx5-vinput` with `fcitx5-vinput-lite` if you chose Lite):

```nix
systemd.user.services.vinput-daemon = {
  Unit = {
    Description = "Vinput Voice Input Daemon";
    After = [ "pulseaudio.service" "pipewire-pulse.service" ];
  };

  Service = {
    Type = "dbus";
    BusName = "org.vinput.Daemon";
    ExecStart = "${pkgs.fcitx5-vinput}/bin/vinput-daemon";
  };

  Install.WantedBy = [ "default.target" ];
};
```

### Flatpak (Fcitx5 sandboxed addon)

```bash
flatpak remote-add --if-not-exists xifan https://xifan2333.github.io/flatpak-auto/xifan.flatpakrepo

# Full version (with local sherpa-onnx runtime)
flatpak install https://xifan2333.github.io/flatpak-auto/refs/org.fcitx.Fcitx5.Addon.Vinput.flatpakref

# Lite version (cloud-only, zero local ONNX runtime)
flatpak install https://xifan2333.github.io/flatpak-auto/refs/org.fcitx.Fcitx5.Addon.Vinput.Lite.flatpakref
```

After installation, grant the extra permissions and restart Fcitx5:

```bash
flatpak override --user --socket=pulseaudio org.fcitx.Fcitx5
flatpak override --user --filesystem=xdg-config/systemd:create org.fcitx.Fcitx5
flatpak override --user --filesystem=xdg-cache org.fcitx.Fcitx5
flatpak kill org.fcitx.Fcitx5
```

### GitHub Releases

Download packages from [GitHub Releases](https://github.com/vinput-universe/vinput/releases/latest):

| Package | Applicable Systems | Notes |
|---------|--------------------|-------|
| `*ubuntu24.04_{amd64,arm64}.deb` | Ubuntu 24.04+, Linux Mint 22+ | glibc 2.39+, Qt 6; `fcitx5-vinput` & `ibus-vinput` (+ `-lite`) |
| `*debian12_{amd64,arm64}.deb` | Debian 12+ and Debian 12-based distros | glibc 2.36+, Qt 6; `fcitx5-vinput` & `ibus-vinput` (+ `-lite`) |
| `*debian11_{amd64,arm64}.deb` | Debian 11, Kylin V10/V11, UOS V20/V25, legacy Debian-based distros | glibc 2.31+, Qt 5 (`>= 5.12`); `fcitx5-vinput`, `fcitx4-vinput`, & `ibus-vinput` (+ `-lite`) |
| `*.rpm` | Fedora 43+, openSUSE Leap 15.6+ | Qt 6; `fcitx5-vinput` & `ibus-vinput` (+ `-lite`) |
| `*.pkg.tar.zst` | Arch Linux and Arch-based distros | Qt 6; `fcitx5-vinput` & `ibus-vinput` (+ `-lite`) |
| `*.flatpak` | Systems running Flatpak `org.fcitx.Fcitx5` | Sandboxed Fcitx5 addon |
| `vinput_*_linux_{x86_64,aarch64}_*.tar.gz` | Generic Linux (`x86_64` / `aarch64`) | Built on Ubuntu 24.04 baseline |

### Minimum Support Baseline & Build from Source

- **Minimum runtime baseline:** `glibc 2.31+` (`GLIBCXX_3.4.28+`), `PulseAudio` or `pipewire-pulse` (via `libpulse`), `Qt 5.12+` or `Qt 6.x`, plus any supported input method framework (`Fcitx5 >= 5.0.5`, `Fcitx4`, or `IBus`).
- **Build options:**
  - `-DVINPUT_BUILD_CORE=ON|OFF` — daemon, CLI, GUI, data, translations (default `ON`)
  - `-DVINPUT_ENABLE_LOCAL_ASR=ON|OFF` — local `sherpa-onnx` runtime (default `ON`)
  - `-DVINPUT_BUILD_FCITX5_ADDON=ON|OFF` — Fcitx5 addon (default `ON`)
  - `-DVINPUT_BUILD_FCITX4_ADDON=ON|OFF` — Fcitx4 addon (default `OFF`)
  - `-DVINPUT_BUILD_IBUS_FRONTEND=ON|OFF` — IBus engine (default `OFF`)
  - `-DVINPUT_QT_MAJOR=auto|6|5` — Qt version selection (default `auto`)

```bash
# Full core + all three frontends
sudo bash scripts/build-sherpa-onnx.sh
cmake --preset release-clang-mold \
  -DVINPUT_BUILD_FCITX5_ADDON=ON \
  -DVINPUT_BUILD_FCITX4_ADDON=ON \
  -DVINPUT_BUILD_IBUS_FRONTEND=ON
cmake --build --preset release-clang-mold
sudo cmake --install build

# Lite core + IBus frontend only
cmake --preset release-clang-mold \
  -DVINPUT_ENABLE_LOCAL_ASR=OFF \
  -DVINPUT_BUILD_FCITX5_ADDON=OFF \
  -DVINPUT_BUILD_IBUS_FRONTEND=ON
cmake --build --preset release-clang-mold
sudo cmake --install build
```

## Quick start

1. Enable and start the daemon:

```bash
systemctl --user enable --now vinput-daemon.service
```

2. Open **Vinput GUI** (`vinput-gui`) → **Resources → Models** → download and activate an ASR model (or configure a cloud ASR provider).

3. Enable your chosen frontend:

### Fcitx5 (`fcitx5-vinput`)

```bash
fcitx5 -r
```

Fcitx5 automatically loads the `Vinput` module addon. All keys can be customized in **Fcitx5 Configuration → Addons → Vinput**.

### IBus (`ibus-vinput`)

```bash
ibus restart
```

Add **Vinput Voice Input** (`vinput`) in your desktop input sources (e.g. GNOME Settings → Keyboard → Input Sources, or `ibus-setup`), then switch to it with your desktop input-method shortcut (e.g. `Super+Space`) when dictating.

### Fcitx4 (`fcitx4-vinput`)

```bash
fcitx -r
```

Fcitx4 automatically loads the global `fcitx-vinput` module addon across all active Fcitx4 input methods (no input-method switching needed).

## Key bindings

| Key | Default | Function |
|-----|---------|----------|
| Trigger Key | `Alt_R` | Tap (< 200ms) to toggle recording; hold (>= 200ms) to push-to-talk |
| Command Key | `Control_R` | Hold after selecting text to rewrite with voice command |
| Menu / Palette Key | `Shift_R` | Fcitx5: unified command palette (`/model`, `/asr`, `/scene`, `/proc`); Fcitx4 & IBus: scene selection menu |

### Inline dictation previews (Fcitx5)

To see provisional speech recognition results at the cursor, set `InlinePreview=True` at the top of `~/.config/fcitx5/conf/vinput.conf` and restart Fcitx5. This requires a provider that sends partial results. The preview changes as you speak. Only the final result is inserted.

The default is `False`. Vinput keeps the preview in the input panel when the application does not support inline preedit or another composition is active. Status messages, voice commands and candidate menus stay in the panel.

### Non-streaming previews (local offline models)

For local non-streaming `sherpa-onnx` models (such as Parakeet TDT v3 or SenseVoice), you can opt into periodic live previews while recording by configuring top-level `preview.non_streaming` in `~/.config/vinput/config.json` and restarting `vinput-daemon`:

```json
{
  "preview": {
    "multiline": false,
    "max_width": 60,
    "non_streaming": {
      "enabled": true,
      "interval_ms": 500,
      "window_secs": 10
    }
  }
}
```

The preview decodes only the most recent window of audio and is strictly provisional. When recording stops, Vinput still transcribes the full recording for the final result.

Previews are off by default (`enabled: false`), ignored for native streaming models, and run at most one job at a time. `interval_ms` is clamped to `100`–`10000` (default `500`), and `window_secs` to `1`–`30` (default `10`). On slower machines, increase `interval_ms` or shorten `window_secs` to reduce CPU usage.

## Documentation

For ASR configuration, scenes & LLM setup, CLI reference, and registry contribution guide, see the [documentation site](https://vinput-universe.github.io/).

## License

[GPL-3.0](LICENSE)

## Contributors

<a href="https://github.com/vinput-universe/vinput/graphs/contributors">
  <img src="https://contrib.rocks/image?repo=vinput-universe/vinput" />
</a>

## Sponsor

If this project has been helpful to you, feel free to support it.

<img src="https://raw.githubusercontent.com/xifan2333/xifan2333/main/assets/donate.png" alt="Donate" width="300" />
