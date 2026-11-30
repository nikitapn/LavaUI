import LavaEditorWIT

typealias Snapshot = exports_lava_editor_text_command_snapshot_t
typealias EditPlan = exports_lava_editor_text_command_edit_plan_t
typealias TextEdit = exports_lava_editor_text_command_text_edit_t
typealias CommandError = exports_lava_editor_text_command_command_error_t

@_cdecl("exports_lava_editor_text_command_run")
func trimTrailingWhitespace(
    _ document: UnsafeMutablePointer<Snapshot>,
    _ plan: UnsafeMutablePointer<EditPlan>,
    _ error: UnsafeMutablePointer<CommandError>
) -> Bool {
    defer { exports_lava_editor_text_command_snapshot_free(document) }

    let message: StaticString = "trim trailing whitespace"
    lava_editor_wit_log(message.utf8Start, message.utf8CodeUnitCount)

    let text = document.pointee.text
    guard text.len > 0, let bytes = text.ptr else {
        error.pointee = CommandError(EXPORTS_LAVA_EDITOR_TEXT_COMMAND_COMMAND_ERROR_EMPTY_DOCUMENT)
        return false
    }

    // Only ASCII spaces and tabs can fall inside the removed byte range.
    var start = text.len
    while start > 0 && (bytes[start - 1] == 0x20 || bytes[start - 1] == 0x09) {
        start -= 1
    }

    plan.pointee = EditPlan()
    plan.pointee.revision = document.pointee.revision
    guard start < text.len else { return true }

    // The generated canonical ABI post-return function releases this allocation with free.
    guard let storage = malloc(MemoryLayout<TextEdit>.stride) else {
        error.pointee = CommandError(EXPORTS_LAVA_EDITOR_TEXT_COMMAND_COMMAND_ERROR_RESOURCE_LIMIT)
        return false
    }
    let edit = storage.bindMemory(to: TextEdit.self, capacity: 1)
    edit.initialize(to: TextEdit(start_byte: UInt32(start), end_byte: UInt32(text.len), replacement: extension_string_t()))
    plan.pointee.edits.ptr = edit
    plan.pointee.edits.len = 1
    return true
}
