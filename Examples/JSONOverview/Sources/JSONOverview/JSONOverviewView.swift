import LavaUIGuest

/// Interactive, Foundation-free JSON tree overview built with `LavaUIGuest`
/// and `LavaBinaryCoding.JSONValue`.
struct JSONOverviewView: View {
    let bold: UIFont
    let document: HostDocument

    @State private var descending = false
    @State private var collapsed: Set<String> = []
    @State private var filter = ""

    private var theme: Theme { Theme.current }

    private var stringColor: Color {
        let t = theme.textPrimary
        return Color(r: 0.22 * 0.78 + t.r * 0.22, g: 0.72 * 0.78 + t.g * 0.22, b: 0.42 * 0.78 + t.b * 0.22)
    }

    private var numberColor: Color {
        let t = theme.textPrimary
        return Color(r: 0.35 * 0.78 + t.r * 0.22, g: 0.62 * 0.78 + t.g * 0.22, b: 0.96 * 0.78 + t.b * 0.22)
    }

    private var boolColor: Color {
        let t = theme.textPrimary
        return Color(r: 0.92 * 0.78 + t.r * 0.22, g: 0.66 * 0.78 + t.g * 0.22, b: 0.24 * 0.78 + t.b * 0.22)
    }

    private var errorColor: Color {
        let t = theme.textPrimary
        return Color(r: 0.88 * 0.8 + t.r * 0.2, g: 0.24 * 0.8 + t.g * 0.2, b: 0.24 * 0.8 + t.b * 0.2)
    }

    var body: some View {
        let fileName = Self.fileName(from: document.path)
        let trimmed = document.text.drop { $0 == " " || $0 == "\n" || $0 == "\r" || $0 == "\t" }
        let parsed: JSONValue? = trimmed.isEmpty ? nil : JSONValue.parse(document.text.utf8)
        let query = filter.lowercased()

        let rows: [TreeRow]
        let containerPaths: Set<String>
        let totalNodes: Int
        if let parsed {
            let built = Self.flatten(
                value: parsed,
                descending: descending,
                collapsed: collapsed,
                query: query
            )
            rows = built.rows
            containerPaths = built.containers
            totalNodes = built.totalNodes
        } else {
            rows = []
            containerPaths = []
            totalNodes = 0
        }

        return VStack(spacing: 8) {
            HStack(spacing: 8) {
                Text(fileName, color: theme.textPrimary, lineLimit: 1).font(bold)
                if parsed != nil {
                    Text("\(totalNodes) nodes", color: theme.textSecondary, lineLimit: 1)
                }
                Spacer()
                Button(descending ? "Order: Z → A" : "Order: A → Z") {
                    descending.toggle()
                }
                Button("Expand All", isEnabled: !collapsed.isEmpty) {
                    collapsed.removeAll()
                }
                Button("Collapse All", isEnabled: !containerPaths.isEmpty && collapsed.count < containerPaths.count) {
                    collapsed = containerPaths
                }
            }
            .flexShrink(0)

            TextField(text: $filter, placeholder: "Filter keys or values…")
                .flexShrink(0)

            if trimmed.isEmpty {
                VStack(spacing: 4) {
                    Text("Empty JSON document.", color: theme.textSecondary)
                }
                .padding(12)
                .flexGrow(1)
            } else if parsed == nil {
                VStack(spacing: 6) {
                    Text("Invalid JSON", color: errorColor).font(bold)
                    Text("Fix the JSON syntax in the editor tab — this overview updates live as you type.",
                         color: theme.textSecondary)
                }
                .padding(12)
                .background(theme.panel)
                .cornerRadius(theme.cornerRadius)
                .flexGrow(1)
            } else if rows.isEmpty {
                VStack(spacing: 4) {
                    Text("No entries match \"\(filter)\".", color: theme.textSecondary)
                }
                .padding(12)
                .flexGrow(1)
            } else {
                ScrollView(.vertical) {
                    VStack(spacing: 2) {
                        ForEach(rows, id: \.path) { row in
                            rowView(row)
                        }
                    }
                    .padding(.vertical, 4)
                }
                .flexGrow(1)
            }
        }
        .padding(12)
        .background(theme.background)
    }

    private func rowView(_ row: TreeRow) -> some View {
        let indent = Float(row.depth) * 16
        return HStack(spacing: 6) {
            if row.isContainer {
                let marker = row.isCollapsed ? "▸ " : "▾ "
                Text(marker + row.label, color: theme.textPrimary, lineLimit: 1, onClick: {
                    if collapsed.contains(row.path) {
                        collapsed.remove(row.path)
                    } else {
                        collapsed.insert(row.path)
                    }
                })
                .font(bold)
                Text(row.valueText, color: theme.textMuted, lineLimit: 1)
            } else {
                Text("  " + row.label, color: theme.accent, lineLimit: 1)
                Text(row.valueText, color: colorFor(row.kind), lineLimit: 1)
            }
            Spacer()
        }
        .padding(.leading, indent)
        .padding(.vertical, 2)
    }

    private func colorFor(_ kind: TreeRow.ValueKind) -> Color {
        switch kind {
        case .container: theme.textMuted
        case .string: stringColor
        case .number: numberColor
        case .bool: boolColor
        case .null: theme.textMuted
        }
    }

    private static func fileName(from path: String) -> String {
        guard !path.isEmpty else { return "Untitled JSON" }
        if let slash = path.lastIndex(of: "/") {
            let tail = path[path.index(after: slash)...]
            if !tail.isEmpty { return String(tail) }
        }
        return path
    }

    // MARK: - Tree flattening

    private struct TreeRow: Equatable {
        enum ValueKind: Equatable {
            case container, string, number, bool, null
        }

