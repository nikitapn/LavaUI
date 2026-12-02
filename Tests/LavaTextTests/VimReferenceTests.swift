import XCTest
@testable import LavaText

final class VimReferenceTests: XCTestCase {
    private struct Example: Decodable {
        let initial, keys, expected, mode, register, registerType: String
        let start, cursor, visualAnchor: Int

        init(from decoder: Decoder) throws {
            var row = try decoder.unkeyedContainer()
            initial = try row.decode(String.self)
            keys = try row.decode(String.self)
            start = try row.decode(Int.self)
            expected = try row.decode(String.self)
            cursor = try row.decode(Int.self)
            mode = try row.decode(String.self)
            visualAnchor = try row.decode(Int.self)
            register = try row.decode(String.self)
            registerType = try row.decode(String.self)
        }
    }

    func testNeovimReference() throws {
        let url = try XCTUnwrap(Bundle.module.url(forResource: "vim-0.11.5", withExtension: "json", subdirectory: "Fixtures"))
        for example in try JSONDecoder().decode([Example].self, from: Data(contentsOf: url)) {
            var state = TextEditingState(example.initial)
            state.setCursor(state.index(atUTF8Offset: example.start))
            let vim = VimEditing(registers: VimRegisters())
            var keys = example.keys[...]
            while let key = keys.first {
                if keys.hasPrefix("<Esc>") {
                    vim.cancel(in: &state)
                    keys = keys.dropFirst(5)
                } else if keys.hasPrefix("<C-v>") {
                    _ = vim.input("\u{16}", in: &state)
                    keys = keys.dropFirst(5)
                } else if keys.hasPrefix("<CR>") {
                    _ = vim.submit(in: &state)
                    keys = keys.dropFirst(4)
                } else if keys.hasPrefix("<C-a>") || keys.hasPrefix("<C-x>") {
                    _ = vim.input(keys.hasPrefix("<C-a>") ? "\u{01}" : "\u{18}", in: &state)
                    keys = keys.dropFirst(5)
                } else if keys.hasPrefix("<Bar>") {
                    _ = vim.input("|", in: &state)
                    keys = keys.dropFirst(5)
                } else if keys.hasPrefix("<C-r>") {
                    vim.redo(in: &state, readOnly: false)
                    keys = keys.dropFirst(5)
                } else {
                    if vim.mode == .insert { state.insert(String(key)) }
                    else { _ = vim.input(key, in: &state) }
                    keys = keys.dropFirst()
                }
            }
            let name = example.keys
            XCTAssertEqual(state.text, example.expected, name)
            XCTAssertEqual(vim.mode, example.mode == "v" ? .visual : .normal, name)
            XCTAssertEqual(vim.registers.text, example.register, name)
            XCTAssertEqual(vim.registers.linewise, example.registerType == "V", name)
            if example.visualAnchor >= 0 {
                let a = state.index(atUTF8Offset: example.visualAnchor)
                let b = state.index(atUTF8Offset: example.cursor)
                let end = state.text.index(after: max(a, b))
                XCTAssertEqual(state.anchor, a <= b ? a : end, name)
                XCTAssertEqual(state.focus, a <= b ? end : b, name)
            } else {
                XCTAssertEqual(state.utf8Offset(of: state.focus), example.cursor, name)
            }
        }
    }
}
