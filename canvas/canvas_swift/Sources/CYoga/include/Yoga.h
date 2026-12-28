#pragma once

// Shim so the vendored source stays the single source of truth instead of
// being duplicated here. <yoga/...> resolves through the adjacent `yoga`
// symlink and this target's header search path.

// On a Mac, Swift reads C as Objective-C, and Yoga then declares its enums
// with Foundation's NS_ENUM: `YGEdgeLeft` would import as `YGEdge.left`.
// Hidden from it, so one spelling compiles on Linux and macOS.
#pragma push_macro("__OBJC__")
#undef __OBJC__
#include <yoga/Yoga.h>
#pragma pop_macro("__OBJC__")
