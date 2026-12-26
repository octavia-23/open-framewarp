#pragma once

#include <windows.h>
#include <cstdint>

namespace framewarp {

struct InputReport {
    enum Kind { motion, f8Down, f8Up, focusLost, destroyed } kind;
    double seconds;
    LONG dx, dy;
};

#ifdef FRAMEWARP_OBSERVER_BUILD
#define FRAMEWARP_API __declspec(dllexport)
#else
#define FRAMEWARP_API __declspec(dllimport)
#endif

// One active window. Only the owning add-on calls these, serially.
FRAMEWARP_API bool observe(HWND window);
FRAMEWARP_API bool observing(HWND window);
FRAMEWARP_API unsigned drain(InputReport* reports, unsigned capacity);
FRAMEWARP_API void stopObserving();
FRAMEWARP_API void deactivateOnUnload();

#undef FRAMEWARP_API
} // namespace framewarp
