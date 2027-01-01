# Quince

Runs Apple's iOS development tools on x86-64 Windows, without a macOS virtual machine.
Pure C23, Windows APIs only, no third-party libraries.

**Status: work in progress. Projects build from the command line and run in the iOS Simulator. Xcode opens its first window, but is not usable yet.**

| Stage | State |
| --- | --- |
| Unpack Xcode (`.xip`) and macOS (`.ipsw`) images | works |
| Mach-O and dyld shared cache loader | works |
| arm64 to x86-64 JIT, tuned for Arrow Lake | works |
| XNU system call and Mach IPC layer | enough for the tools below |
| Apple's `launchd` and core daemons | work |
| `clang`, `swiftc`, `sw_vers`, `xcodebuild` on a project | work |
| iOS 27.3 Simulator: boot, install, launch, display, touch | works, some background services crash |
| Mac windows, drawn in software, with mouse and keyboard | test apps work, needs manual set-up that `quince` does not do yet |
| Xcode user interface | opens its first window |
| Xcode previews, one Windows window per Mac window, GPU drawing | planned |

## Design

- Guest processes are ordinary Windows processes with guest memory mapped at its original addresses.
- arm64 code is translated to x86-64. x86-64 code, such as simulator apps, is meant to run natively.
- XNU system calls and Mach ports are reimplemented on top of NT. Process 1 is Apple's own `launchd`, which starts only the daemons the tools need.

Known limit: when a NaN passes through a fused multiply-add, its sign and payload can differ from Apple silicon.

## Build

Needs Visual Studio Build Tools with the Clang component and a Windows SDK.

```
build.cmd
```

## Use

```
quince unxip  <archive.xip> <dir>
quince unaea  <image.aea> <image>
quince undmg  <image.dmg> <image>
quince unapfs <image> <dir>
quince prepare <root>
quince run <root> <program> [arguments]
quince sudo <root> <program> [arguments]
quince show <root>
quince desktop <root>
quince ps <root>
quince stop <root>
```

`quince show` opens the screen of the booted simulator, where the mouse acts as a finger. `quince desktop` opens the Mac desktop. There, left Ctrl is Command, Alt is Option and the Windows key is Control.

Simulators are managed with Apple's own tool, for example `quince run <root> /Applications/Xcode.app/Contents/Developer/usr/bin/simctl list`.

Set `QUINCE_TRACE=1` to log system calls. `quince ps` shows what each thread is waiting in.

Before the first `xcodebuild`, read and accept Apple's Xcode licence with `quince sudo <root> /Applications/Xcode.app/Contents/Developer/usr/bin/xcodebuild -license`. The first run also builds the app database, which takes about half a minute.

You supply your own copies of Apple's software, and Apple's licence terms apply to them. None of it is included here.

LZBITMAP decoding follows the format documented by [libzbitmap](https://github.com/eafer/libzbitmap).
