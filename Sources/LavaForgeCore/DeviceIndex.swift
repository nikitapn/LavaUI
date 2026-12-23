/// The placed parts that something runs every frame: touchscreens, PLCs,
/// gates and turbines, each list in scene order.
///
/// Looking a part up in the catalog hashes its name and copies the entry, so
/// going through a town of 20,000 parts for these took longer than drawing
/// it. The lists are only made again when what is built has changed.
public struct DeviceIndex: Sendable {
    public struct Device: Sendable {
        public var ref: PartRef
        /// The volume its construct stands on, or `-1`.
        public var host: Int32
        /// As it was when the index was made. An edit to its state changes
        /// the constructs, and so makes a new index.
        public var part: PlacedPart
    }

    public private(set) var hmis: [Device] = []
    public private(set) var plcs: [Device] = []
    public private(set) var gates: [Device] = []
    public private(set) var turbines: [Device] = []
    private var constructs: [Construct] = []

    public init() {}

    /// Brings the lists up to date. Returns whether they had to be made again.
    @discardableResult
    public mutating func update(_ now: [Construct], catalog: PartCatalog) -> Bool {
        let same = constructs == now
        // Kept even when equal: arrays that share storage compare at once,
        // and an equal copy would be compared part by part every frame.
        constructs = now
        if same { return false }
        hmis = []
        plcs = []
        gates = []
        turbines = []
        // Few kinds, many parts: ask the catalog once for each.
        var kinds: [String: (gate: Bool, turbine: Bool)] = [:]
        for construct in now {
            for part in construct.parts {
                let kind = kinds[part.partId] ?? {
                    let def = catalog[part.partId]
                    var turbine = false
                    if case .turbine = def?.power?.role { turbine = true }
                    let kind = (gate: def?.panel != nil, turbine: turbine)
                    kinds[part.partId] = kind
                    return kind
                }()
                let hmi = part.partId == "logic.hmi", plc = part.partId == "logic.plc"
                guard kind.gate || kind.turbine || hmi || plc else { continue }
                let device = Device(
                    ref: PartRef(construct: construct.id, part: part.id), host: construct.hostNodeId, part: part
                )
                if kind.gate { gates.append(device) }
                if kind.turbine { turbines.append(device) }
                if hmi { hmis.append(device) }
                if plc { plcs.append(device) }
            }
        }
        return true
    }
}
