import Foundation
import LavaForgeCore
import LavaUI
import Observation

/// Observable UI state for the Build Catalog overlay.
///
/// Kept independent of `ForgeSession` so the same overlay and state can be
/// reused directly inside a standalone `LavaForgeEngine` HUD once `canvas/`
/// and `LavaUI` are integrated into the engine.
@Observable
final class BuildCatalogState {
    /// Current search filter query (preserved across open/close).
    var searchQuery: String = ""
    /// Expanded branch IDs in the nested catalog tree.
    var expandedBranches: Set<String> = [
        "Hydraulics",
        "Hydraulics/Pipes",
        "Hydraulics/Pipes/Straight",
        "Structures",
        "Power",
    ]
    /// Single unified highlight cursor (driven by initial selection, keyboard
    /// navigation, or mouse hover) — always drives the right preview pane and
    /// what `Enter` selects.
    var highlightedPartId: String?
    /// Whether the highlighted row should request `scrollIntoView`. Enabled on
    /// keyboard navigation and search clear; disabled on open and hover so
    /// reopening preserves the exact remembered scroll position.
    var scrollToHighlighted: Bool = false

    /// Remembers the tree's exact scroll offset across close/reopen so the
    /// list opens at the same pixel position before the first frame is drawn.
    @ObservationIgnored let listScrollPosition = ScrollPosition()
    @ObservationIgnored private var thumbnails: [String: UIImage] = [:]
    @ObservationIgnored private var failedThumbnails: Set<String> = []

    /// Directories searched for `.glb` part models when rendering thumbnails.
    static func defaultModelSearchDirs(scenePath: String?) -> [URL] {
        var dirs: [URL] = []
        let fm = FileManager.default

        if let scenePath, !scenePath.isEmpty {
            let sceneDir = URL(fileURLWithPath: scenePath).deletingLastPathComponent()
            let ownParts = sceneDir.appendingPathComponent("Parts", isDirectory: true)
            if fm.fileExists(atPath: ownParts.path) {
                dirs.append(ownParts)
            }
        }

        // SwiftPM places sibling executable resource bundles next to the binary
        // (e.g. `<pkg>_LavaForgeEngine.resources/Parts`).
        let execDir = URL(fileURLWithPath: CommandLine.arguments[0])
            .resolvingSymlinksInPath()
            .deletingLastPathComponent()
        if let entries = try? fm.contentsOfDirectory(
            at: execDir, includingPropertiesForKeys: nil, options: [.skipsHiddenFiles]
        ) {
            for entry in entries where entry.lastPathComponent.hasSuffix("_LavaForgeEngine.resources") {
                let partsDir = entry.appendingPathComponent("Parts", isDirectory: true)
                if fm.fileExists(atPath: partsDir.path) {
                    dirs.append(partsDir)
                }
            }
        }

        // Dev-tree fallback: current working directory or ancestor repo root.
        let cwdParts = URL(fileURLWithPath: fm.currentDirectoryPath)
            .appendingPathComponent("Sources/LavaForgeEngine/Resources/Parts", isDirectory: true)
        if fm.fileExists(atPath: cwdParts.path) {
            dirs.append(cwdParts)
        }
        var walk = execDir
        for _ in 0..<6 {
            let candidate = walk.appendingPathComponent(
                "Sources/LavaForgeEngine/Resources/Parts", isDirectory: true
            )
            if fm.fileExists(atPath: candidate.path), !dirs.contains(candidate) {
                dirs.append(candidate)
                break
            }
            let parent = walk.deletingLastPathComponent()
            if parent.path == walk.path { break }
            walk = parent
        }
        return dirs
    }

    func isExpanded(_ branchId: String, searching: Bool) -> Bool {
        searching || expandedBranches.contains(branchId)
    }

    func toggleBranch(_ branchId: String) {
        if expandedBranches.contains(branchId) {
            expandedBranches.remove(branchId)
        } else {
            expandedBranches.insert(branchId)
        }
    }

    func expandAll(in nodes: [BuildCatalogNode]) {
        func collect(_ list: [BuildCatalogNode]) {
            for node in list {
                expandedBranches.insert(node.id)
                collect(node.children)
            }
        }
        collect(nodes)
    }

    func collapseAll() {
        expandedBranches.removeAll()
    }

