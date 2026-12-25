#pragma once
// Zones for Tracy, when built with -Dtracy (canvas/meson.build), or nothing.
#ifdef TRACY_ENABLE
#include <tracy/Tracy.hpp>
#define FORGE_ZONE(name) ZoneScopedN(name)
#define FORGE_FRAME() FrameMark
#else
#define FORGE_ZONE(name) static_cast<void>(0)
#define FORGE_FRAME() static_cast<void>(0)
#endif
