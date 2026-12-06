import Foundation
import LavaCalcCore
import LavaHost
import LavaUI

@main
struct LavaCalcApp {
    static func main() {
        AppSettings.configure(appName: "LavaCalc")
        WindowBackdrop.current = .none

        guard let editor = LavaHost.open(
            title: "Calculator",
            width: CalcMode.basic.windowWidth,
            height: CalcMode.basic.windowHeight
        ) else { exit(1) }

        LavaHost.setResizable(editor: editor, resizable: false)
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
