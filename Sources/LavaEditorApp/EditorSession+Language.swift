import LavaOrgNotes
import Foundation
import LavaLSPCore
import LavaUI

/// Language servers in the editor: documents kept in step, diagnostics as
/// decorations, Ctrl+click to the definition.
extension EditorSession {
    func startLanguageServers() {
        languageServers.report = { [weak self] message in self?.notice = message }
        languageServers.requestSync = { [weak self] in self?.scheduleLanguageSync() }
        languageServers.output = { [weak self] channel, text in
            guard let output = self?.extensionOutput else { return }
            output.append(text, to: output.channel(channel, of: Self.languageServerOutput))
        }
    }

    /// The Output channels' owner for language servers, beside extensions'.
    static let languageServerOutput = "Language servers"

    /// The server whose log the Output panel shows, if it shows one.
    var shownLanguageServer: LanguageServers.Key? {
        guard let channel = extensionOutput.shown, channel.extensionID == Self.languageServerOutput else { return nil }
        return languageServers.server(forChannel: channel.name)
    }

    /// View → Language Servers → Show Logs: the server of the tab in front,
    /// else the colour cache's channel, else whatever Output has.
    func showLanguageServerLogs() {
        let key = languageServers.server(for: active.id)
        let name = key.map(LanguageServers.channel(for:)) ?? LanguageServers.warmChannel
        if let channel = extensionOutput.channels.first(where: {
            $0.extensionID == Self.languageServerOutput && $0.name == name
        }) ?? extensionOutput.channels.first(where: { $0.extensionID == Self.languageServerOutput }) {
            extensionOutput.selected = channel.key
        }
        showExtensionOutput()
    }

    func restartLanguageServerForActiveTab() {
        guard let key = languageServers.server(for: active.id) else {
            notice = "No language server has this tab open."
            return
        }
        languageServers.restart([key])
    }

    /// Resets the index of the server the tab is open with and shows its
    /// log, where the removal and the restart are reported.
    func resetLanguageServerForActiveTab() {
        guard let key = languageServers.server(for: active.id) else {
            notice = "No language server has this tab open."
            return
        }
        languageServers.resetIndexes([key], local: !isRemote)
        showLanguageServerLogs()
    }

    func cacheProjectColours() {
        languageServers.cacheWholeProject()
        extensionOutput.selected = extensionOutput.channel(LanguageServers.warmChannel, of: Self.languageServerOutput).key
        showExtensionOutput()
    }

    func resetLanguageServerCaches() {
        languageServers.resetCaches(local: !isRemote)
        extensionOutput.selected = extensionOutput.channel(LanguageServers.warmChannel, of: Self.languageServerOutput).key
        showExtensionOutput()
    }

    /// Debounced: `documents` changes on every keystroke, and a server needs
    /// the text when the typing pauses, not each version of it.
    func scheduleLanguageSync() {
        scheduleLineActionDiscovery()
        guard !languageSyncScheduled else { return }
        languageSyncScheduled = true
        let owner = LanguageSessionRef(self)
        DispatchQueue.global(qos: .userInitiated).asyncAfter(deadline: .now() + 0.1) {
            MainQueue.async { owner.session?.syncLanguageServers() }
        }
    }

    func syncLanguageServers() {
        languageSyncScheduled = false
        languageServers.warmEnabled = settingsFiles.effective.editor.warmSemanticTokens
        languageServers.sync(
            documents, active: active.id,
            configs: languageServerConfigs(),
            workspaceRoot: project?.tree.root
        )
    }

