# Quince

Runs Xcode and the iOS Simulator on x86-64 Windows, without a macOS virtual machine.
Pure C23, Windows APIs only, no third-party libraries.

**Status: work in progress.** You can open a project in Xcode, edit it, build it, run it in the simulator, tap in it, debug it with breakpoints and preview it in the canvas.

| Part | State |
| --- | --- |
| Install from Apple's macOS `.ipsw` and Xcode `.xip` | one command |
| arm64 to x86-64 translator, tuned for Arrow Lake | works |
| XNU system calls, Mach messages, `launchd` and the daemons the tools need | work |
| `xcodebuild`, `swiftc`, `clang`, `simctl` and the other command-line tools | the ones tried work |
| iOS 27.3 Simulator: boot, install, launch, display, touch | works, some background services crash |
| Xcode: editor, build, run, breakpoints, variables, previews | works, the debug gauges stay at zero |
| Mac windows | each one is its own Windows window, drawn in software |
| Mac menu bar | at the top of the screen while a Mac window is active |
| Light and dark theme, network, sound | follow Windows |
| "Show in Finder", folders and web links | open in File Explorer and your browser |
| GPU drawing | planned |

## Design

- Guest processes are ordinary Windows processes with guest memory mapped at its original addresses.
- arm64 code is translated to x86-64. Code from Apple's system libraries is translated once, then shared by all processes and kept between runs.
- XNU system calls and Mach ports are reimplemented on top of NT. Process 1 is Apple's own `launchd`, which starts only the daemons the tools need.

Measurements are in [bench/RESULTS.md](bench/RESULTS.md).

Known limit: when a NaN passes through a fused multiply-add, its sign and payload can differ from Apple silicon.

## Build

Needs an Arrow Lake processor, Visual Studio Build Tools with the Clang component and a Windows SDK.

```
build.cmd
```

## Install

You need macOS 27.3.1 for Apple silicon (`UniversalMac_27.3.1_26C91_Restore.ipsw`), Xcode 27.3 (`Xcode_27.3.xip`), about 60 GB of free space and a Windows account that may create symbolic links (Developer Mode).

```
quince install <macos.ipsw> <xcode.xip> <root>
```

This takes about ten minutes.

Then read and accept Apple's Xcode licence:

```
quince sudo <root> /Applications/Xcode.app/Contents/Developer/usr/bin/xcodebuild -license
```

## Use

```
quince desktop <root>
quince run <root> /usr/bin/open -a Xcode
```

`quince desktop` shows the windows of Mac programs. In them, left Ctrl is Command, Alt is Option and the Windows key is Control.

| Command | Purpose |
| --- | --- |
| `quince run <root> <program> [arguments]` | run a Mac program |
| `quince sudo <root> <program> [arguments]` | run it as the Mac's root user |
| `quince show <root>` | show the screen of a simulator booted with `simctl`, where the mouse acts as a finger |
| `quince ps <root>` | list processes and what each thread is waiting in |
| `quince stop <root>` | stop everything |
| `quince setup <root>` | repeat the set-up after updating Quince |

Set `QUINCE_TRACE=1` to log system calls.

You supply your own copies of Apple's software, and Apple's licence terms apply to them. None of it is included here.

LZBITMAP decoding follows the format documented by [libzbitmap](https://github.com/eafer/libzbitmap).
