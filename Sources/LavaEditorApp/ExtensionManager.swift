import LavaProjectCore
import LavaUI
import Observation

/// The extension manager's state while it is open (Extensions → Manage
/// Extensions…): what is typed, which cards show, which is selected, and an
/// uninstall waiting to be confirmed. What is installed and what is on are
/// the session's (`ExtensionCatalog.installed`, `ExtensionEnablement`).
@Observable
final class ExtensionManager {
    enum Filter: String, CaseIterable {
        case all = "All", on = "On", off = "Off", errors = "Errors"
    }

    var query = ""
    var filter = Filter.all
    var selection = 0
    var fieldFocused = true
    /// The id whose card asks "Uninstall?".
    var confirmingUninstall: String?
    @ObservationIgnored let returnFocus: CommandPalette.ReturnFocus

    init(returnFocus: CommandPalette.ReturnFocus) {
        self.returnFocus = returnFocus
    }

    /// The cards to show, in name order: every word typed must be in the
    /// name, id, description, publisher or what it provides.
    static func shown(_ installed: [InstalledExtension], query: String, filter: Filter,
                      isOn: (String) -> Bool) -> [InstalledExtension] {
        let words = query.lowercased().split(whereSeparator: \.isWhitespace)
        return installed.filter { item in
            switch filter {
            case .all: break
            case .on: guard item.errors.isEmpty, isOn(item.id) else { return false }
            case .off: guard item.errors.isEmpty, !isOn(item.id) else { return false }
            case .errors: guard !item.errors.isEmpty else { return false }
            }
            guard !words.isEmpty else { return true }
            let text = ([item.name, item.id, item.description, item.publisher].compactMap { $0 } + item.provides)
                .joined(separator: "\n").lowercased()
            return words.allSatisfy { text.contains($0) }
        }
        .sorted { ($0.name.lowercased(), $0.id) < ($1.name.lowercased(), $1.id) }
    }

    func move(by delta: Int, in count: Int) {
        guard count > 0 else { return }
        selection = max(0, min(count - 1, selection + delta))
        confirmingUninstall = nil
    }
}

extension EditorSession {
    func openExtensionManager() {
        if commandPalette != nil { closeCommandPalette() }
        extensionManager = ExtensionManager(returnFocus: paletteReturnFocus())
    }

    func closeExtensionManager() {
        guard let manager = extensionManager else { return }
        extensionManager = nil
        switch manager.returnFocus {
        case .terminal(let session):
            focusTerminal(session)
        case .node(let id):
            if let id, FocusManager.refocus(id) { return }
            controller.focus()
        }
    }

    var managedExtensions: [InstalledExtension] {
        guard let manager = extensionManager else { return [] }
        return ExtensionManager.shown(extensions.installed, query: manager.query, filter: manager.filter,
                                      isOn: isExtensionEnabled)
    }

    /// The log panel, showing this extension's lines only.
    func showExtensionLog(for id: String) {
        closeExtensionManager()
        extensionLog.filter = id
        showExtensionLog()
    }
}
