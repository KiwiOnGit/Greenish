# Greenish

**iOS 8.0 on iPhone 5s, full-screen at native iPhone 17 resolution (`1206×2622 @3x`) with an iOS 11-style gesture bar.**

Greenish is a fork of [Purplish](https://github.com/olliemunday/Purplish) focused exclusively on running a modified full-screen iPhone 5s iOS 8.0 image that feels like iOS 8 released on a modern iPhone 17:

- **iPhone 5s iOS 8.0 only, edge-to-edge full screen** (no 3D bezel or device carousel).
- **Native device resolution**: automatically matches the host iPhone's native screen pixels and scale (`1206×2622 @3x`, `402×874 pt`, `460 ppi` on iPhone 17; also configurable via `GREENISH_SCREEN_W`, `GREENISH_SCREEN_H`, `GREENISH_SCREEN_SCALE`, `GREENISH_DOT_PITCH`).
- **iOS 11 / iPhone X-style Gesture Bar (`ui/Sources/GestureBar.swift` + `apprt/ios/guest/greenish_ui.c`)**:
  - Bottom home indicator pill with fluid drag/rubber-band animation and haptics.
  - Swipe up from bottom → Home / Unlock.
  - Swipe up and hold → App Switcher (double-Home).
  - Swipe left/right along the bottom bar → App Switcher / Quick Switch.
  - Swipe down from top-right corner → Control Center (disables bottom-edge Control Center grabber conflict).
  - Double-tap top-center (Dynamic Island area) → Greenish Settings sheet.
- **Full iOS 8 hardware & jailbreak features**:
  - **Camera passthrough**: arm64 `H6ISP.mediacapture` / `H1ISP.mediacapture` plugin + `AppleH1CamIn` / `AppleJPEGDriver`.
  - **Microphone passthrough**: `n51ap` built-in mic DataSources (`inpt*=imic/smic/fmic`) + `audio_codec_records`.
  - **Location & Compass**: `locationd` NMEA GPS seeding and `CLMagnetometer` enabled on iOS 8+.
  - **Rotation**: CoreMotion accelerometer & gyro passthrough with portrait-locked host view so iOS 8 rotates natively.
  - **Cydia / Jailbreak repos**: APT config (`99greenish` disabling expired `Valid-Until` & 2014 TLS root CA rejections), pre-seeded `cydia.list` with working repos (BigBoss, ModMyi, ZodTTD, LukeZGD, InvoxiPlayGames, Karen's repo), and `syslogd-wrap` enabled for iOS 8.

---

<h2 align="center">Upstream Purplish</h2>

<br>

Purplish brings back the iPhone as it used to be. It boots real iOS inside an
app on a modern iPhone, from the very first iPhone OS 1.0 to iOS 8: the lock
screen, the Home screen, the built-in apps and the App Store games of the time.

Point it at an Apple firmware file and Purplish builds the system for you on
the device. Then slide to unlock, press the Home button and use it like the
phone you remember. Install old `.ipa` apps and play them again.

Purplish uses JIT to run at full speed on most devices, with full graphics
performance for games.

Not every app works yet, but most do. Each update makes it more stable.

<table align="center">
  <tr>
    <td align="center"><img src="demos/picker-iphone.png" width="240" alt="Device picker with the original iPhone"><br><sub>Pick a phone</sub></td>
    <td align="center"><img src="demos/picker-iphone5.png" width="240" alt="Device picker with the iPhone 5"><br><sub>iPhone 5, iOS 6.1.3</sub></td>
    <td align="center"><img src="demos/home-iphoneos2.png" width="240" alt="iPhone OS 2.0 Home screen on the 3D iPhone 3G"><br><sub>iPhone 3G, iPhone OS 2.0 in 3D</sub></td>
  </tr>
  <tr>
    <td align="center"><img src="demos/home-ios6.png" width="240" alt="iOS 6 Home screen on the iPhone 5"><br><sub>iOS 6 Home screen</sub></td>
    <td align="center"><img src="demos/siri.png" width="240" alt="Siri answering a question on iOS 6"><br><sub>Siri</sub></td>
    <td align="center"><img src="demos/weather.png" width="240" alt="Weather app showing a live London forecast"><br><sub>Weather</sub></td>
  </tr>
</table>

## Devices and iOS versions

Pick a phone in the device carousel, then its iOS version. Each phone has its
own 3D model, in its original colours.

### Stable

| Device | iOS versions |
| --- | --- |
| iPhone 3GS | 6.1.3, 6.1.6 |
| iPhone 4 | 6.1.3 |
| iPhone 4S | 6.1.3 |
| iPhone 5 | 6.1.3, 6.1.4 |

### Beta

These boot to the Home screen and most built-in apps open, but expect more
broken apps than on iOS 6.1.3.

| Device | iOS versions |
| --- | --- |
| iPhone (2007) | 1.0, 3.0 |
| iPhone 3G | 2.0, 2.2.1, 3.0 |
| iPhone 3GS | 3.0, 3.1.3, 4.3.5, 5.1.1 |
| iPhone 4 | 4.0, 4.2.1, 4.3.5, 5.0, 5.1.1, 7.1.2 |
| iPhone 4S | 5.0, 5.1.1 |
| iPhone 5 | 7.1.2 |
| iPhone 5s | 7.0.1, 7.1.2, 8.0 (64-bit) |

## What works

- **Apps from the App Store era.** Install `.ipa` files on any version from
  iPhone OS 2 on. Apps that need a newer iOS than the one running are refused
  with a message instead of crashing.
- **Siri** on the iPhone 5 (iOS 6) and iPhone 4S (iOS 5.1.1). Hold the Home
  button and ask out loud: your phone's speech recognition hears you, and
  Purplish answers in place of Apple's old Siri servers, including share
  prices and how the markets are doing.
- **Weather, Stocks and Maps** work again on iOS 6, with live forecasts, quotes,
  map tiles and search from free public sources.
- **Your location and heading.** Your phone's GPS and compass feed the guest, so
  Maps and the Compass app follow you.
- **Camera** on iOS 6: preview, photos into the Camera Roll, front and back.
  Video recording is not supported yet.
- **Microphone** for Voice Memos, Voice Control and Siri.
- **Motion**: the accelerometer and gyroscope come from your phone.
- **Touch ID** on the iPhone 5s: enrol a finger, unlock and set a passcode.
- **Old movies and music** play on iPhone OS 1 to 3, including the video
  decoder and AAC audio.
- **Secure websites** work on old Safari: Purplish brings an up-to-date list of
  trusted certificates.
- **Jailbreak tools**: file owners and permissions, `setuid` programs and `#!`
  scripts behave as on a jailbroken phone, so tools like Terminal run.
- **Faster start-up**: system code is compiled once and shared between apps.

## Demos

- [Demo 1](demos/demo1.mp4)
- [OpenGL ES demo](demos/demo-gl.mp4)

## Requirements

- iPhone or iPad on **iOS 17.4 or later**, or **iOS 16** with the TrollStore release or, on a rootless
  jailbreak (palera1n, Dopamine), the `.deb` installed with Sileo
- JIT, which Purplish needs to run. Use one of:
  - the built-in JIT helper: choose your pairing file in **Settings > JIT**
    (needs LocalDevVPN on)
  - [StikDebug](https://github.com/StikDebug/StikDebug/)
  - a jailbreak, TrollStore or LiveContainer that already gives JIT

So far Purplish has been tested on an iPhone 16 Pro (iOS 27). The TrollStore
release is fully tested on an iPhone 8 Plus (iOS 16.7.16, jailbroken with
palera1n), where performance is reasonable. It should run best
on an iPhone 15 Pro or newer. Older devices may hit problems. If yours does,
please [open an issue](https://github.com/olliemunday/Purplish/issues) so it
can be fixed.

## Building

To build the iPhone app yourself, see [BUILDING.md](BUILDING.md). In short:

```sh
tools/fetch-external-sources.sh
apprt/ios/build.sh install
```

## App not working?

[Open an issue](https://github.com/olliemunday/Purplish/issues) and tell us
which app is broken. Please include:

- the app's name and version (the exact `.ipa` you used)
- your Purplish version
- your device model and iOS version
- the Purplish log from the boot that went wrong

With the exact versions we can test the same app and fix it.

### Getting the log

1. If Purplish crashed or closed, open it again. Do this right away: each
   launch keeps only the last run's log.
2. Tap the gear button (or **⋯ > Settings** while iOS is running).
3. Tap **Share Log** and save or send the file, then attach it to the issue.

The log holds this session and the run before it, so a crash is still in it
after you reopen the app.

<br>

## Credits

Purplish stands on the work of these projects:

| Project | Used for |
| --- | --- |
| [dynarmic](https://github.com/azahar-emu/dynarmic) by MerryMage, Azahar fork | ARM CPU recompiler |
| [StikJIT](https://github.com/StikDebug/StikJIT) ([MPL-2.0](https://www.mozilla.org/MPL/2.0/)) | Built-in JIT helper |
| [Speex](https://github.com/xiph/speex) | Siri audio decoder |
| [Open-Meteo](https://open-meteo.com) · [Yahoo Finance](https://finance.yahoo.com) · [Esri](https://www.arcgis.com) · [Photon](https://photon.komoot.io) / [OpenStreetMap](https://www.openstreetmap.org/copyright) | Weather, Stocks, map tiles and search |
| [qemu-ios](https://github.com/devos50/qemu-ios) | OpenGL ES bridge (GPL-2) |
| [PowerVR Native SDK](https://github.com/powervr-graphics/Native_SDK) | PVRTC texture decoder |
| [XNU](https://github.com/apple-oss-distributions/xnu) | Kernel reference |
| ["IPhone 1"](https://skfb.ly/pnDSq) by Sketcher, [CC BY 4.0](https://creativecommons.org/licenses/by/4.0/) | iPhone 2G 3D model (adapted) |
| [Boost](https://www.boost.org) · [GLib](https://gitlab.gnome.org/GNOME/glib) · [zlib](https://zlib.net) · [bzip2](https://sourceware.org/bzip2/) | Support libraries |

The App Store's catalog uses this data:

| Source | Used for |
| --- | --- |
| [Internet Archive](https://archive.org) | The app files, from its community collections of iOS apps |
| [Wayback Machine](https://web.archive.org) | Apple's App Store charts from late 2012, and app pages from the time (descriptions, screenshots, ratings, reviews) |
| [AppArchiveIcons](https://github.com/olliemunday/AppArchiveIcons) | App icons |
| [iTunes Search API](https://performance-partners.apple.com/search-api) | Matching apps to their App Store ids |

App names, descriptions, screenshots and reviews belong to their developers and reviewers.

Made by Ollie Munday.

<br>

<p align="center">
<sub>Purplish ships no Apple software. You supply your own firmware and apps.<br>
iPhone and iOS are trademarks of Apple Inc. Purplish is not affiliated with Apple.</sub>
</p>