    /// The servers from the settings files and extensions, with what
    /// extensions' models set for them applied last, in extension id order.
    /// A server the user disabled is not there to be configured.
    func languageServerConfigs() -> [LanguageServerConfig] {
        let root = project?.tree.root.standardizedFileURL.path
        if serverOverlayRoot != root {
            serverOverlays.removeAll()
            serverOverlayRoot = root
        }
        let configs = LanguageServerConfig.from(settingsFiles.effective, extensions: extensions.languageServers).map { config in
            guard let byExtension = serverOverlays[config.name] else { return config }
            return config.applying(byExtension.keys.sorted().compactMap { byExtension[$0] })
        }
        // The settings files' own, last: nothing else claims their language.
        return configs + [SettingsServerProcesses.config]
    }

    /// `ModelEditor.configureServer` from `extensionID`'s model: allowed by
    /// its manifest's `configuresServers`, or refused in the Extension Log.
    /// Empty `overlay` bytes take its overlay away.
    func configureServer(_ server: String, overlay bytes: [UInt8], from extensionID: String) {
        let origin = extensionID + "/model"
        guard extensions.configurableServers[extensionID]?.contains(server) == true else {
            extensionLog.sink.failure("Not allowed to configure the language server \(server): "
                + "its manifest's configuresServers does not name it.", from: origin)
            return
        }
        let root = project?.tree.root.standardizedFileURL.path
        if serverOverlayRoot != root {
            serverOverlays.removeAll()
            serverOverlayRoot = root
        }
        if bytes.isEmpty {
            guard serverOverlays[server]?.removeValue(forKey: extensionID) != nil else { return }
            extensionLog.sink.info("Removed its settings for \(server)", from: origin)
        } else {
            let overlay: LanguageServerOverlay
            do {
                overlay = try JSONDecoder().decode(LanguageServerOverlay.self, from: Data(bytes))
            } catch {
                extensionLog.sink.failure("Settings for \(server) are not an overlay: \(error)", from: origin)
                return
            }
            guard serverOverlays[server]?[extensionID] != overlay else { return }
            serverOverlays[server, default: [:]][extensionID] = overlay
            let arguments = overlay.arguments.isEmpty ? "" : " " + overlay.arguments.joined(separator: " ")
            extensionLog.sink.info("Configured \(server)" + arguments, from: origin)
        }
        languageServers.settingsChanged()
        scheduleLanguageSync()
    }

    /// A document's diagnostics — the one in front unless another pane
    /// shows another — as the editor draws them. Converted against the text
    /// as it is now: the server's ranges are for the version it last saw,
    /// which while typing is a keystroke or two behind.
    func languageDecorations(for shown: EditorDocument? = nil) -> [EditorDecoration] {
        let document = shown ?? active
        guard let url = document.url else { return [] }
        return serverDecorations(url, document) + extensionDecorations(url, document)
    }

    /// What extensions reported for the file in front. Their columns are
    /// UTF-8 bytes, so they are converted against the text on their own.
    private func extensionDecorations(_ url: URL, _ document: EditorDocument) -> [EditorDecoration] {
        let path = url.standardizedFileURL.path
        let reported = problems.fromExtensions.values.flatMap { $0[path] ?? [] }
        guard !reported.isEmpty else { return [] }
        let positions = DocumentPositions(document.text, encoding: .utf8)
        let count = positions.characterCount
        return reported.compactMap { problem in
            guard var range = positions.characterRange(for: problem.range) else { return nil }
            if range.isEmpty {
                guard count > 0 else { return nil }
                let at = min(range.lowerBound, count - 1)
                range = at..<(at + 1)
            }
            let source = problem.source.map { "\($0): " } ?? ""
            return EditorDecoration(range: range, severity: Self.severity(problem.severity),
                                    message: source + problem.message)
        }
    }

    private func serverDecorations(_ url: URL, _ document: EditorDocument) -> [EditorDecoration] {
        guard let published = languageServers.diagnostics[url.standardizedFileURL.path],
              let server = languageServers.ready(document.id) else { return [] }
        let positions = languageServers.positions(for: document.id, text: document.text, encoding: server.encoding)
        let count = positions.characterCount
        return published.compactMap { diagnostic in
            guard var range = positions.characterRange(for: diagnostic.range) else { return nil }
            // A point — "missing ';' here" — still needs a character to sit under.
            if range.isEmpty {
                guard count > 0 else { return nil }
                let at = min(range.lowerBound, count - 1)
                range = at..<(at + 1)
            }
            let source = diagnostic.source.map { "\($0): " } ?? ""
            return EditorDecoration(
                range: range, severity: Self.severity(diagnostic.severity),
                message: source + diagnostic.message
            )
        }
    }

