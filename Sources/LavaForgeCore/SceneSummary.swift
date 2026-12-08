/// What the scene tree shows: names and shape, no transforms.
public struct SceneSummary: Equatable, Sendable {
    public struct Entry: Equatable, Sendable {
        public var id: Int32
        public var parent: Int32
        public var name: String
        public var shape: Shape
        /// The bound script's name; empty for none.
        public var script: String

        public init(id: Int32, parent: Int32, name: String, shape: Shape, script: String = "") {
            self.id = id
            self.parent = parent
            self.name = name
            self.shape = shape
            self.script = script
        }
    }

    public var nodes: [Entry]
    /// -1 for none.
    public var selected: Int32
    public var paused: Bool

    public init(nodes: [Entry], selected: Int32, paused: Bool) {
        self.nodes = nodes
        self.selected = selected
        self.paused = paused
    }

    public init(_ scene: Scene, selected: Int32, paused: Bool) {
        self.init(
            nodes: scene.nodes.map {
                Entry(id: $0.id, parent: $0.parent, name: $0.name, shape: $0.shape, script: $0.script?.name ?? "")
            },
            selected: selected, paused: paused
        )
    }

    /// How deep each node sits, in `nodes` order — for indenting a row.
    public func depths() -> [Int] {
        var byID: [Int32: Int] = [:]
        return nodes.map { node in
            let depth = node.parent == -1 ? 0 : (byID[node.parent] ?? -1) + 1
            byID[node.id] = depth
            return depth
        }
    }
}
