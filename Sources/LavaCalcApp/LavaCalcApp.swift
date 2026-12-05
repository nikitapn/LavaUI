import Foundation
import LavaCalcCore
import LavaHost
import LavaUI

enum CalcWindowLayout {
    static let initialWidth: Float = 340
    static let initialHeight: Float = 524
    static let minWidth: Float = 300
    static let minHeight: Float = 472
}

@main
struct LavaCalcApp {
    static func main() {
        AppSettings.configure(appName: "LavaCalc")
        WindowBackdrop.current = .none

        guard let editor = LavaHost.open(
            title: "Calculator",
            width: CalcWindowLayout.initialWidth,
            height: CalcWindowLayout.initialHeight
        ) else { exit(1) }

        LavaHost.setMinimumSize(
            editor: editor,
            width: CalcWindowLayout.minWidth,
            height: CalcWindowLayout.minHeight
        )
        LavaHost.setBackdropBlur(radius: 22)

        CalcFonts.shared = CalcFonts.load(into: editor)

        let session = CalcSession()

        LavaHost.run(
            editor: editor,
            onRawKey: { event in session.handleRawKey(event, editor: editor) }
        ) {
            CalcView(session: session, editor: editor)
        }
    }
}
