// Shadow of mingw-w64's <wrl.h>: theirs comments out implements.h/event.h because it only
// ships the nano-COM subset, while the Windows SDK version (which XValkyrie's code targets)
// includes all four. Ours re-adds the missing two from our local stubs. Include order below
// mirrors the SDK layout; everything else delegates to mingw's own headers.

#ifndef _WRL_H_
#define _WRL_H_

#include <wrl/client.h>
#include <wrl/implements.h> // our stub: RuntimeClass<> over wsl/wrladapter's RuntimeClassImpl
#include <wrl/module.h>
#include <wrl/event.h> // our stub: EventSource + flag enums

#endif