<p align="center"><img src="assets/icons/banner.png" alt="open-ftu" width="100%"></p>

# open-ftu

Open-source driver for the **M-Audio Fast Track Ultra 8R** (and the Fast Track Ultra) on modern macOS,
Apple Silicon included. The last official driver (2013) is an x86_64 kernel extension built on
IOAudioFamily, which no longer exists. open-ftu replaces it with a user-space Core Audio driver,
so it needs no kernel extension and no change to macOS security settings.

What you get:

| | |
|---|---|
| **FTUltraDriver.driver** | Core Audio driver (AudioServerPlugIn): 8 in / 8 out, 44.1 to 96 kHz, hot-plug, adjustable USB buffer |
| **FTU Mixer.app** | the hardware mixer (direct monitoring), FX (reverb/delay), meters and settings |
| **ftu-ctl** | command-line control of the installed driver: rate, USB buffer, mixer, FX, meters, presets |
| **ftu-loopback** | automated hardware self-test with loopback cables (latency, levels, mapping, dropouts) |
| **ftu-probe** | low-level USB tool that talks to the device without any driver |

Status: working on hardware.

## Install

Download `open-ftu-<version>-<commit>.dmg` from the Releases page (the newest `vX.Y.Z` release; **latest** is the development build), open it, and run **Install open-ftu.pkg**.
Builds aren't notarized yet. If macOS blocks the package, open System Settings > Privacy & Security
and click "Open Anyway". To remove everything, run **Uninstall open-ftu.command** from the disk image (it asks whether to keep your mixer presets; `--dry-run` lists what it would remove).

## Use

```sh
ftu-ctl status                      # device, rate, USB buffer, latency
ftu-ctl rate 96000
ftu-ctl usb-buffer 4                # lower latency (4..12 ms, default 5)
ftu-ctl mix show                    # 8 x 16 mixer matrix in dB
ftu-ctl mix set 1-2 in1 -6          # direct monitoring: input 1 to outputs 1 and 2 at -6 dB
ftu-ctl mix mute 1-2 in1
ftu-ctl fx program "Hall 1"; ftu-ctl fx send in1 -10; ftu-ctl fx return 1 -6
ftu-ctl mix save my-setup.txt       # text preset; `mix load` applies one (partial presets work)
ftu-ctl meters --watch
```

Hardware self-test: wire every **Out N to In N** with line-level cables, turn the input gain
knobs down and phantom power off, then run `ftu-loopback --rate all`. It records over USB
into memory, so it needs no microphone permission.

## Build

Requirements: Xcode 15 or later (or its command-line tools, plus Swift for the mixer app) and CMake 3.21 or later.

```sh
cmake --preset debug       && cmake --build --preset debug   && ctest --preset debug
cmake --preset release     && cmake --build --preset release && ctest --preset release
cmake --preset release-universal && cmake --build --preset release-universal --target installer
```

Everything lands in `build/<preset>/bin`. The installer target writes `open-ftu-<version>.pkg` and `.dmg` to
`build/<preset>/dist`. To install a local build directly (needs an admin password, and restarts
the audio service):

```sh
sudo cmake --install build/release && sudo killall coreaudiod
```

Options: `-DFTU_USB_BACKEND=darwin|libusb`, `-DFTU_BUILD_MIXER=OFF`, `-DFTU_UNIVERSAL=ON`,
`-DFTU_CODESIGN_IDENTITY="Developer ID Application: ..."` (ad-hoc signing by default),
`-DFTU_BUNDLE_ID_PREFIX=...`.

## Layout

```
core/            platform-independent C: USB protocol constants and request encoding, sample format,
                 the hardware mixer model (clamping, diffing into USB writes, text presets)
usb/             user-space USB engine (isochronous streaming with implicit feedback)
  include/ftu/     engine API, the same on every platform
  src/             backend-independent helpers
  darwin/          macOS backend: IOKit, real-time run loop, explicit frame scheduling (default)
  libusb/          portable backend (Linux, macOS fallback)
driver/macos/    Core Audio HAL plug-in, plus the property-list form of the mixer state
mixer/macos/     FTU Mixer, a SwiftUI app
tools/           ftu-ctl (command layer + Core Audio backend), ftu-probe, ftu-loopback (analysis + I/O)
tests/           unit tests (ctest), no hardware needed
installer/macos/ pkg/dmg builder, install scripts, uninstaller
assets/icons/    app/driver icon and README banner: SVG sources, renders, make-icons.sh
docs/            protocol analysis, driver design, hardware findings
```

**Windows later.** Everything in `core/` and the analysis parts of the tools is plain C and is
built and tested with MSVC in CI. A Windows port would add `usb/winusb/` (a backend for the
same engine API), `driver/windows/` (for example an ASIO driver and/or a WDM audio driver), a
Windows backend for `tools/ftu-ctl/backend.h`, and `mixer/windows/`.

## CI/CD

`.github/workflows/ci.yml` builds Debug and universal Release on macOS, runs the unit tests,
and uploads the installer as an artifact. Linux (libusb engine) and Windows (MSVC) jobs build and
test the portable core. `release.yml` builds the `.pkg`, the `.dmg`, a zip of plain binaries and
`SHA256SUMS.txt`, and publishes them:

- every push to `master` replaces the **latest** pre-release (a development build, e.g. `1.0.0+abc1234`);
- every `vX.Y.Z` tag makes a stable release of that version.

## Versioning and releases

Versions follow [SemVer](https://semver.org). Every build also carries the short commit hash as
build metadata, `1.0.0+abc1234` (`+abc1234.dirty` when built with uncommitted changes). It shows in
`ftu-ctl version`, `ftu-loopback --version`, FTU Mixer's About window, the driver's Info.plist and
the installer's title and file names.

To make a release:

1. Pick the version: patch (`1.0.1`) for fixes, minor (`1.1.0`) for new features, major (`2.0.0`) for breaking changes.
2. Set it as the default in `CMakeLists.txt` (`set(FTU_VERSION "1.1.0" ...)`) and push that to
   `master`, so development builds after the release show the new number. The release build itself
   takes its version from the tag.
3. Tag the commit on `master` and push the tag:

   ```bash
   git tag -a v1.1.0 -m "open-ftu 1.1.0"
   git push origin v1.1.0
   ```

4. Watch the **Release** workflow in the Actions tab. When it finishes, the release `v1.1.0` is on the
   Releases page with notes generated from the commits. Edit the notes there if you want.

A tag with a suffix, such as `v1.1.0-rc1`, is published as a pre-release. A failed run publishes
nothing: fix it, delete the tag (`git push origin :refs/tags/v1.1.0` and `git tag -d v1.1.0`) and tag again.

## License

GPL-3.0, see [LICENSE](LICENSE). Not affiliated with M-Audio, Avid or inMusic. "M-Audio" and
"Fast Track" are trademarks of their owners and are used here only to name the supported hardware.
