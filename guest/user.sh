set -e
defaults write com.apple.universalaccess reduceTransparency -bool true
/System/Library/Frameworks/CoreServices.framework/Frameworks/LaunchServices.framework/Support/lsregister -f /System/Library/CoreServices/Finder.app
/System/Library/CoreServices/pbs -flush
/System/Library/CoreServices/pbs -update
