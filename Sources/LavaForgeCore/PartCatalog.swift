import Foundation
import LavaForgeMath

/// One branch in the nested build catalog hierarchy.
public struct BuildCatalogNode: Identifiable, Equatable, Sendable {
    /// Stable path identifier joined with `"/"` (e.g. `"Hydraulics/Pipes/Straight"`).
    public var id: String
    public var title: String
    public var children: [BuildCatalogNode]
    public var parts: [PartDef]

    public var totalPartCount: Int {
        parts.count + children.reduce(0) { $0 + $1.totalPartCount }
    }

    public init(id: String, title: String, children: [BuildCatalogNode] = [], parts: [PartDef] = []) {
        self.id = id
        self.title = title
        self.children = children
        self.parts = parts
    }
}

/// Registry of built-in and project-loaded buildable 3D parts.
public struct PartCatalog: Sendable {
    public private(set) var orderedIds: [String] = []
    public private(set) var byId: [String: PartDef] = [:]

    public init(parts: [PartDef] = Self.builtInParts) {
        for part in parts {
            register(part)
        }
    }

    public static let `default` = PartCatalog()

    public subscript(id: String) -> PartDef? {
        byId[id]
    }

    public var allParts: [PartDef] {
        orderedIds.compactMap { byId[$0] }
    }

    public func parts(in category: PartCategory) -> [PartDef] {
        orderedIds.compactMap { id in
            guard let p = byId[id], p.category == category else { return nil }
            return p
        }
    }

    /// Build a nested category tree from all parts matching `query` (or all parts when empty).
    /// Preserves catalog registration order at every level and prunes empty branches.
    public func buildTree(matching query: String = "") -> [BuildCatalogNode] {
        let trimmed = query.trimmingCharacters(in: .whitespacesAndNewlines)
        let matching = allParts.filter { trimmed.isEmpty || $0.matchesSearch(trimmed) }

        final class Builder {
            let id: String
            let title: String
            var childOrder: [String] = []
            var children: [String: Builder] = [:]
            var parts: [PartDef] = []

            init(id: String, title: String) {
                self.id = id
                self.title = title
            }

            func insert(_ part: PartDef, along path: ArraySlice<String>) {
                guard let head = path.first else {
                    parts.append(part)
                    return
                }
                let nextId = id.isEmpty ? head : "\(id)/\(head)"
                let child: Builder
                if let existing = children[head] {
                    child = existing
                } else {
                    child = Builder(id: nextId, title: head)
                    children[head] = child
                    childOrder.append(head)
                }
                child.insert(part, along: path.dropFirst())
            }

            func freeze() -> BuildCatalogNode {
                BuildCatalogNode(
                    id: id,
                    title: title,
                    children: childOrder.map { children[$0]!.freeze() },
                    parts: parts
                )
            }
        }

        let root = Builder(id: "", title: "")
        for part in matching {
            root.insert(part, along: part.effectivePath[...])
        }
        return root.childOrder.map { root.children[$0]!.freeze() }
    }

    public mutating func register(_ part: PartDef) {
        if byId[part.id] == nil {
            orderedIds.append(part.id)
        }
        byId[part.id] = part
    }

    /// Merge external part definitions decoded from a JSON catalog file.
    public mutating func loadJSON(_ data: Data) throws {
        for def in try Self.parts(json: data) {
            register(def)
        }
    }

    /// The parts everybody has, in the order they are listed: Resources/parts.json,
    /// which the C++ runtime reads as well (forge/simulation/parts.hpp).
    /// Compiled in, so that no file has to come along with a program.
    public static let builtInParts: [PartDef] = {
        do {
            return try parts(json: Data(PackageResources.parts_json))
        } catch {
            preconditionFailure("parts.json: \(error)")
        }
    }()

    /// Parts from JSON. A footprint is a list of cells, or short for one:
    /// `{"box": [x, y, z]}`, or `{"tower": {"base", "top", "taper", "height"}}`
    /// (PartDef.towerFootprint).
    static func parts(json data: Data) throws -> [PartDef] {
        guard var list = try JSONSerialization.jsonObject(with: data) as? [[String: Any]] else {
            throw CocoaError(.propertyListReadCorrupt)
        }
        struct Short: Decodable {
            struct Tower: Decodable { var base: Int32, top: Int32, taper: Int32, height: Int32 }
            var box: Cell3?
            var tower: Tower?
        }
        for i in list.indices {
            guard let form = list[i]["footprint"] as? [String: Any] else { continue }
            let short = try JSONDecoder().decode(Short.self, from: JSONSerialization.data(withJSONObject: form))
            var cells: [Cell3] = []
            if let b = short.box {
                cells = PartDef.boxFootprint(b.x, b.y, b.z)
            } else if let t = short.tower {
                cells = PartDef.towerFootprint(base: t.base, top: t.top, taper: t.taper, height: t.height)
            }
            list[i]["footprint"] = cells.map { [$0.x, $0.y, $0.z] }
        }
        return try JSONDecoder().decode([PartDef].self, from: JSONSerialization.data(withJSONObject: list))
    }
}
