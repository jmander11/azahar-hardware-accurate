# Azahar, hardware-strict fork

Azahar with opt-in hardware diagnostics, fault checks and test inputs. Without a strict setting,
none of the checks changes execution. Development branch: `hardware-accurate`.

| Environment variable | Effect |
|---|---|
| `AZAHAR_STRICT_ALL=1` | Enable the hardware checks below with their normal severity and an SD file budget of 20; does not drop 1024-wide primitives, inject lifecycle input, record coverage, fail performance counters, or escalate cache warnings. Rendering can differ by a few pixels from a run without checks, repeatably and with no check reporting; keep separate reference pictures |
| `AZAHAR_STRICT_ALIGN=1` | Abort on misaligned LDM/STM, LDRD/STRD, VFP, and word LDREX/STREX/SWP accesses. Covers the JIT only, not the interpreter, and checks `LDREXD`/`STREXD` for 4-byte rather than 8-byte alignment |
| `AZAHAR_STRICT_ALIGN_COVERAGE=FILE` | Also record which such instructions ran (code below 4 MiB) |
| `AZAHAR_STRICT_WRITE=1` | Abort when the CPU writes the process's own code or read-only data; debugger and loader writes are exempt |
| `AZAHAR_STRICT_UNMAPPED=1` | Stop on CPU reads, writes or execution on unmapped pages; diagnose invalid HLE buffer accesses without claiming a CPU fault. MMIO pages a title maps through its exheader are not emulated and also stop |
| `AZAHAR_STRICT_PICA_ATTR_STRIDE=1` | Warn when vertex loader components (including alignment/padding) do not describe the stride |
| `AZAHAR_STRICT_PICA_CMDLIST=1` | Stop on invalid command segment shape/packet bounds; warn on an 8-byte but not 16-byte-aligned base or missing effective FINALIZE. A list in memory the GPU cannot see is rejected earlier and not reported here |
| `AZAHAR_STRICT_PICA_L4_VRAM=1` | Warn on an L4 texture in VRAM on unit 1 |
| `AZAHAR_STRICT_PICA_TEX_BINDING=1` | Warn on an enabled draw texture with a zero address |
| `AZAHAR_STRICT_PICA_FB_READ=1` | Warn on a color-writing, unblended COPY draw with color reads disabled |
| `AZAHAR_STRICT_PICA_FINITE=1` | Warn on nonfinite shader uniform uploads and vertex inputs |
| `AZAHAR_STRICT_PICA_MOVA=1` | Warn on adjacent executed MOVA instructions in a traced vertex shader |
| `AZAHAR_STRICT_PICA_OUTMAP=1` | Warn on executed vertex shader exports inconsistent with the live output map (non-GS pipeline) |
| `AZAHAR_STRICT_EXTENT=1` | Drop primitives with clipped window vertices reaching 1024; otherwise retain upstream viewport wrapping. Matches hardware for a quad that spans a 1024-wide target, but is too strict for large scenes that hardware does draw, so it is not part of `ALL` |
| `AZAHAR_STRICT_CACHE=1` | Warn on potentially dirty CPU inputs to a device or potentially stale CPU reads of device output in FCRAM; conservative 32-byte residency model, not actual cache timing |
| `AZAHAR_STRICT_CACHE_STOP=1` | Explicitly turn possible cache-coherency hazards into emulator stops; never enabled by the aggregate switch |
| `AZAHAR_STRICT_TRANSFERS=1` | Withhold PPF for documented invalid tiled display format pairs and texture-copy sizes/gaps |
| `AZAHAR_STRICT_GX_QUEUE=1` | Apply documented queue halt/resume bits and reject submissions blocked by pending PPF/PSC work; exact busy result word not known. With GPU timing simulation off, transfers finish at once, so busy is rarely seen |
| `AZAHAR_STRICT_GX_RING=1` | Warn above the 15-slot shared GSP ring capacity; cannot inspect a private application queue |
| `AZAHAR_STRICT_SD_OPEN_LIMIT=N` | Share a budget of N simultaneous raw SD file objects; FS opens at capacity return `0xD860466C`; not a measurement of the full FS module budget |
| `AZAHAR_STRICT_PMU=1` | Report SVC 0x3E as unavailable with the generic unimplemented result; no fabricated performance counts. Real hardware implements it, so this is not part of `ALL` |
| `AZAHAR_STRICT_APT_SCRIPT=close,open,home` | Explicitly inject lid/HOME notifications at the given emulated milliseconds after application enable; `0` omits an action. No real sleep or HOME Menu emulation |
| `AZAHAR_WIDE_CAPTURE=1` | 800 pixel wide top screen in RPC screenshots. Without it, screenshots of 800-pixel-wide output are 400 wide |
| `AZAHAR_BOOT_CAPTURE=DIR` | Save the first LCD frames (RGB8 framebuffers only) |
| `AZAHAR_COMMAND_CAPTURE=DIR` | Save GPU command lists and transfers for offline checking |
| `AZAHAR_TEXTURE_TRACE=DIR` | Trace texture filter state for 8 frames once `DIR/arm` exists (800 wide mode) |
| `AZAHAR_PIXEL_TRACE_OUT`, `_ARM`, `_SIZE`, `_POINTS` | Trace chosen pixels through one frame's draws (OpenGL) |

The dynarmic change is on this repository's
`dynarmic-on-master` branch, used as the submodule source.

These changes were written with AI assistance. Upstream's AI policy restricts such code: do not submit it there.

---

