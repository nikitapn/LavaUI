import Foundation
import LavaImageViewer
import LavaUI
import LavaViewCore

/// The window: what is open along the top, the picture, the buttons along the
/// bottom.
///
/// Two thin strips rather than one, and the split is not decoration. Labels
/// change width with every picture and buttons must not move at all, so they
/// cannot share a row — see `TitleBar` and `ControlBar`, which are named for
/// the two halves of that. Everything else is the old Windows viewer: the
/// controls are on one row, at the bottom, and there is nowhere else to look.
struct ViewerView: View {
    @Bindable var session: ViewerSession

    /// Keys go here when nothing else has claimed them. A viewer is a window
    /// with exactly one keyboard target, which is what `setDefault` is for.
    private let keyTarget = NodeID.generate()

    /// How long a picture may take to arrive before the window admits it.
    ///
    /// The picture on screen is held meanwhile — see `ViewerSession.awaiting`
    /// — so this is only about whether to *say* anything, and the answer for a
    /// step that hits the cache must be no. A prefetched neighbour lands in
    /// the same frame the user pressed Next, and a notice that appeared and
    /// vanished within one frame would be the flicker this all exists to
    /// remove, wearing different clothes.
    private static let arrivalGrace: Double = 0.18
    /// How often to look again while waiting. A decode lands on a worker and
    /// wakes the loop itself; a decode that *fails* lands nowhere at all, so
    /// the only thing that will ever notice is a frame that comes back and
    /// asks — see `ViewerSession.resolveTexture`.
    private static let arrivalPoll: Double = 0.25

    var body: some View {
        // Re-asserted every body pass rather than once at mount, for the
        // reason the terminal does the same: the alternative is a lifecycle
        // question whose wrong answer is a window that silently ignores the
        // keyboard.
        FocusManager.setDefault(
            keyTarget,
            onKey: { [session] event in ViewerKeys.handle(event, session: session) },
            onChar: { _ in false }
        )

        return VStack(flexGrow: 1, spacing: 0) {
            TitleBar(session: session)
            // Divider()
            // Under the title and above the picture, like the editor's find
            // bar: a question about the file should not cover the file it is
            // about.
            if let target = session.pendingSave { confirmBar(target) }
            if let message = message { messageBar(message) }
            HStack(flexGrow: 1, spacing: 0) {
                picture
                if session.showInfo { InfoPanel(session: session) }
            }
            // Divider()
            ControlBar(session: session)
        }
        .background(Theme.current.background)
        .onDrop { urls in session.open(paths: urls.map(\.path)) }
        .windowDrag()
    }

    // MARK: - The picture

    private var picture: some View {
        ImageViewer(viewport: session.viewport, minHeight: 80, image: session.resolveTexture) { list, frame, hasImage in
            if let waited = session.awaitingFor {
                FrameScheduler.requestRedraw(
                    in: waited < Self.arrivalGrace ? Self.arrivalGrace - waited : Self.arrivalPoll
                )
            }
            if hasImage {
                arrivalNotice(list, frame)
            } else {
                centred(list, frame, text: waitingText, color: Theme.current.textDim)
            }
        }
        .agentId("picture")
    }

    /// Says that the next picture is still coming, over the one that is still
    /// up.
    ///
    /// The alternative — clearing to the mat and centring "Opening…" — is what
    /// this replaced: stepping through a folder of large photographs flashed
    /// black between every pair of them, and the flash was longer the bigger
    /// the picture, which is backwards. A chip along the bottom after
    /// `arrivalGrace` says the same thing and throws nothing away to say it.
    private func arrivalNotice(_ list: DrawList, _ frame: CanvasFrame) {
        guard let waited = session.awaitingFor, waited >= Self.arrivalGrace,
              let font = Environment.current.font ?? FontStore.default
        else { return }

        let label = "Opening \(session.awaitingName)…"
        let size = font.measure(label)
        let padX: Float = 12
        let padY: Float = 6
        let w = size.width + padX * 2
        let h = font.lineHeight + padY * 2
        // Bottom centre: the eye is already at the bottom of the window,
        // where the button that started this is, and the middle of a picture
        // is the part being looked at.
        let x = (frame.x + (frame.w - w) / 2).rounded()
        let y = (frame.y + frame.h - h - 14).rounded()
        guard w <= frame.w, h <= frame.h else { return }

        list.roundedRect(x: x, y: y, w: w, h: h, color: Palette.notice, radius: h / 2)
        list.text(
            label,
            x: x + padX - 4, y: y + padY, w: size.width + 8, h: font.lineHeight,
            color: Theme.current.textPrimary, font: font
        )
    }

