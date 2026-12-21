#pragma once
// Bionic's stdlib.h includes <malloc.h> itself, so this shim must defer to
// the real header and must not pull in windows.h (that would re-enter libc++
// mid-way through <cstdlib>). Callers that need Win32 helpers include windows.h.
#include_next <malloc.h>
