set -e
cd /Library/Quince
xcode=/Applications/Xcode.app/Contents
sdk=$xcode/Developer/Platforms/MacOSX.platform/Developer/SDKs/MacOSX.sdk
finder=/System/Library/CoreServices/Finder.app/Contents
audio=/Library/Audio/Plug-Ins/HAL/Quince.driver/Contents

build() {
    "$xcode/Developer/Toolchains/XcodeDefault.xctoolchain/usr/bin/clang" -isysroot "$sdk" -std=c23 -O2 -Wno-deprecated-declarations "$@"
}

install() {
    echo "installing $1"
    work=$(mktemp -d)
    pkgutil --expand-full "$xcode/Resources/Packages/$1.pkg" "$work/package"
    ditto "$work/package/Payload" "$2"
    rm -rf "$work"
}

install XcodeSystemResources /
install MobileDevice /Library/Apple
install MobileDeviceDevelopment /Library/Apple

echo "building the Mac helpers"
mkdir -p "$finder/MacOS" "$audio/MacOS"
cp finder.plist "$finder/Info.plist"
cp audio.plist "$audio/Info.plist"
build -arch arm64 -F /System/Library/PrivateFrameworks -framework AppKit -framework ApplicationServices -framework CoreServices \
    -framework IOKit -framework IOSurface -framework SkyLight -lbsm -lobjc -o desktop desktop.c
build -arch arm64 -framework AppKit -framework ApplicationServices -framework CoreServices -lobjc -o "$finder/MacOS/Finder" finder.c
build -arch arm64e -bundle -framework CoreAudio -framework CoreFoundation -o "$audio/MacOS/Quince" audio.c
codesign -f -s - --entitlements desktop.plist desktop
codesign -f -s - "${finder%/Contents}"
codesign -f -s - "${audio%/Contents}"
