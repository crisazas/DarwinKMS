#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later

# Builds the app-mode bridge daemon (guest/appd, arm64e, iOS SDK) into
# build/guest-appd/idroid-appd, ad hoc signed with its entitlements.
set -e
cd "$(dirname "$0")/.."
O=build/guest-appd
mkdir -p "$O"
xcrun -sdk iphoneos clang -arch arm64e -miphoneos-version-min=27.0 -O1 -g -Wall -fobjc-arc \
  -framework Foundation guest/appd/idroid-appd.m -o "$O/idroid-appd"
rm -rf "$O/idroid-appd.dSYM"
codesign -f -s - --entitlements guest/appd/entitlements.plist "$O/idroid-appd" 2>/dev/null
ls -l "$O/idroid-appd"
