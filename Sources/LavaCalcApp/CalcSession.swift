import Foundation
import LavaCalcCore
import LavaHost
import LavaUI
import Observation

/// Active calculator layout and engine mode.
enum CalcMode: String, CaseIterable, Equatable {
    case basic
    case scientific
    case programmer

    var title: String {
        switch self {
        case .basic: return "Basic"
        case .scientific: return "Sci"
        case .programmer: return "Prog"
        }
    }

    var windowWidth: Float {
        switch self {
        case .basic: return 340
        case .scientific: return 580
        case .programmer: return 440
        }
    }

    var windowHeight: Float {
        switch self {
        case .basic: return 524
        case .scientific: return 524
        case .programmer: return 624
        }
    }
}

/// Observable state wrapper around `CalculatorEngine` (Basic & Scientific) and
/// `ProgrammerEngine` (Programmer), handling mode switching, keyboard
/// shortcuts, clipboard copy/paste, and the brief "Copied" readout badge.
@Observable
final class CalcSession {
    var mode: CalcMode = .basic
    var engine = CalculatorEngine()
    var programmer = ProgrammerEngine()
    /// Toggles secondary scientific functions (`sin⁻¹`, `x³`, `∛x`, `2ˣ`, `log₂`).
    var secondFn: Bool = false

    /// Monotonic deadline (`FrameScheduler.now()`) until which the "Copied"
    /// indicator stays visible.
    private var copiedUntil: Double = 0

    var showCopiedBadge: Bool {
        copiedUntil > 0 && FrameScheduler.now() < copiedUntil
    }

    func selectMode(_ newMode: CalcMode, editor: Editor) {
        guard mode != newMode else { return }
        mode = newMode
        if newMode != .scientific {
            secondFn = false
        }
        LavaHost.setSize(
            editor: editor,
            width: newMode.windowWidth,
            height: newMode.windowHeight
        )
    }

    // MARK: - Basic / Scientific actions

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

    func toggleAngleUnit() {
        engine.toggleAngleUnit()
    }

    func openParen() {
        engine.openParen()
    }

    func closeParen() {
        engine.closeParen()
    }

    func constant(_ c: ScientificConstant) {
        engine.inputConstant(c)
    }

    func unary(_ fn: ScientificUnaryOp) {
        engine.applyUnary(fn)
    }

    // MARK: - Programmer actions

    func progDigit(_ n: Int) {
        programmer.inputDigit(n)
    }

    func progOp(_ op: ProgrammerOperator) {
        programmer.inputOperator(op)
    }

    func progEvaluate() {
        programmer.evaluate()
    }

    func progBackspace() {
        programmer.backspace()
    }

    func progClear() {
        programmer.clear()
    }

    func progAllClear() {
        programmer.allClear()
    }

    func progToggleSign() {
        programmer.toggleSign()
    }

    func progBitwiseNot() {
        programmer.bitwiseNot()
    }

    func progSetRadix(_ radix: ProgrammerRadix) {
        programmer.setRadix(radix)
    }

    func progCycleWordSize() {
        programmer.cycleWordSize()
    }

    func progToggleSigned() {
        programmer.toggleSigned()
    }

    // MARK: - Clipboard

    func copyResult(to editor: Editor) {
        let text = mode == .programmer ? programmer.copyText : engine.copyText
        guard !text.isEmpty else { return }
        editor.clipboardText = text
        copiedUntil = FrameScheduler.now() + 1.1
        // Deadline is the event, so ask for a redraw when it expires.
        FrameScheduler.requestRedraw(in: 1.15)
    }

    func paste(from editor: Editor) {
        let text = editor.clipboardText
        guard !text.isEmpty else { return }
        if mode == .programmer {
            programmer.paste(text)
        } else {
            engine.paste(text)
        }
    }

    // MARK: - Keyboard handling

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
            if key == KeyCode.key0 + 1 {
                selectMode(.basic, editor: editor)
                return true
            }
            if key == KeyCode.key0 + 2 {
                selectMode(.scientific, editor: editor)
                return true
            }
            if key == KeyCode.key0 + 3 {
                selectMode(.programmer, editor: editor)
                return true
            }
            return false
        }

        if mode == .programmer {
            return handleProgrammerKey(key: key, shift: shift)
        }
        return handleDecimalKey(key: key, shift: shift)
    }

    private func handleDecimalKey(key: Int32, shift: Bool) -> Bool {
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
            case KeyCode.key0 + 6 where mode == .scientific:
                op(.power)
                return true
            case KeyCode.key0 + 9 where mode == .scientific:
                openParen()
                return true
            case KeyCode.key0 where mode == .scientific:
                closeParen()
                return true
            case KeyCode.key0 + 1 where mode == .scientific:
                unary(.factorial)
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
        case KeyCode.p where mode == .scientific:
            constant(.pi)
            return true
        case KeyCode.e where mode == .scientific:
            constant(.e)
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

    private func handleProgrammerKey(key: Int32, shift: Bool) -> Bool {
        if shift {
            switch key {
            case KeyCode.equal:
                progOp(.add)
                return true
            case KeyCode.key0 + 8:
                progOp(.multiply)
                return true
            case KeyCode.key0 + 5:
                progOp(.modulo)
                return true
            case KeyCode.key0 + 7:
                progOp(.and)
                return true
            case KeyCode.key0 + 6:
                progOp(.xor)
                return true
            case 92 /* backslash -> '|' */:
                progOp(.or)
                return true
            case 96 /* grave -> '~' */:
                progBitwiseNot()
                return true
            case KeyCode.comma /* '<' */:
                progOp(.lsh)
                return true
            case KeyCode.period /* '>' */:
                progOp(.rsh)
                return true
            default:
                break
            }
        }

        // Hex digits A–F when in HEX radix.
        if programmer.radix == .hex {
            switch key {
            case KeyCode.a: progDigit(10); return true
            case KeyCode.b: progDigit(11); return true
            case KeyCode.c: progDigit(12); return true
            case KeyCode.d: progDigit(13); return true
            case KeyCode.e: progDigit(14); return true
            case KeyCode.f: progDigit(15); return true
            default: break
            }
        }

        switch key {
        case KeyCode.equal, KeyCode.enter, 335 /* GLFW_KEY_KP_ENTER */:
            progEvaluate()
            return true
        case KeyCode.minus, KeyCode.kpSub:
            progOp(.subtract)
            return true
        case KeyCode.slash, 331 /* GLFW_KEY_KP_DIVIDE */:
            progOp(.divide)
            return true
        case KeyCode.kpAdd:
            progOp(.add)
            return true
        case 332 /* GLFW_KEY_KP_MULTIPLY */:
            progOp(.multiply)
            return true
        case KeyCode.backspace:
            progBackspace()
            return true
        case KeyCode.escape:
            progAllClear()
            return true
        case KeyCode.delete:
            progClear()
            return true
        case KeyCode.c where programmer.radix != .hex:
            progClear()
            return true
        default:
            if !shift && key >= KeyCode.key0 && key <= KeyCode.key0 + 9 {
                progDigit(Int(key - KeyCode.key0))
                return true
            }
            if key >= KeyCode.kp0 && key <= KeyCode.kp0 + 9 {
                progDigit(Int(key - KeyCode.kp0))
                return true
            }
            return false
        }
    }
}
