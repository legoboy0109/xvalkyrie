// Shadow of mingw-w64's <shlobj.h>: unlike the Windows SDK, mingw's shlobj chain never
// reaches knownfolders.h, so FOLDERID_* names are missing where host.cpp expects them
// (create_desktop_shortcut uses FOLDERID_Desktop). Pull mingw's own shlobj in, then the
// known-folder GUIDs.

#pragma once
#include_next <shlobj.h>
#include <knownfolders.h>