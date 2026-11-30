#pragma once

#include <stdlib.h>
#include "extension.h"

// Borrow the message bytes for the duration of the generated WIT import.
static inline void lava_editor_wit_log(const uint8_t *bytes, size_t length) {
    extension_string_t message = { .ptr = (uint8_t *)bytes, .len = length };
    lava_editor_logging_log(&message);
}
