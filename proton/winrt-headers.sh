#!/usr/bin/env bash
# Generates the C++/WinRT headers XValkyrie's Windows code includes (<winrt/...>). MSVC
# finds them in the Windows SDK; mingw-w64 has none. They are made the way the SDK's are:
# by Microsoft's cppwinrt compiler, from the metadata of the Windows API. Both are public
# and MIT licensed:
#   - cppwinrt.exe, from the Microsoft.Windows.CppWinRT package on nuget.org
#   - Windows.winmd, from github.com/microsoft/windows-rs
# cppwinrt.exe is a Windows program and runs under Wine here.
#
#   winrt-headers.sh <directory>     writes <directory>/winrt/*.h (66 MB)
set -euo pipefail

out=${1:?directory to generate into}
CPPWINRT_VERSION=3.1.261203.4
CPPWINRT_SHA256=b4ed7506ff6feb92019a8a372e37f42b7313b2f7944aa298f18e788d67ac7db2
WINMD_TAG=101
WINMD_SHA256=acca774164ef51fc894503644e1ae1305d106ba1705c6a41cf11b3639efdab92

for tool in curl unzip sha256sum wine; do
    command -v "$tool" >/dev/null || { echo "winrt-headers.sh needs $tool" >&2; exit 1; }
done
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT

fetch() { # url, file, sha256
    curl -sfL -o "$2" "$1" || { echo "could not download $1" >&2; exit 1; }
    echo "$3  $2" | sha256sum -c --quiet || { echo "$1 is not the file this was written for" >&2; exit 1; }
}
fetch "https://www.nuget.org/api/v2/package/Microsoft.Windows.CppWinRT/$CPPWINRT_VERSION" \
    "$tmp/cppwinrt.zip" "$CPPWINRT_SHA256"
fetch "https://raw.githubusercontent.com/microsoft/windows-rs/$WINMD_TAG/crates/libs/default/Windows.winmd" \
    "$tmp/Windows.winmd" "$WINMD_SHA256"
unzip -q "$tmp/cppwinrt.zip" bin/cppwinrt.exe -d "$tmp"

mkdir -p "$out"
# a prefix of its own, so that nobody's Wine settings are touched
(cd "$tmp" && WINEPREFIX="$tmp/prefix" WINEDEBUG=-all WINEDLLOVERRIDES="mscoree,mshtml=" DISPLAY= \
    wine bin/cppwinrt.exe -in Windows.winmd -out generated >/dev/null 2>&1) || true
WINEPREFIX="$tmp/prefix" wineserver -k 2>/dev/null || true
[[ -f $tmp/generated/winrt/base.h ]] || { echo "cppwinrt.exe did not generate the headers" >&2; exit 1; }
rm -rf "$out/winrt"
mv "$tmp/generated/winrt" "$out/winrt"
echo "Generated: $out/winrt ($(find "$out/winrt" -type f | wc -l) files)"