    private var waitingText: String {
        if session.loadError != nil { return session.loadError ?? "" }
        if session.folder.isEmpty { return "No image — drop one here, or press O" }
        switch session.status {
        case .turning: return "Turning \(session.currentName)…"
        case .saving: return "Saving…"
        case .failed(let message): return message
        case .ready: return "Opening \(session.currentName)…"
        }
    }

    private func centred(
        _ list: DrawList, _ frame: CanvasFrame, text: String, color: Color
    ) {
        guard let font = Environment.current.font ?? FontStore.default,
              !text.isEmpty
        else { return }
        let size = font.measure(text)
        list.text(
            text,
            // `DrawList.text` insets the pen by 4 to match the old renderText
            // path, so the box starts 4 to the left of where the glyphs do.
            x: frame.x + (frame.w - size.width) / 2 - 4,
            y: frame.y + (frame.h - font.lineHeight) / 2,
            w: size.width + 8, h: font.lineHeight,
            color: color, font: font
        )
    }

    // MARK: - Bars

    /// Overwriting a photograph gets a question, not a click.
    ///
    /// A bar rather than a modal for the reason the editor's find bar is one:
    /// it does not cover the thing being asked about, and the picture is
    /// exactly what the user needs to look at while deciding.
    private func confirmBar(_ target: SaveTarget) -> some View {
        HStack(padding: 10, alignment: .center, spacing: 10) {
            Text(
                target.confirmation(originalPath: session.currentPath ?? ""),
                color: Theme.current.textPrimary
            )
            Spacer()
            Button("Save", action: { session.confirmSave() })
                .agentId("confirm-save")
            Button("Save a Copy…", action: { session.saveCopy() })
                .agentId("save-copy")
            Button("Cancel", action: { session.cancelSave() })
                .agentId("cancel-save")
        }
        .background(Theme.current.panel)
    }

    private var message: (text: String, isError: Bool)? {
        if case .failed(let text) = session.status { return (text, true) }
        if let notice = session.notice { return (notice, false) }
        if session.loadError != nil, session.folder.count > 1 {
            return ("\(session.currentName) could not be opened", true)
        }
        return nil
    }

    private func messageBar(_ message: (text: String, isError: Bool)) -> some View {
        HStack(padding: 8, alignment: .center, spacing: 10) {
            Text(
                message.text,
                color: message.isError ? Palette.warning : Theme.current.textSecondary
            )
            Spacer()
            if session.loadError != nil {
                Text("Skip", color: .accent, onClick: { session.skipUnreadable() })
                    .padding(EdgeInsets(top: 6, leading: 8, bottom: 6, trailing: 8))
                    .hoverBackground(Theme.current.hover)
                    .cornerRadius(4)
                    .cursor(.pointer)
                    .agentId("skip-unreadable")
            }
            Text("Dismiss", color: Theme.current.textDim, onClick: { session.dismissNotice() })
                .padding(EdgeInsets(top: 6, leading: 8, bottom: 6, trailing: 8))
                .hoverBackground(Theme.current.hover)
                .cornerRadius(4)
                .cursor(.pointer)
                .agentId("dismiss-notice")
        }
        .background(Theme.current.panel)
    }

}

/// Colours that are the app's rather than the theme's.
enum Palette {
    static let warning = Color(r: 0.95, g: 0.55, b: 0.35)
    /// The chip that says a picture is on its way. Translucent, because it
    /// sits over the previous picture and is not a replacement for it.
    static let notice = Color(r: 0.05, g: 0.05, b: 0.06, a: 0.82)
}
