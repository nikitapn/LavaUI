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
    /// Local transform of `selected` (identity when `selected < 0`).
    public var selectedTransform: Transform
    /// Material colour (sRGB RGBA) of `selected`.
    public var selectedColor: Vec4
    /// Emissive share (0…1) of `selected`.
    public var selectedEmissive: Float
    /// PBR metallic (0…1) and perceptual roughness (0.04…1) of `selected`.
    public var selectedMetallic: Float
    public var selectedRoughness: Float
    /// Fluid parameters of `selected` (default when `selected` is not a volume).
    public var selectedFluid: FluidParams
    /// Camera config of `selected` (default when `selected` is not a camera).
    public var selectedCamera: CameraConfig
    /// Light config of `selected` (default when `selected` is not a light).
    public var selectedLight: LightConfig
    public var selectedVoxel: VoxelConfig
    /// Of `selected` if it is loose, kg/m3; 0 for fixed.
    public var selectedDensity: Float
    /// Which of `selectedVoxel.springs` the flow slider sets, or -1.
    public var selectedSpring: Int32
    /// Whether the editor's auxiliary studio light and ambient IBL are active.
    public var studioLight: Bool
    /// Whether the engine's renderer asked for hardware ray tracing.
    public var rayTracing: Bool
    public var waterAging: Bool
    /// Somebody walks about in the scene.
    public var walking: Bool
    /// `selected`'s script parameters; empty for none.
    public var selectedScriptParameters: String
    /// Why `selected`'s binding did not take; empty when it did.
    public var selectedScriptProblem: String
    /// Every binding that did not take, one line each.
    public var scriptProblems: [String]
    /// Node ID currently shown in the separate Camera Preview window, or -1.
    public var previewCamera: Int32
    /// Active 3D viewport gizmo mode.
    public var gizmoMode: GizmoMode
    /// `selected`'s volume model; nil when it is not a volume.
    public var selectedModel: VolumeModel?
    /// A lamp volume's clips (`selected`'s).
    public var selectedClips: [LampClip]
    /// A volume's bulb intensity (`selected`'s; the default when not a volume).
    public var selectedBulbIntensity: Float
    /// The scene's sky; nil for none.
    public var sky: SkySettings?
    /// What Undo and Redo would take back or do again ("Move Cube"); empty
    /// when there is nothing.
    public var undoLabel: String
    public var redoLabel: String

    public init(
        nodes: [Entry], selected: Int32, paused: Bool,
        selectedTransform: Transform = Transform(),
        selectedColor: Vec4 = Vec4(0.8, 0.8, 0.8, 1),
        selectedEmissive: Float = 0,
        selectedMetallic: Float = 0,
        selectedRoughness: Float = 0.45,
        selectedFluid: FluidParams = FluidParams(),
        selectedCamera: CameraConfig = CameraConfig(),
        selectedLight: LightConfig = LightConfig(),
        selectedVoxel: VoxelConfig = VoxelConfig(),
        selectedDensity: Float = 0,
        selectedSpring: Int32 = -1,
        studioLight: Bool = true,
        rayTracing: Bool = true, waterAging: Bool = true, walking: Bool = false,
        selectedScriptParameters: String = "",
        selectedScriptProblem: String = "",
        scriptProblems: [String] = [],
        previewCamera: Int32 = -1,
        gizmoMode: GizmoMode = .move,
        selectedModel: VolumeModel? = nil,
        selectedClips: [LampClip] = [],
        selectedBulbIntensity: Float = MetaballVolume.defaultBulbIntensity,
        sky: SkySettings? = nil,
        undoLabel: String = "",
        redoLabel: String = ""
    ) {
        self.sky = sky
        self.nodes = nodes
        self.selected = selected
        self.paused = paused
        self.selectedTransform = selectedTransform
        self.selectedColor = selectedColor
        self.selectedEmissive = selectedEmissive
        self.selectedMetallic = selectedMetallic
        self.selectedRoughness = selectedRoughness
        self.selectedFluid = selectedFluid
        self.selectedCamera = selectedCamera
        self.selectedLight = selectedLight
        self.selectedVoxel = selectedVoxel
        self.selectedDensity = selectedDensity
        self.selectedSpring = selectedSpring
        self.studioLight = studioLight
        self.rayTracing = rayTracing
        self.waterAging = waterAging
        self.walking = walking
        self.selectedScriptParameters = selectedScriptParameters
        self.selectedScriptProblem = selectedScriptProblem
        self.scriptProblems = scriptProblems
        self.previewCamera = previewCamera
        self.gizmoMode = gizmoMode
        self.selectedModel = selectedModel
        self.selectedClips = selectedClips
        self.selectedBulbIntensity = selectedBulbIntensity
        self.undoLabel = undoLabel
        self.redoLabel = redoLabel
    }

    public init(
        _ scene: Scene, selected: Int32, paused: Bool,
        gizmoMode: GizmoMode = .move, previewCamera: Int32 = -1,
        studioLight: Bool = true, rayTracing: Bool = true, waterAging: Bool = true, walking: Bool = false,
        scriptProblems: [String] = [], selectedScriptProblem: String = "", selectedSpring: Int32 = -1,
        undoLabel: String = "", redoLabel: String = ""
    ) {
        let sel = scene[selected]
        self.init(
            nodes: scene.nodes.map {
                Entry(id: $0.id, parent: $0.parent, name: $0.name, shape: $0.shape, script: $0.script?.name ?? "")
            },
            selected: selected, paused: paused,
            selectedTransform: sel?.transform ?? Transform(),
            selectedColor: sel?.color ?? Vec4(0.8, 0.8, 0.8, 1),
            selectedEmissive: sel?.emissive ?? 0,
            selectedMetallic: sel?.metallic ?? 0,
            selectedRoughness: sel?.roughness ?? 0.45,
            selectedFluid: sel?.volume?.fluid ?? FluidParams(),
            selectedCamera: sel?.camera ?? CameraConfig(),
            selectedLight: sel?.light ?? LightConfig(),
            selectedVoxel: sel?.voxel ?? VoxelConfig(),
            selectedDensity: sel?.loose?.density ?? 0,
            selectedSpring: selectedSpring,
            studioLight: studioLight,
            rayTracing: rayTracing, waterAging: waterAging, walking: walking,
            selectedScriptParameters: sel?.script?.parameters ?? "",
            selectedScriptProblem: selectedScriptProblem,
            scriptProblems: scriptProblems,
            previewCamera: previewCamera,
            gizmoMode: gizmoMode,
            selectedModel: sel?.volume?.model,
            selectedClips: sel?.volume?.clips ?? [],
            selectedBulbIntensity: sel?.volume?.bulbIntensity ?? MetaballVolume.defaultBulbIntensity,
            sky: scene.sky.map(SkySettings.init),
            undoLabel: undoLabel, redoLabel: redoLabel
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
