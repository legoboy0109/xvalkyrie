// MinGW cross-build: two media GUIDs the Windows SDK emits from its .c sources while mingw-w64
// ships declarations only. Values are the standard ones; referenced by mmdevapi_wasapi.cpp
// (IAudioClient mix format) and xgameruntime_ui.cpp (XMA stream base format).

#include <initguid.h>

#include <mmreg.h>
#include <sapi.h>

// {00000003-0000-0010-8000-00AA00389B71}
DEFINE_GUID(KSDATAFORMAT_SUBTYPE_IEEE_FLOAT, 0x00000003, 0x0000, 0x0010,
            0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71);
// {042AC4D6-9AB1-11D1-A860-0000F8754B99}
DEFINE_GUID(SPDFID_WaveFormatEx, 0x042ac4d6, 0x9ab1, 0x11d1,
            0xa8, 0x60, 0x00, 0x00, 0xf8, 0x75, 0x4b, 0x99);