    /// Ensure every ancestor branch of `part` is expanded so the active part is visible.
    func reveal(_ part: PartDef) {
        var prefix = ""
        for segment in part.effectivePath {
            prefix = prefix.isEmpty ? segment : "\(prefix)/\(segment)"
            expandedBranches.insert(prefix)
        }
    }

    /// Flattened list of currently visible leaf parts in display order,
    /// respecting the preserved search query and collapsed branches.
    func visibleParts(in catalog: PartCatalog) -> [PartDef] {
        let query = searchQuery.trimmingCharacters(in: .whitespacesAndNewlines)
        let searching = !query.isEmpty
        let tree = catalog.buildTree(matching: query)
        var out: [PartDef] = []
        func walk(_ nodes: [BuildCatalogNode]) {
            for node in nodes {
                guard isExpanded(node.id, searching: searching) else { continue }
                walk(node.children)
                out.append(contentsOf: node.parts)
            }
        }
        walk(tree)
        return out
    }

    /// Prepares highlight before the overlay mounts, preserving the remembered
    /// `listScrollPosition` and `searchQuery`.
    func prepareForOpen(selectedPartId: String, catalog: PartCatalog) {
        if let current = catalog[selectedPartId] {
            reveal(current)
        }
        let visible = visibleParts(in: catalog)
        if visible.contains(where: { $0.id == selectedPartId }) {
            highlightedPartId = selectedPartId
        } else {
            highlightedPartId = visible.first?.id
        }
        scrollToHighlighted = false
    }

    /// Resolves the active highlighted part against the currently visible items.
    func resolvedHighlightedPart(in catalog: PartCatalog, selectedPartId: String) -> PartDef? {
        let visible = visibleParts(in: catalog)
        if let id = highlightedPartId, let found = visible.first(where: { $0.id == id }) {
            return found
        }
        if let found = visible.first(where: { $0.id == selectedPartId }) {
            return found
        }
        return visible.first
    }

    /// Moves the highlight cursor up (`delta < 0`) or down (`delta > 0`) through
    /// the visible parts list with wrap-around.
    func moveHighlight(delta: Int, catalog: PartCatalog, selectedPartId: String) {
        let visible = visibleParts(in: catalog)
        guard !visible.isEmpty else { return }
        let currentId = highlightedPartId ?? selectedPartId
        let currentIdx = visible.firstIndex(where: { $0.id == currentId })
        let nextIdx: Int
        if let idx = currentIdx {
            nextIdx = (idx + delta + visible.count) % visible.count
        } else {
            nextIdx = delta >= 0 ? 0 : visible.count - 1
        }
        scrollToHighlighted = true
        highlightedPartId = visible[nextIdx].id
    }

    /// Lazily renders and uploads a 3D isometric preview image for `part`.
    func thumbnail(
        for part: PartDef,
        resources: any GPUResourceHost,
        modelSearchDirs: [URL]
    ) -> UIImage? {
        if let cached = thumbnails[part.id] { return cached }
        if failedThumbnails.contains(part.id) { return nil }

        let w = 240
        let h = 148
        let rgba = PartThumbnailRenderer.render(
            part, width: w, height: h, modelSearchDirs: modelSearchDirs
        )
        guard let png = Editor.encodePng(pixels: rgba, width: UInt32(w), height: UInt32(h), maxSide: 0),
              !png.isEmpty,
              let image = resources.registerImage(data: png, maxPixelSize: UInt32(max(w, h)))
        else {
            failedThumbnails.insert(part.id)
            return nil
        }
        thumbnails[part.id] = image
        return image
    }
}

/// Floating Build Catalog overlay with nested tree hierarchy, live search,
/// keyboard navigation, 3D isometric part previews, descriptions, and specs.
struct BuildCatalogOverlay: View {
    let catalog: PartCatalog
    let selectedPartId: String
    let resources: any GPUResourceHost
    let modelSearchDirs: [URL]
    @Bindable var state: BuildCatalogState
    let onSelectPart: (PartDef) -> Void
    let onClose: () -> Void

