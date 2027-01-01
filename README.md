# Quince

Runs Apple's iOS development tools on x86-64 Windows, without a macOS virtual machine.
Pure C23, Windows APIs only, no third-party libraries.

**Status: early work in progress. Xcode and the iOS Simulator do not run yet.**

| Stage | State |
| --- | --- |
| Unpack Xcode (`.xip`) and macOS (`.ipsw`) images | works |
| Mach-O and dyld shared cache loader | planned |
| arm64 to x86-64 JIT | planned |
| XNU system call and Mach IPC layer | planned |
| Command-line tools (`clang`, `swiftc`, `xcodebuild`) | planned |
| iOS Simulator runtime and display | planned |
| Xcode user interface and previews | planned |

## Design

- Guest processes are ordinary Windows processes with guest memory mapped at its original addresses.
- arm64 code is translated to x86-64. x86-64 code, such as simulator apps, is meant to run natively.
- XNU system calls, Mach ports and the services Xcode needs are reimplemented on top of NT.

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
```

You supply your own copies of Apple's software, and Apple's licence terms apply to them. None of it is included here.

LZBITMAP decoding follows the format documented by [libzbitmap](https://github.com/eafer/libzbitmap).
