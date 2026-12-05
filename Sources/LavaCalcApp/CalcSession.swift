import Foundation
import LavaCalcCore
import LavaUI
import Observation

/// Observable state wrapper around `CalculatorEngine`, handling keyboard
/// shortcuts, clipboard copy/paste, and the brief "Copied" readout badge.
@Observable
final class CalcSession {
    var engine = CalculatorEngine()
    /// Monotonic deadline (`FrameScheduler.now()`) until which the "Copied"
    /// indicator stays visible.
    private var copiedUntil: Double = 0

    var showCopiedBadge: Bool {
        copiedUntil > 0 && FrameScheduler.now() < copiedUntil
    }

    func digit(_ n: Int) {
        engine.inputDigit(n)
    }

    func decimalPoint() {
        engine.inputDecimalPoint()
    }

    func backspace() {
        engine.backspace()
    }

    func clear() {
        engine.clear()
    }

    func allClear() {
        engine.allClear()
    }

    func toggleSign() {
        engine.toggleSign()
    }

    func percent() {
        engine.percent()
    }

    func op(_ op: CalculatorOperator) {
        engine.inputOperator(op)
    }

    func evaluate() {
        engine.evaluate()
    }

    func copyResult(to editor: Editor) {
        let text = engine.copyText
        guard !text.isEmpty else { return }
        editor.clipboardText = text
        copiedUntil = FrameScheduler.now() + 1.1
        // Deadline is the event, so ask for a redraw when it expires.
        FrameScheduler.requestRedraw(in: 1.15)
    }

    func paste(from editor: Editor) {
        let text = editor.clipboardText
        guard !text.isEmpty else { return }
        engine.paste(text)
    }

    /// Processes keyboard events for the calculator window.
    func handleRawKey(_ event: InputEvent, editor: Editor) -> Bool {
        guard event.kind == .key, KeyAction.isDown(event.keyAction) else {
            return false
        }
        let key = event.keyCode
        let mods = event.keyMods
        let shift = KeyMods.contains(mods, KeyMods.shift)

        if KeyMods.contains(mods, KeyMods.control) {
            if key == KeyCode.c {
                copyResult(to: editor)
                return true
            }
            if key == KeyCode.v {
                paste(from: editor)
                return true
            }
            if key == KeyCode.q || key == KeyCode.w {
                editor.requestClose()
                return true
            }
            return false
        }

        if shift {
            switch key {
            case KeyCode.equal:
                op(.add)
                return true
            case KeyCode.key0 + 8:
                op(.multiply)
                return true
            case KeyCode.key0 + 5:
                percent()
                return true
            default:
                break
            }
        }

        switch key {
        case KeyCode.period, KeyCode.comma, 330 /* GLFW_KEY_KP_DECIMAL */:
            decimalPoint()
            return true
        case KeyCode.equal, KeyCode.enter, 335 /* GLFW_KEY_KP_ENTER */:
            evaluate()
            return true
        case KeyCode.minus, KeyCode.kpSub:
            op(.subtract)
            return true
        case KeyCode.slash, 331 /* GLFW_KEY_KP_DIVIDE */:
            op(.divide)
            return true
        case KeyCode.kpAdd:
            op(.add)
            return true
        case 332 /* GLFW_KEY_KP_MULTIPLY */:
            op(.multiply)
            return true
        case KeyCode.x:
            op(.multiply)
            return true
        case KeyCode.backspace:
            backspace()
            return true
        case KeyCode.escape:
            allClear()
            return true
        case KeyCode.delete, KeyCode.c:
            clear()
            return true
        default:
            if !shift && key >= KeyCode.key0 && key <= KeyCode.key0 + 9 {
                digit(Int(key - KeyCode.key0))
                return true
            }
            if key >= KeyCode.kp0 && key <= KeyCode.kp0 + 9 {
                digit(Int(key - KeyCode.kp0))
                return true
            }
            return false
        }
    }
}