    private static let titleFont = FontStore.default.map { FontStore.derived(from: $0, pixelSize: 15) }
    private static let headingFont = FontStore.default.map { FontStore.derived(from: $0, pixelSize: 14) }
    private static let branchFont = FontStore.default.map { FontStore.derived(from: $0, pixelSize: 12.5) }
    private static let itemFont = FontStore.default.map { FontStore.derived(from: $0, pixelSize: 12.5) }
    private static let smallFont = FontStore.default.map { FontStore.derived(from: $0, pixelSize: 11.5) }
    private static let monoFont = FontStore.default.map { FontStore.derived(from: $0, pixelSize: 11.5) }

    var body: some View {
        let query = state.searchQuery.trimmingCharacters(in: .whitespacesAndNewlines)
        let searching = !query.isEmpty
        let tree = catalog.buildTree(matching: query)
        let matchCount = tree.reduce(0) { $0 + $1.totalPartCount }
        let totalCount = catalog.allParts.count

        let inspectedPart = state.resolvedHighlightedPart(in: catalog, selectedPartId: selectedPartId)
        let highlightedId = inspectedPart?.id

        let subtleBtn = ButtonStyle(
            background: Color.clear,
            hover: Theme.current.hover,
            cornerRadius: 5,
            padding: 4
        )

        VStack(width: .pt(560), height: .pt(435), spacing: 0) {
            // MARK: Header
            HStack(alignment: .center, spacing: 8) {
                Text("Build Catalog", color: Theme.current.textPrimary, font: Self.titleFont)
                Text(
                    searching ? "\(matchCount) / \(totalCount)" : "\(totalCount) parts",
                    color: Theme.current.textSecondary,
                    font: Self.smallFont
                )
                .padding(EdgeInsets(top: 2, leading: 6, bottom: 2, trailing: 6))
                .background(Theme.current.background.opacity(0.65))
                .cornerRadius(4)
                Spacer()
                if !searching {
                    let allOpen = !state.expandedBranches.isEmpty
                    Button(allOpen ? "Collapse" : "Expand", style: subtleBtn) {
                        if allOpen { state.collapseAll() } else { state.expandAll(in: tree) }
                    }
                    .agentId("build-catalog-toggle-all")
                }
                Button("×", style: subtleBtn) {
                    onClose()
                }
                .agentId("build-catalog-close")
            }
            .padding(EdgeInsets(top: 8, leading: 12, bottom: 8, trailing: 10))

            // MARK: Search Bar
            HStack(alignment: .center, spacing: 6) {
                TextField(
                    text: $state.searchQuery,
                    placeholder: "Search parts, categories, specs…",
                    autoFocus: true,
                    selectionOnFocus: .all,
                    onCancel: onClose,
                    onSubmit: {
                        if let part = state.resolvedHighlightedPart(in: catalog, selectedPartId: selectedPartId) {
                            onSelectPart(part)
                        }
                    }
                )
                .onKey { event in
                    switch event.key {
                    case KeyCode.up:
                        state.moveHighlight(delta: -1, catalog: catalog, selectedPartId: selectedPartId)
                        return true
                    case KeyCode.down:
                        state.moveHighlight(delta: 1, catalog: catalog, selectedPartId: selectedPartId)
                        return true
                    default:
                        return false
                    }
                }
                .flexGrow(1)
                .frame(height: .pt(28))
                .agentId("build-catalog-search")

                if !state.searchQuery.isEmpty {
                    Button("Clear", style: subtleBtn) {
                        state.searchQuery = ""
                        state.prepareForOpen(selectedPartId: selectedPartId, catalog: catalog)
                        state.scrollToHighlighted = true
                    }
                    .agentId("build-catalog-clear-search")
                }
            }
            .padding(EdgeInsets(top: 0, leading: 12, bottom: 8, trailing: 12))

            Divider(.horizontal, style: DividerStyle(thickness: 1, spacing: 0, color: Theme.current.border))

            // MARK: Split Body (Tree + Detail Preview)
            HStack(flexGrow: 1, spacing: 0) {
                // Left: Nested Hierarchy Tree
                VStack(width: .pt(245), spacing: 0) {
                    ScrollView(.vertical, position: state.listScrollPosition) {
                        VStack(spacing: 2) {
                            if tree.isEmpty {
                                VStack(alignment: .center, spacing: 6) {
                                    Text("No matching parts", color: Theme.current.textSecondary, font: Self.branchFont)
                                    Text("Try a different name, category, or spec.", color: Theme.current.textSecondary.opacity(0.75), font: Self.smallFont)
                                }
                                .padding(EdgeInsets(top: 24, leading: 12, bottom: 12, trailing: 12))
                            } else {
                                ForEach(tree) { node in
                                    CatalogBranchView(
                                        node: node,
                                        depth: 0,
                                        searching: searching,
                                        selectedPartId: selectedPartId,
                                        highlightedPartId: highlightedId,
                                        state: state,
                                        onSelectPart: onSelectPart
                                    )
                                }
                            }
                        }
                        .padding(EdgeInsets(top: 6, leading: 6, bottom: 8, trailing: 6))
                    }
                    .flexGrow(1)
                    .frame(minHeight: 0)
                }
                .background(Theme.current.background.opacity(0.35))

                Divider(.vertical, style: DividerStyle(thickness: 1, spacing: 0, color: Theme.current.border))

                // Right: Highlighted Element Details & 3D Preview
                VStack(flexGrow: 1, spacing: 0) {
                    if let part = inspectedPart {
                        ScrollView(.vertical) {
                            VStack(spacing: 8) {
                                // 3D Isometric Thumbnail
                                HStack(alignment: .center) {
                                    Spacer()
                                    if let img = state.thumbnail(
                                        for: part, resources: resources, modelSearchDirs: modelSearchDirs
                                    ) {
                                        Image(img, width: .pt(240), height: .pt(148), contentMode: .fit)
                                            .cornerRadius(8)
                                            .border(Theme.current.border, width: 1)
                                            .agentId("build-catalog-preview")
                                    } else {
                                        VStack(width: .pt(240), height: .pt(148), alignment: .center) {
                                            Spacer()
                                            Text("No preview", color: Theme.current.textSecondary, font: Self.smallFont)
                                            Spacer()
                                        }
                                        .background(Theme.current.background)
                                        .cornerRadius(8)
                                        .border(Theme.current.border, width: 1)
                                    }
                                    Spacer()
                                }

                                // Name & Breadcrumb
                                VStack(spacing: 2) {
                                    HStack(alignment: .center, spacing: 8) {
                                        Text(part.displayName, color: Theme.current.textPrimary, font: Self.headingFont)
                                            .agentId("build-catalog-detail-title")
                                        Spacer()
                                        if part.id == selectedPartId {
                                            Text("Active", color: Theme.current.textPrimary, font: Self.smallFont)
                                                .padding(EdgeInsets(top: 2, leading: 6, bottom: 2, trailing: 6))
                                                .background(Theme.current.selectionFill)
                                                .cornerRadius(4)
                                        }
                                    }
                                    Text(
                                        part.effectivePath.joined(separator: " › "),
                                        color: Theme.current.textSecondary,
                                        font: Self.smallFont
                                    )
                                }

                                // Description
                                Text(part.effectiveSummary, color: Theme.current.textPrimary.opacity(0.92), font: Self.itemFont)
                                    .agentId("build-catalog-detail-desc")

                                Divider(.horizontal, style: DividerStyle(thickness: 1, spacing: 1, color: Theme.current.border.opacity(0.7)))

                                // Technical Specs
                                VStack(spacing: 3) {
                                    ForEach(Array(part.specRows.enumerated()), id: \.offset) { _, row in
                                        HStack(alignment: .center, spacing: 8) {
                                            Text(row.label, color: Theme.current.textSecondary, font: Self.smallFont)
                                                .frame(width: .pt(72))
                                            Text(row.value, color: Theme.current.textPrimary, font: Self.monoFont)
                                                .flexShrink(1)
                                        }
                                    }
                                }
                            }
                            .padding(EdgeInsets(top: 10, leading: 12, bottom: 10, trailing: 12))
                        }
                        .flexGrow(1)
                        .frame(minHeight: 0)

                        Divider(.horizontal, style: DividerStyle(thickness: 1, spacing: 0, color: Theme.current.border))

                        // Subtle Hint Footer
                        HStack(alignment: .center, spacing: 8) {
                            Text(part.id, color: Theme.current.textSecondary.opacity(0.7), font: Self.smallFont)
                            Spacer()
                            Text("↑↓ Move · Enter Select · Esc Close", color: Theme.current.textSecondary.opacity(0.7), font: Self.smallFont)
                        }
                        .padding(EdgeInsets(top: 6, leading: 12, bottom: 6, trailing: 12))
                    } else {
                        Spacer()
                        HStack(alignment: .center) {
                            Spacer()
                            Text("No matching parts", color: Theme.current.textSecondary)
                            Spacer()
                        }
                        Spacer()
                    }
                }
            }
            .frame(minHeight: 0)
        }
        .background(Theme.current.panel.opacity(0.96))
        .cornerRadius(10)
        .border(Theme.current.border, width: 1)
        .agentId("build-catalog-overlay")
    }
}