    /// The server's highlighting for the document in front, shifted to its
    /// current text.
    func languageHighlights() -> SemanticHighlights? {
        languageServers.highlights(for: active.id, text: active.text, style: Self.semanticStyle)
    }

    /// Which `HighlightName` a semantic token takes — see `Language.codeStyle`.
    /// Variables and operators keep the lexer's colour: a server colours
    /// nearly every identifier as one or the other, and painting them all
    /// would bury the ones that say something.
    static func semanticStyle(_ type: String, _ modifiers: [String]) -> Int? {
        let name: String
        switch type {
        case "namespace": name = "namespace"
        case "type", "class", "enum", "interface", "struct", "typeParameter", "protocol": name = "type"
        case "function": name = "function"
        case "method": name = "function.method"
        case "parameter": name = "variable.parameter"
        case "property", "enumMember", "event": name = "property"
        case "macro", "decorator", "keyword", "modifier": name = "keyword"
        case "string", "regexp": name = "string"
        case "comment": name = "comment"
        case "number": name = "number"
        default: return nil
        }
        return HighlightName.index(of: name)
    }

    private static func severity(_ severity: LavaLSPCore.DiagnosticSeverity?) -> LavaUI.DiagnosticSeverity {
        switch severity {
        case .error, nil: return .error
        case .warning: return .warning
        case .information: return .info
        case .hint: return .hint
        }
    }

    /// Ctrl+click on a word: its definition, from the document's language
    /// server, or — with no server, or none that knows — every place the word
    /// is written.
    func follow(at offset: Int) {
        if !isRemote, active.url?.pathExtension.lowercased() == "org",
           let id = OrgFile.linkID(in: active.text, at: offset) {
            showNotes(.follow, linkID: id)
            return
        }
        // The server must have the text the offset is into.
        syncLanguageServers()
        guard let server = languageServers.ready(active.id) else {
            searchForWord(at: offset)
            return
        }
        let positions = languageServers.positions(for: active.id, text: active.text, encoding: server.encoding)
        guard let position = positions.position(atCharacterOffset: offset) else {
            searchForWord(at: offset)
            return
        }
        let owner = LanguageSessionRef(self)
        let from = active.id
        let encoding = server.encoding
        server.client.definition(uri: server.uri, at: position, timeout: 10) { result in
            MainQueue.async {
                guard let session = owner.session, session.active.id == from else { return }
                if case .success(let locations) = result, let first = locations.first {
                    session.goTo(first, encoding: encoding)
                } else {
                    session.searchForWord(at: offset)
                }
            }
        }
    }

    /// Opens a location a server named and selects its range.
    func goTo(_ location: LSPLocation, encoding: PositionEncoding) {
        guard let url = URL(string: location.uri), url.isFileURL else {
            notice = "Cannot open \(location.uri)"
            return
        }
        // A definition is somewhere to look, not something to keep: following
        // three of them should not leave three tabs.
        open([url.standardizedFileURL], mode: .preview) {
            guard active.isLoaded, active.url?.standardizedFileURL == url.standardizedFileURL else { return }
            let positions = languageServers.positions(for: active.id, text: active.text, encoding: encoding)
            guard let range = positions.characterRange(for: location.range) else { return }
            select(range)
        }
    }
}

/// Only dereferenced on the main thread.
final class LanguageSessionRef: @unchecked Sendable {
    weak var session: EditorSession?
    init(_ session: EditorSession) { self.session = session }
}
