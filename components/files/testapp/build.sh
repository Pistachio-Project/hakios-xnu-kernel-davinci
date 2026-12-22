#!/bin/bash
# HakiosInstallTest: the small application that tests installing through installd (components/files/install.m), built here
# from main.m and Info.plist with the Darwin toolchain of darwin/userland/env.sh (needs the kernel's cross compiler, as the
# other programs of darwin/userland do). Nothing is downloaded. The IPA it writes is not signed: tools/ipa.py prepare
# signs it with a team (rcodesign), checks it, and install sends it:
#
#   tools/ipa.py install components/files/testapp/obj/HakiosInstallTest.ipa ADDRESS
#
# Output: components/files/testapp/obj/HakiosInstallTest.ipa (not committed: obj/ is built output)
set -euo pipefail
HERE=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
source "$HERE/../../../darwin/userland/env.sh"
OBJ=$HERE/obj
rm -rf "$OBJ"
mkdir -p "$OBJ/Payload/HakiosInstallTest.app"
# arm64, not arm64e: a third-party app is plain arm64 (whether installd takes an arm64e one is UNCONFIRMED), so the
# linker env.sh chose stays and only the architecture changes; no pac_strip
ARM64=${DYN//-arch arm64e/-arch arm64}
$ARM64 -fobjc-arc -framework Foundation -framework UIKit -lobjc -o "$OBJ/Payload/HakiosInstallTest.app/HakiosInstallTest" "$HERE/main.m"
cp "$HERE/Info.plist" "$OBJ/Payload/HakiosInstallTest.app/Info.plist"
(cd "$OBJ" && zip -qr HakiosInstallTest.ipa Payload)
echo "build.sh: $OBJ/HakiosInstallTest.ipa ($(du -k "$OBJ/HakiosInstallTest.ipa" | cut -f1) KB, unsigned)"