/// Recursive view for one branch of the nested build catalog tree.
private struct CatalogBranchView: View {
    let node: BuildCatalogNode
    let depth: Int
    let searching: Bool
    let selectedPartId: String
    let highlightedPartId: String?
    @Bindable var state: BuildCatalogState
    let onSelectPart: (PartDef) -> Void

    private static let branchFont = FontStore.default.map { FontStore.derived(from: $0, pixelSize: 12.5) }
    private static let itemFont = FontStore.default.map { FontStore.derived(from: $0, pixelSize: 12.5) }
    private static let countFont = FontStore.default.map { FontStore.derived(from: $0, pixelSize: 11) }

    var body: some View {
        let expanded = state.isExpanded(node.id, searching: searching)
        let indent = Float(depth) * 12.0

        VStack(spacing: 1) {
            // Branch Header Row
            HStack(alignment: .center, spacing: 5, onClick: {
                if !searching {
                    state.toggleBranch(node.id)
                }
            }) {
                Text(expanded ? "▾" : "▸", color: Theme.current.textSecondary, font: Self.branchFont)
                    .frame(width: .pt(12))
                Text(node.title, color: Theme.current.textPrimary, font: Self.branchFont, lineLimit: 1)
                    .flexShrink(1)
                Spacer()
                Text("\(node.totalPartCount)", color: Theme.current.textSecondary.opacity(0.8), font: Self.countFont)
            }
            .padding(EdgeInsets(top: 4, leading: 6 + indent, bottom: 4, trailing: 6))
            .cornerRadius(5)
            .hoverBackground(Theme.current.hover)
            .cursor(.pointer)
            .agentId("catalog-branch-\(node.id)")

            if expanded {
                // Nested child branches
                ForEach(node.children) { child in
                    CatalogBranchView(
                        node: child,
                        depth: depth + 1,
                        searching: searching,
                        selectedPartId: selectedPartId,
                        highlightedPartId: highlightedPartId,
                        state: state,
                        onSelectPart: onSelectPart
                    )
                }

                // Leaf parts in this branch
                ForEach(node.parts, id: \.id) { part in
                    let isHighlighted = part.id == highlightedPartId
                    let isEquipped = part.id == selectedPartId
                    let swatchColor = partSwatchColor(part)
                    let partIndent = Float(depth + 1) * 12.0

                    HStack(alignment: .center, spacing: 7, onClick: {
                        onSelectPart(part)
                    }) {
                        HStack(width: .pt(8), height: .pt(8)) {}
                            .background(swatchColor)
                            .cornerRadius(2)
                        Text(
                            part.displayName,
                            color: isHighlighted ? Color(r: 1, g: 1, b: 1) : Theme.current.textPrimary,
                            font: Self.itemFont,
                            lineLimit: 1
                        )
                        .flexShrink(1)
                        Spacer()
                        if isEquipped {
                            Text("●", color: Theme.current.accent, font: Self.countFont)
                        }
                    }
                    .padding(EdgeInsets(top: 4, leading: 10 + partIndent, bottom: 4, trailing: 8))
                    .background(isHighlighted ? Theme.current.selectionFill : Color.clear)
                    .cornerRadius(5)
                    .hoverBackground(isHighlighted ? Theme.current.selectionFill : Theme.current.hover)
                    .cursor(.pointer)
                    .onHover { inside in
                        if inside && state.highlightedPartId != part.id {
                            state.scrollToHighlighted = false
                            state.highlightedPartId = part.id
                        }
                    }
                    .scrollIntoView(when: isHighlighted && state.scrollToHighlighted)
                    .agentId("catalog-part-\(part.id)")
                }
            }
        }
    }

    private func partSwatchColor(_ part: PartDef) -> Color {
        let c = part.defaultColor
        if c.count >= 3 {
            return Color(r: c[0], g: c[1], b: c[2])
        }
        return Theme.current.accent
    }
}
