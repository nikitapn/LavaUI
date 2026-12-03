import LavaProjectCore
import LavaUI

enum EditorChordAction: Equatable {
    case findFile(FindFileMode)
    case toggleInlineBlame
}

typealias AppKeyChord = EditorKeyChord<EditorChordAction>

func makeFindFileChord() -> AppKeyChord {
    AppKeyChord(
        prefix: .init(KeyCode.x, modifiers: KeyMods.control),
        bindings: [
            .init(KeyCode.f, modifiers: KeyMods.control): .findFile(.directory),
            .init(KeyCode.f): .findFile(.project),
            .init(KeyCode.b): .toggleInlineBlame,
        ],
        cancelKeys: [.init(KeyCode.escape), .init(KeyCode.g, modifiers: KeyMods.control)]
    )
}

extension EditorSession {
    /// Alt+Space starts the same leader used by Vim, even when the terminal
    /// owns focus. Consume its suffix keys before the terminal sees them.
    func handleAlternateLeader(_ event: InputEvent) -> Bool {
        guard event.x > 0 else { return false }
        let key = event.button
        let mods = Int32(event.y) & (KeyMods.control | KeyMods.shift | KeyMods.alt | KeyMods.superKey)
        if key == KeyCode.space, mods == KeyMods.alt {
            if event.x == 1 {
                findFile.resetChord()
                dismissWhichKey()
                alternateLeader = " "
                updateWhichKey(pending: alternateLeader)
            }
            LavaApp.suppressRawKeyText()
            return true
        }
        guard !alternateLeader.isEmpty, !(KeyCode.leftShift...KeyCode.rightSuper).contains(key) else { return false }
        if event.x > 1 {
            LavaApp.suppressRawKeyText()
            return true
        }
        if key == KeyCode.escape || (key == KeyCode.g && mods == KeyMods.control) {
            updateWhichKey(pending: "")
            return true
        }
        guard let character = Self.leaderCharacter(key: key, mods: mods) else {
            // Let unrelated shortcuts and terminal controls work as usual.
            updateWhichKey(pending: "")
            return false
        }
        LavaApp.suppressRawKeyText()
        let sequence = alternateLeader + String(character)
        let commands = WhichKeyCatalog.leaderCommands(includeNotes: !isRemote)
        if let id = commands[sequence] {
            updateWhichKey(pending: "")
            commandMenu().resolve().actions.activate(MenuID(id))
        } else if commands.keys.contains(where: { $0.hasPrefix(sequence) }) {
            alternateLeader = sequence
            updateWhichKey(pending: sequence)
        } else {
            updateWhichKey(pending: "")
        }
        return true
    }

    private static func leaderCharacter(key: Int32, mods: Int32) -> Character? {
        guard mods == 0 || mods == KeyMods.shift else { return nil }
        if (KeyCode.a...KeyCode.z).contains(key), let scalar = Unicode.Scalar(Int(key) + (mods == 0 ? 32 : 0)) {
            return Character(scalar)
        }
        guard mods == 0 else { return nil }
        switch key {
        case KeyCode.slash: return "/"
        case KeyCode.leftBracket: return "["
        case KeyCode.rightBracket: return "]"
        default: return nil
        }
    }

    func handleKeyChord(_ event: InputEvent) -> Bool {
        guard !FocusManager.takesKeysBeforeShortcuts else {
            findFile.resetChord()
            return false
        }
        guard event.x > 0 else { return false }
        let key = event.button
        let modifierMask = KeyMods.control | KeyMods.shift | KeyMods.alt | KeyMods.superKey
        let stroke = AppKeyChord.Stroke(key, modifiers: Int32(event.y) & modifierMask)
        let result = findFile.chord.press(
            stroke, prefixAvailable: !FocusManager.hasTextSelection,
            isRepeat: event.x > 1, isModifier: (KeyCode.leftShift...KeyCode.rightSuper).contains(key)
        )
        if findFile.chordPending != findFile.chord.isPending {
            findFile.chordPending = findFile.chord.isPending
            updateWhichKey(pending: findFile.chordPending ? "C-x" : "")
        }
        switch result {
        case .pass:
            return false
        case .prefix, .cancel:
            break
        case .undefined(let stroke):
            let name = KeyShortcut(stroke.key, []).label.lowercased()
            let mods = [(KeyMods.control, "C-"), (KeyMods.alt, "M-"),
                        (KeyMods.shift, "S-"), (KeyMods.superKey, "Super-")]
            let label = mods.filter { stroke.modifiers & $0.0 != 0 }.map { $0.1 }.joined() + name
            notice = "C-x \(label) is undefined"
        case .action(.findFile(let mode)):
            showFindFile(mode)
        case .action(.toggleInlineBlame):
            toggleInlineBlame()
        }
        LavaApp.suppressRawKeyText()
        return true
    }
}