        let path: String
        let depth: Int
        let label: String
        let valueText: String
        let kind: ValueKind
        let isContainer: Bool
        let isCollapsed: Bool
    }

    private struct Flattened {
        var rows: [TreeRow] = []
        var containers: Set<String> = []
        var totalNodes = 0
    }

    private static func flatten(
        value: JSONValue,
        descending: Bool,
        collapsed: Set<String>,
        query: String
    ) -> Flattened {
        var out = Flattened()
        // Cap rendered rows so huge JSON files stay responsive inside WASI.
        let maxRows = 500
        _ = visit(
            value: value,
            label: "$",
            path: "$",
            depth: 0,
            descending: descending,
            collapsed: collapsed,
            query: query,
            maxRows: maxRows,
            into: &out
        )
        return out
    }

    @discardableResult
    private static func visit(
        value: JSONValue,
        label: String,
        path: String,
        depth: Int,
        descending: Bool,
        collapsed: Set<String>,
        query: String,
        maxRows: Int,
        into out: inout Flattened
    ) -> Bool {
        out.totalNodes += 1
        let selfMatches = query.isEmpty || label.lowercased().contains(query)

        switch value {
        case .object(let members):
            out.containers.insert(path)
            let keys = members.keys.sorted { descending ? $0 > $1 : $0 < $1 }
            let isCollapsed = query.isEmpty && collapsed.contains(path)
            let summary = keys.isEmpty ? "{}" : "{\(keys.count)}"
            let insertIndex = out.rows.count
            if out.rows.count < maxRows {
                out.rows.append(TreeRow(
                    path: path, depth: depth, label: label, valueText: summary,
                    kind: .container, isContainer: true, isCollapsed: isCollapsed
                ))
            }
            var childMatched = false
            if !isCollapsed {
                for key in keys {
                    guard let child = members[key] else { continue }
                    let childPath = path + "." + key
                    if visit(value: child, label: key, path: childPath, depth: depth + 1,
                             descending: descending, collapsed: collapsed, query: query,
                             maxRows: maxRows, into: &out) {
                        childMatched = true
                    }
                }
            }
            let keep = selfMatches || childMatched
            if !keep, insertIndex < out.rows.count {
                out.rows.removeSubrange(insertIndex...)
            }
            return keep

        case .array(let items):
            out.containers.insert(path)
            let isCollapsed = query.isEmpty && collapsed.contains(path)
            let summary = items.isEmpty ? "[]" : "[\(items.count)]"
            let insertIndex = out.rows.count
            if out.rows.count < maxRows {
                out.rows.append(TreeRow(
                    path: path, depth: depth, label: label, valueText: summary,
                    kind: .container, isContainer: true, isCollapsed: isCollapsed
                ))
            }
            var childMatched = false
            if !isCollapsed {
                for (index, item) in items.enumerated() {
                    let childPath = "\(path)[\(index)]"
                    if visit(value: item, label: "[\(index)]", path: childPath, depth: depth + 1,
                             descending: descending, collapsed: collapsed, query: query,
                             maxRows: maxRows, into: &out) {
                        childMatched = true
                    }
                }
            }
            let keep = selfMatches || childMatched
            if !keep, insertIndex < out.rows.count {
                out.rows.removeSubrange(insertIndex...)
            }
            return keep

        case .string(let text):
            let formatted = Self.formatString(text)
            let keep = selfMatches || text.lowercased().contains(query)
            if keep, out.rows.count < maxRows {
                out.rows.append(TreeRow(
                    path: path, depth: depth, label: label + ":", valueText: formatted,
                    kind: .string, isContainer: false, isCollapsed: false
                ))
            }
            return keep

        case .number(let n):
            let formatted = Self.formatNumber(n)
            let keep = selfMatches || formatted.lowercased().contains(query)
            if keep, out.rows.count < maxRows {
                out.rows.append(TreeRow(
                    path: path, depth: depth, label: label + ":", valueText: formatted,
                    kind: .number, isContainer: false, isCollapsed: false
                ))
            }
            return keep

        case .bool(let b):
            let formatted = b ? "true" : "false"
            let keep = selfMatches || formatted.contains(query)
            if keep, out.rows.count < maxRows {
                out.rows.append(TreeRow(
                    path: path, depth: depth, label: label + ":", valueText: formatted,
                    kind: .bool, isContainer: false, isCollapsed: false
                ))
            }
            return keep

        case .null:
            let keep = selfMatches || "null".contains(query)
            if keep, out.rows.count < maxRows {
                out.rows.append(TreeRow(
                    path: path, depth: depth, label: label + ":", valueText: "null",
                    kind: .null, isContainer: false, isCollapsed: false
                ))
            }
            return keep
        }
    }

    private static func formatString(_ text: String) -> String {
        let singleLine = text.replacingOccurrences(of: "\n", with: "\\n")
        if singleLine.count > 120 {
            return "\"" + String(singleLine.prefix(117)) + "…\""
        }
        return "\"" + singleLine + "\""
    }

    private static func formatNumber(_ value: Double) -> String {
        if value.isFinite, value == value.rounded(.towardZero),
           value >= Double(Int64.min / 2), value <= Double(Int64.max / 2) {
            return String(Int64(value))
        }
        return String(value)
    }
}

private extension String {
    func replacingOccurrences(of target: String, with replacement: String) -> String {
        guard !target.isEmpty else { return self }
        var result = ""
        var current = startIndex
        while current < endIndex {
            if self[current...].hasPrefix(target) {
                result.append(contentsOf: replacement)
                current = index(current, offsetBy: target.count)
            } else {
                result.append(self[current])
                current = index(after: current)
            }
        }
        return result
    }
}
