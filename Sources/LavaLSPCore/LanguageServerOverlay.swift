import Foundation

/// What an extension's model sets for a language server in its workspace
/// (`ModelEditor.configureServer`): a build's extension pointing clangd at
/// the build folder it selected, say. Applied over the server's
/// configuration after the settings files, and never written to one.
public struct LanguageServerOverlay: Codable, Sendable, Equatable {
    /// Appended to the server's command.
    public var arguments: [String]
    /// Merged over the server's: objects key by key, anything else replaced.
    public var initializationOptions: JSON?
    public var settings: JSON?

    public init(arguments: [String] = [], initializationOptions: JSON? = nil, settings: JSON? = nil) {
        self.arguments = arguments
        self.initializationOptions = initializationOptions
        self.settings = settings
    }

    private enum CodingKeys: String, CodingKey { case arguments, initializationOptions, settings }

    public init(from decoder: any Decoder) throws {
        let container = try decoder.container(keyedBy: CodingKeys.self)
        arguments = try container.decodeIfPresent([String].self, forKey: .arguments) ?? []
        initializationOptions = try container.decodeIfPresent(JSON.self, forKey: .initializationOptions)
        settings = try container.decodeIfPresent(JSON.self, forKey: .settings)
    }
}

extension LanguageServerConfig {
    /// The configuration with `overlays` applied in order.
    public func applying(_ overlays: [LanguageServerOverlay]) -> LanguageServerConfig {
        var config = self
        for overlay in overlays {
            config.command += overlay.arguments
            config.initializationOptions = JSON.merge(config.initializationOptions, overlay.initializationOptions)
            config.settings = JSON.merge(config.settings, overlay.settings)
        }
        return config
    }

    /// The same server, told apart from `other` only by its `settings`:
    /// those a running server can be sent, the rest need a restart.
    public func differsOnlyInSettings(from other: LanguageServerConfig) -> Bool {
        var same = other
        same.settings = settings
        return self == same && settings != other.settings
    }
}

extension JSON {
    /// `overlay` over `base`: objects merge key by key, at every level;
    /// anything else in `overlay` replaces what `base` had. A nil side
    /// leaves the other.
    public static func merge(_ base: JSON?, _ overlay: JSON?) -> JSON? {
        guard let overlay else { return base }
        guard case .object(var fields)? = base, case .object(let changes) = overlay else { return overlay }
        for (key, value) in changes { fields[key] = merge(fields[key], value) }
        return .object(fields)
    }
}