![Azahar Emulator](https://azahar-emu.org/resources/images/logo/azahar-name-and-logo.svg)

![Current Release](https://img.shields.io/github/v/release/azahar-emu/azahar?label=Current%20Release)
![Current Prerelease](https://img.shields.io/github/v/release/azahar-emu/azahar?include_prereleases&label=Current%20Prerelease)

![GitHub Downloads](https://img.shields.io/github/downloads/azahar-emu/azahar/total?logo=github&label=GitHub%20Downloads)
![Google Play Downloads](https://playbadges.pavi2410.com/badge/downloads?id=io.github.lime3ds.android&pretty&label=Play%20Store%20Downloads)
![Flathub Downloads](https://img.shields.io/flathub/downloads/org.azahar_emu.Azahar?logo=flathub&label=Flathub%20Downloads)
![CI Build Status](https://github.com/azahar-emu/azahar/actions/workflows/build.yml/badge.svg)

**Azahar** is a free and open-source high level Nintendo 3DS emulator for PC and mobile devices. Our goal is to give 3DS owners a place to enjoy their library of titles with improvements to the original hardware, such as higher resolutions, modern controllers or save states. The emulator also serves as a debugging hub for homebrew developers and as a research and preservation platform for the 3DS ecosystem.

The project continues the legacy of **Citra** and is actively developed by a community of contributors.

*Azahar is not affiliated with or endorsed by Nintendo.*

# Installation

### Windows

Azahar is available as both an installer and a zip archive.

Download the latest release in your preferred format from the [Releases](https://github.com/azahar-emu/azahar/releases) page.

If you are unsure of whether you want to use MSVC or MXE, use MXE.

---

### MacOS

To download a build that will work on all Macs, you can download the `macos-universal` build on the [Releases](https://github.com/azahar-emu/azahar/releases) page.

Alternatively, if you wish to download a build specifically for your Mac, you can choose either:

- `macos-arm64` for Apple Silicon Macs
- `macos-x86_64` for Intel Macs

---

### Android

There are two variants of Azahar available on Android, those being the Vanilla and Google Play builds.

The Vanilla build is technically superior, as it uses an alternative method of file management which is faster, but isn't permitted on the Google Play store.

For most users, we currently recommended downloading Azahar on Android via the Google Play Store for ease of accessibility:

<a href='https://play.google.com/store/apps/details?id=io.github.lime3ds.android'><img width='180' alt='Get it on Google Play' src='https://raw.githubusercontent.com/pioug/google-play-badges/06ccd9252af1501613da2ca28eaffe31307a4e6d/svg/English.svg'/></a>

Alternatively, you can install the app using Obtainium, allowing you to use the Vanilla variant:
1. Download and install Obtainium from [here](https://github.com/ImranR98/Obtainium/releases) (use the file named `app-release.apk`)
2. Open Obtainium and click 'Add App'
3. Type `https://github.com/azahar-emu/azahar` into the 'App Source URL' section
4. Click 'Add'
5. Click 'Install', and select the preferred variant

If you wish, you can also simply install the latest APK from the [Releases](https://github.com/azahar-emu/azahar/releases) page.

Keep in mind that you will not recieve automatic updates when installing via the APK.

---

### Linux

The recommended format for using Azahar on Linux is the Flatpak available on Flathub:

<a href='https://flathub.org/apps/org.azahar_emu.Azahar'><img width='180' alt='Download on Flathub' src='https://dl.flathub.org/assets/badges/flathub-badge-en.png'/></a>

Azahar is also available as an AppImage on the [Releases](https://github.com/azahar-emu/azahar/releases) page.

# Build instructions

Please refer this repository's [wiki](https://github.com/azahar-emu/azahar/wiki/Building-From-Source) for build instructions

# How can I contribute?

### Pull requests

If you want to implement a change and have the technical capability to do so, we would be happy to accept your contributions.

If you are contributing a new feature, it is highly suggested that you first make a Feature Request issue to discuss the addition before writing any code. This is to ensure that your time isn't wasted working on a feature which isn't deemed appropriate for the project.

After creating a pull request, please don't repeatedly merge `master` into your branch. A maintainer will update the branch for you if/ when it is appropriate to do so.

### Language translations

Additionally, we are accepting language translations on [Transifex](https://app.transifex.com/azahar/azahar). If you know a non-english language listed on our Transifex page, please feel free to contribute.

> [!NOTE]
> We are not currently accepting new languages for translation. Please do not request for new languages or language variants to be added.

### Compatibility reports

Even if you don't wish to contribute code or translations, you can help the project by reporting game compatibility data to our compatibility list.

To do so, simply read https://github.com/azahar-emu/compatibility-list/blob/master/CONTRIBUTING.md and follow the instructions.

Contributing compatibility data helps more accurately reflect the current capabilities of the emulator, so it would be highly appreciated if you could go through the reporting process after completing a game.

# Minimum requirements

Below are the minimum requirements to run Azahar:

### Desktop

```
Operating System: Windows 10 (64-bit), MacOS 13.4 (Ventura), or modern 64-bit Linux
CPU: x86-64/ARM64 CPU (Windows for ARM not supported).
     Single core performance higher than 1,800 on Passmark.
     SSE4.2 required on x86_64.
GPU: OpenGL 4.3 or Vulkan 1.1 support
Memory: 2GB of RAM. 4GB is recommended
```
### Android

```
Operating System: Android 10.0+ (64-bit)
CPU: Snapdragon 835 SoC or better
GPU: OpenGL ES 3.2 or Vulkan 1.1 support
Memory: 2GB of RAM. 4GB is recommended
```

# What's next?

We share public roadmaps for upcoming releases in the form of GitHub milestones.

You can find these at https://github.com/azahar-emu/azahar/milestones.

# Join the conversation

We have a community Discord server where you can chat about the project, keep up to date with the latest announcements, or coordinate emulator development.

Join at https://discord.gg/4ZjMpAp3M6
