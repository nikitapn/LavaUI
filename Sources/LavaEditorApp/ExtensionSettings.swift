import Dispatch
import Foundation
import LavaBinaryCoding
import LavaEditorSettings
import LavaExtensionProtocol
import LavaLSPCore
import LavaModelRuntime

/// One entry of a manifest's `"settings"`: a value the extension's model
/// reads (`ModelSettings`) and the user sets in `editor.json` or the
/// folder's `.lava/settings.json`, under `"extensions": {"<id>": {…}}`.
struct ExtensionSettingDeclaration: Decodable, Equatable, Sendable {
    enum Kind: String, Decodable, Sendable {
        case string, number, boolean, array, object
    }

    /// Which file may set it. Both, when the manifest does not say: the
    /// folder's then wins.
    enum Scope: String, Decodable, Sendable {
        case user, folder
    }

    let key: String
    let type: Kind
    let title: String?
    let description: String?
    let scope: Scope?
    let defaultValue: JSON?

    private enum CodingKeys: String, CodingKey {
        case key, type, title, description, scope, defaultValue = "default"
    }

    func accepts(_ value: JSON) -> Bool {
        switch (type, value) {
        case (.string, .string), (.number, .integer), (.number, .number), (.boolean, .bool),
             (.array, .array), (.object, .object): true
        default: false
        }
    }

    var typeDescription: String {
        switch type {
        case .string: "a string"
        case .number: "a number"
        case .boolean: "a Boolean"
        case .array: "an array"
        case .object: "an object"
        }
    }

    func allows(_ layer: SettingsLayer) -> Bool {
        switch (scope, layer) {
        case (nil, _), (.user?, .user), (.folder?, .folder): true
        default: false
        }
    }
}

/// An extension's settings, resolved as the editor resolves its own: the
/// folder's file over the user's over the default, a value of the wrong
/// type or in a file its scope does not allow reported and passed over.
enum ExtensionSettings {
    struct Resolved: Equatable {
        var values: [String: JSON]
        /// For the notice bar, as the editor's own settings problems are.
        var problems: [String]
    }

    static func resolve(_ declarations: [ExtensionSettingDeclaration], extensionID: String,
                        user: SettingsDocument?, folder: SettingsDocument?) -> Resolved {
        var values: [String: JSON] = [:]
        var problems: [String] = []
        for declaration in declarations {
            let path = ["extensions", extensionID, declaration.key]
            let name = path.joined(separator: ".")
            var chosen: JSON?
            for (layer, document) in [(SettingsLayer.folder, folder), (.user, user)] {
                guard let document, let raw = value(at: path, in: document.value), raw != .null else { continue }
                let location = document.location(at: path)?.description ?? document.file.path
                guard declaration.allows(layer) else {
                    problems.append("\(location) — warning: \(name) is a \(declaration.scope?.rawValue ?? "") "
                                    + "setting; this file's value is ignored")
                    continue
                }
                let value = JSON(raw)
                guard declaration.accepts(value) else {
                    problems.append("\(location) — error: \(name) must be \(declaration.typeDescription)")
                    continue
                }
                if chosen == nil { chosen = value }
            }
            values[declaration.key] = chosen ?? declaration.defaultValue ?? .null
        }
        return Resolved(values: values, problems: problems)
    }

    /// The bytes a model is sent: a JSON object, key to value.
    static func encoded(_ values: [String: JSON]) -> [UInt8] {
        let encoder = JSONEncoder()
        encoder.outputFormatting = [.sortedKeys, .withoutEscapingSlashes]
        return Array((try? encoder.encode(JSON.object(values))) ?? Data("{}".utf8))
    }

    private static func value(at path: [String], in root: LavaEditorSettings.JSONValue) -> LavaEditorSettings.JSONValue? {
        var node = root
        for key in path {
            guard case .object(let fields) = node, let next = fields[key] else { return nil }
            node = next
        }
        return node
    }

    /// A value a model asked to write, as the settings file stores it.
    static func settingsValue(_ value: JSON) -> LavaEditorSettings.JSONValue {
        switch value {
        case .null: .null
        case .bool(let flag): .bool(flag)
        case .integer(let number): .number(String(number))
        case .number(let number): .number(number.isFinite ? "\(number)" : "0")
        case .string(let text): .string(text)
        case .array(let items): .array(items.map(settingsValue))
        case .object(let fields): .object(fields.mapValues(settingsValue))
        }
    }
}

/// Hands every model the editor starts its extension's settings: when it
/// starts or starts again (a reset), and whenever they change. One place
/// for all of them — the commands instance, each view's, local or on the
/// remote host — as they all come through `WorkspaceExtensions`.
final class ExtensionSettingsRelay: @unchecked Sendable {
    private let lock = NSLock()
    private var values: [String: [UInt8]] = [:]
    private var channels: [ObjectIdentifier: ChannelBox] = [:]
    private var nextID: Int32 = -1

    /// A model's channel, which `openModel` returns only after the model
    /// may already have reset.
    final class ChannelBox: @unchecked Sendable {
        let extensionID: String
        private let lock = NSLock()
        private weak var channel: (any ExtensionModelChannel)?
        private var resetBeforeAttached = false
        private var closed = false

        init(extensionID: String) { self.extensionID = extensionID }

        /// The channel, or nil once it is gone; with `resetSeen`, whether a
        /// reset came before it was known.
        func attach(_ channel: any ExtensionModelChannel) -> Bool {
            lock.withLock {
                self.channel = channel
                defer { resetBeforeAttached = false }
                return resetBeforeAttached
            }
        }

