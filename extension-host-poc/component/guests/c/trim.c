#include "extension.h"

#include <stdlib.h>
#include <string.h>

bool exports_lava_editor_text_command_run(
    exports_lava_editor_text_command_snapshot_t *document,
    exports_lava_editor_text_command_edit_plan_t *plan,
    exports_lava_editor_text_command_command_error_t *error) {
    const size_t length = document->text.len;
    const uint8_t *text = document->text.ptr;
    size_t start = length;

#ifdef COMPONENT_TEST_FIXTURE
    if (length == 4 && memcmp(text, "trap", length) == 0) __builtin_trap();
    if (length == 4 && memcmp(text, "loop", length) == 0) {
        for (;;) __asm__ volatile("");
    }
    if (length == 4 && memcmp(text, "grow", length) == 0) {
        if (__builtin_wasm_memory_grow(0, 1024) != (size_t)-1) __builtin_trap();
    }
#endif

    extension_string_t message;
    extension_string_set(&message, "trim trailing whitespace");
    lava_editor_logging_log(&message);

    while (start > 0 && (text[start - 1] == ' ' || text[start - 1] == '\t')) --start;

    *plan = (exports_lava_editor_text_command_edit_plan_t){.revision = document->revision};
#ifdef COMPONENT_TEST_FIXTURE
    if (length == 5 && memcmp(text, "stale", length) == 0) ++plan->revision;
    if (length >= 2 && text[0] == 0xc3 && text[1] == 0xa9) start = 1;
#endif
    exports_lava_editor_text_command_snapshot_free(document);

    if (length == 0) {
        *error = EXPORTS_LAVA_EDITOR_TEXT_COMMAND_COMMAND_ERROR_EMPTY_DOCUMENT;
        return false;
    }
    if (start == length) return true;

    exports_lava_editor_text_command_text_edit_t *edit = malloc(sizeof(*edit));
    if (!edit) {
        *error = EXPORTS_LAVA_EDITOR_TEXT_COMMAND_COMMAND_ERROR_RESOURCE_LIMIT;
        return false;
    }
    *edit = (exports_lava_editor_text_command_text_edit_t){.start_byte = start, .end_byte = length};
    plan->edits.ptr = edit;
    plan->edits.len = 1;
    return true;
}
