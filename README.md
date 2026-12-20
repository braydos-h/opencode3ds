# OpenCode for New Nintendo 3DS

[![Latest release](https://img.shields.io/github/v/release/braydos-h/opencode3ds?label=release)](https://github.com/braydos-h/opencode3ds/releases/latest)
[![Platform](https://img.shields.io/badge/platform-New%20Nintendo%203DS-red)](https://github.com/braydos-h/opencode3ds#install-from-fbi)
[![C++17](https://img.shields.io/badge/C%2B%2B-17-blue)](https://github.com/braydos-h/opencode3ds#technology-stack)
[![OpenCode Go API](https://img.shields.io/badge/API-OpenCode%20Go-teal)](https://opencode.ai/docs/console/go/)

A native homebrew coding client for the New Nintendo 3DS and New Nintendo 3DS XL. Choose **Remote Client** to control OpenCode on a PC or server. Choose **Local Agent** to use OpenCode Go with the touchscreen keyboard and SD workspace.

## Install

Download the CIA or Homebrew Launcher build from the [latest release](https://github.com/braydos-h/opencode3ds/releases/latest). Both use the same SD workspace.

### Install from FBI

Connect your 3DS to Wi-Fi, open FBI, and choose **Remote Install** → **Scan QR Code**. Scan the code and confirm the installation. It downloads the v0.3.0 CIA. Return to the HOME Menu and open **OpenCode 3DS**.

![FBI install QR for OpenCode 3DS v0.3.0](docs/images/fbi-install-qr.png)

You can also install from the SD card.

1. Copy the release file `opencode3ds.cia` to the SD card and select it using FBI’s **SD** browser.
2. Choose **Install CIA** and confirm. Return to the HOME Menu and open **OpenCode Go**. Unwrap the icon if the HOME Menu presents it as a gift. [FBI installation guide](https://wiki.hacks.guide/wiki/3DS%3AInstalling_software)
3. At startup, choose **Remote Client** or **Local Agent**. Both packages use the same app folder on the SD card.

### Run from the Homebrew Launcher

1. Copy the release file `opencode3ds.3dsx` to `/3ds/opencode3ds/opencode3ds.3dsx` on the SD card.
2. Connect the 3DS to Wi-Fi and open the app in the Homebrew Launcher. This is a Homebrew Launcher app for your existing Luma setup.
3. To work on SD files, choose **Local Agent**. Press **Y** and enter an OpenCode Console API key from a workspace with Go access. Typed keys are kept in memory until you exit. To load a key at startup, put it on a single line in `/3ds/opencode3ds/api_key.txt`. This option stores the key in plain text on the SD card.
4. Put the project files you want the model to work with in `/3ds/opencode3ds/workspace/`. The app creates this folder on first launch. It can send file contents from this folder to OpenCode Go when a coding task needs them.
5. Press **A** to send a prompt. For a quick check, try `Create hello.py that prints Hello from my 3DS.` Review the proposed contents, then press **A** to write the file or **B** to decline.

The New Nintendo 3DS XL connects to 2.4 GHz Wi-Fi and supports WPA2-PSK with AES. [Nintendo wireless compatibility](https://en-americas-support.nintendo.com/app/answers/detail/a_id/498/~/compatible-wireless-modes-and-wireless-security-types)

## Pair a remote host

1. Run `opencode pair --remote` on the PC or server you want to control. Use the managed OpenCode service. OpenCode v2.6.5 is the initial API compatibility target. [OpenCode remote access](https://opencode.ai/docs/cli/web/#remote-access)
2. In **Remote Client**, choose the pairing control and point the 3DS camera at the terminal QR code. OpenCode pairing codes can be used once and expire after five minutes.
3. Select the host, then open a known project or browse to an existing host folder. Open a session or start one in that folder.
4. Use the controls on the lower screen to read and send messages. When a session needs input, open its question or permission request to respond on the 3DS.

The host owns the files, model configuration, and session history. The 3DS displays and updates the host session over Wi-Fi. Keep the OpenCode service running to reach it from the handheld.

Paired hosts are saved in `/3ds/opencode3ds/remote_hosts.json`. That file contains access credentials in plain text. Use **Forget** in Remote Client to remove a saved host from the SD card.

Remote Client supports OpenCode questions and one-time tool approvals or denials. If OpenCode asks you to complete an external or unsupported form, use the host interface for that request.

## Local Agent

- Send coding questions and tasks to OpenCode Go using the 3DS touchscreen keyboard. Scroll through the conversation, start a new one, and cancel a pending request.
- Fetch and select available OpenCode Go chat models that support tools.
- Let the model list directories and read UTF-8 project files in `/3ds/opencode3ds/workspace/`. File contents needed for a task are sent to OpenCode Go.
- Review and approve or decline proposed file writes and directory creation on the 3DS. File replacements use a staging file and backup to help recover from interrupted writes.
- Install as a CIA for the HOME Menu or run as a `.3dsx` from the Homebrew Launcher.

Local Agent requires an OpenCode Console API key with Go access and a Wi-Fi connection. Local conversations are kept in memory while the app is open. The workspace tools support text files up to 256 KiB for reading and 64 KiB for writing. The display uses an ASCII font and substitutes `?` for other characters while preserving the original UTF-8 in files and API requests.

## Technology stack

| Component | Purpose |
| --- | --- |
| C++17 | Application, conversation handling, and SD workspace tools |
| devkitARM and libctru | Native 3DS builds, two-screen interface, keyboard, filesystem, and system services |
| OpenCode Go API | Model discovery, chat completions, and coding tool calls |
| OpenCode server API | Host pairing, project browsing, and remote session control |
| curl, mbedTLS, and zlib | HTTPS networking, certificate verification, and compression support |
| quirc | Decode OpenCode pairing QR codes on the 3DS |
| nlohmann JSON | API request and response handling |
| CMake and Ninja | Build configuration and compilation |
| MakeROM and bannertool | Optional CIA packaging and HOME Menu banner |

## Screenshots

| HOME Menu | OpenCode Go interface |
| --- | --- |
| ![OpenCode Go selected on the Nintendo 3DS HOME Menu](docs/images/home-menu-opencode-go.jpg) | ![OpenCode Go setup and touchscreen controls on the two 3DS screens](docs/images/dual-screen.png) |

## Local Agent controls

Tap a button on the lower screen or press its displayed shortcut. The upper screen shows the conversation, model picker, or file review.

| Button | Action |
| --- | --- |
| A | Open the touchscreen keyboard and enter a prompt |
| X | Fetch or select a Go coding model |
| Y | Enter a Console API key |
| Up / Down | Scroll by line or move through the model picker |
| L / R | Scroll by page. Press R in the model picker to refresh the list |
| SELECT | Start a new conversation |
| B | Cancel a request or decline a proposed change |
| START | Exit the app |

If an overwrite is interrupted, check the file’s sibling `.oc3ds-backup` and `.oc3ds-stage` files before retrying. The backup holds the original, and the stage holds the proposed replacement.

## Build from source

Install the Nintendo 3DS toolchain through devkitPro. Install the `3ds-dev` group and `3ds-curl` with `pacman` in the devkitPro Windows shell or `dkp-pacman` on Linux. You also need CMake and Ninja. [devkitARM and libctru setup](https://github.com/devkitPro/libctru#setup)

Run this from the repository in a shell with `DEVKITPRO` set.

```sh
cmake -S . -B build-3ds -G Ninja -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_TOOLCHAIN_FILE="$DEVKITPRO/cmake/3DS.cmake"
cmake --build build-3ds
```

To also build the CIA, put `makerom` and `bannertool` on your `PATH`, then configure again with `-DOPENCODE_BUILD_CIA=ON`. The build places the CIA at `build-3ds/opencode3ds.cia`. If the tools are in a separate directory, pass their full executable paths as `-DOPENCODE_MAKEROM=...` and `-DOPENCODE_BANNERTOOL=...`. [Project CTR MakeROM](https://github.com/3DSGuy/Project_CTR/releases/tag/makerom-v0.19.0) · [bannertool](https://github.com/Epicpkmn11/bannertool/releases/tag/v1.2.2)

Both packages embed their menu metadata and the Mozilla CA bundle. For a TLS certificate error, check the 3DS clock and Wi-Fi. To update the trust bundle on the device, copy the current `cacert.pem` to `/3ds/opencode3ds/cacert.pem`. [curl CA bundle](https://curl.se/docs/caextract.html)

## API and platform references

- OpenCode Go authenticates with a Console API key and uses a stable session ID per conversation. Chat and tool calls go to the Go Chat Completions endpoint. The model picker uses the Go model list and shows chat models with tools enabled. [Go documentation](https://opencode.ai/docs/console/go/) · [Harness API](https://opencode.ai/docs/console/harnesses/) · [Model catalog](https://opencode.ai/docs/console/api/models/)
- devkitARM compiles for the 3DS ARM11 CPU, and libctru provides the two-screen console, software keyboard, SD access, and socket service. curl and mbedTLS provide certificate-verified HTTPS. [3DS examples](https://github.com/devkitPro/3ds-examples) · [libctru documentation](https://libctru.devkitpro.org/) · [Homebrew Launcher](https://github.com/devkitPro/3ds-hbmenu)
- The source bundle includes [nlohmann JSON v3.12.0](https://github.com/nlohmann/json/tree/v3.12.0) and curl’s [Mozilla CA bundle](https://curl.se/docs/caextract.html) dated December 3, 2026. The JSON license notice is in the vendored header.