        /// The channel to send to after a reset, or nil to send once attached.
        func resetHappened() -> (any ExtensionModelChannel)? {
            lock.withLock {
                guard let channel else {
                    resetBeforeAttached = true
                    return nil
                }
                return channel
            }
        }

        var current: (any ExtensionModelChannel)? { lock.withLock { closed ? nil : channel } }
        func close() { lock.withLock { closed = true } }
    }

    /// Settings by extension id, for every extension that declares any.
    /// Sends each changed extension's to every model of it running.
    func update(_ new: [String: [UInt8]]) {
        let changed: [(ChannelBox, [UInt8])] = lock.withLock {
            let ids = Set(new.keys).union(values.keys).filter { new[$0] != values[$0] }
            values = new
            channels = channels.filter { $0.value.current != nil }
            return channels.values.filter { ids.contains($0.extensionID) }.map { ($0, new[$0.extensionID] ?? Array("{}".utf8)) }
        }
        for (box, bytes) in changed {
            if let channel = box.current { send(bytes, to: channel) }
        }
    }

    func register(_ box: ChannelBox) {
        lock.withLock { channels[ObjectIdentifier(box)] = box }
    }

    func unregister(_ box: ChannelBox) {
        _ = lock.withLock { channels.removeValue(forKey: ObjectIdentifier(box)) }
    }

    /// After a reset: the model has forgotten them, or never had them.
    func deliver(to box: ChannelBox, channel: any ExtensionModelChannel) {
        guard let bytes = lock.withLock({ values[box.extensionID] }) else { return }
        send(bytes, to: channel)
    }

    /// Ids for these requests are negative, so their answers are told
    /// apart from the caller's own and kept from it.
    static func isSettingsReply(_ id: Int32) -> Bool { id < 0 }

    private func send(_ bytes: [UInt8], to channel: any ExtensionModelChannel, attempt: Int = 0) {
        guard let invocation = try? BinaryEncoder().encode(EditorInvocation.settings(values: bytes)) else { return }
        let id: Int32 = lock.withLock {
            defer { nextID = nextID == Int32.min ? -1 : nextID - 1 }
            return nextID
        }
        // Off whatever thread a reset arrived on: the model's own, for a
        // local one, which `invoke` may wait on.
        DispatchQueue.global(qos: .utility).async { [weak self, weak channel] in
            guard let self, let channel else { return }
            // Busy (sixteen requests unanswered): try again shortly.
            if channel.invoke(id, invocation) == 1, attempt < 20 {
                DispatchQueue.global(qos: .utility).asyncAfter(deadline: .now() + 0.1) { [weak self, weak channel] in
                    guard let self, let channel else { return }
                    self.send(bytes, to: channel, attempt: attempt + 1)
                }
            }
        }
    }
}

/// `WorkspaceExtensions` that hands each model its settings: what the
/// session uses, around the local or remote one.
struct SettingsDeliveringExtensions: WorkspaceExtensions {
    let base: any WorkspaceExtensions
    let relay: ExtensionSettingsRelay

    func openModel(
        extensionID: String, instanceKey: String, modelURL: URL, workspaceRoot: String,
        onMessage: @escaping @Sendable ([UInt8]) -> Void,
        onReset: @escaping @Sendable () -> Void,
        onError: @escaping @Sendable (String) -> Void,
        onLog: @escaping @Sendable (GuestLogLine) -> Void,
        onEditorAction: @escaping @Sendable (ModelEditorAction) -> Void,
        onReply: @escaping @Sendable (Int32, [UInt8]) -> Void
    ) -> any ExtensionModelChannel {
        let box = ExtensionSettingsRelay.ChannelBox(extensionID: extensionID)
        let relay = relay
        let channel = base.openModel(
            extensionID: extensionID, instanceKey: instanceKey, modelURL: modelURL, workspaceRoot: workspaceRoot,
            onMessage: onMessage,
            onReset: {
                if let channel = box.resetHappened() { relay.deliver(to: box, channel: channel) }
                onReset()
            },
            onError: onError, onLog: onLog, onEditorAction: onEditorAction,
            onReply: { id, bytes in
                guard !ExtensionSettingsRelay.isSettingsReply(id) else { return }
                onReply(id, bytes)
            })
        let wrapped = SettingsChannel(base: channel, box: box, relay: relay)
        relay.register(box)
        if box.attach(wrapped) { relay.deliver(to: box, channel: wrapped) }
        return wrapped
    }
}

/// The caller's channel, which leaves the relay when closed.
private final class SettingsChannel: ExtensionModelChannel, @unchecked Sendable {
    private let base: any ExtensionModelChannel
    private let box: ExtensionSettingsRelay.ChannelBox
    private let relay: ExtensionSettingsRelay

    init(base: any ExtensionModelChannel, box: ExtensionSettingsRelay.ChannelBox, relay: ExtensionSettingsRelay) {
        self.base = base
        self.box = box
        self.relay = relay
    }

    func send(_ bytes: [UInt8]) -> Int32 { base.send(bytes) }
    func reset() { base.reset() }
    func invoke(_ id: Int32, _ bytes: [UInt8]) -> Int32 { base.invoke(id, bytes) }
    func abandon(_ id: Int32) { base.abandon(id) }
    func close() {
        box.close()
        relay.unregister(box)
        base.close()
    }
}
