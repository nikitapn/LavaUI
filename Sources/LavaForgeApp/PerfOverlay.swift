import Foundation
import LavaForgeAPI
import LavaUI

/// Compact real-time performance HUD overlaid on the top-right of the viewport:
/// frame timing + budget badge + sparkline graph, renderer triangles/draws,
/// engine CPU/RAM/VRAM, CMS/DC mesher timing, and volumetric water tick timing
/// with its own budget indicator and sparkline.
struct PerfOverlay: View {
    @Bindable var session: ForgeSession

    private static let okColor = Color(r: 0.30, g: 0.82, b: 0.48)
    private static let warnColor = Color(r: 0.95, g: 0.72, b: 0.24)
    private static let badColor = Color(r: 0.95, g: 0.34, b: 0.34)
    private static let waterColor = Color(r: 0.26, g: 0.76, b: 0.92)
    private static let sleepColor = Color(r: 0.52, g: 0.62, b: 0.74)
    private static let cardBg = Color(r: 0.08, g: 0.09, b: 0.11, a: 0.86)
    private static let plotBg = Color(r: 0.05, g: 0.06, b: 0.08, a: 0.92)
    private static let dividerColor = Color(r: 1.0, g: 1.0, b: 1.0, a: 0.08)

    private static let monoSmall: UIFont? = {
        for path in [
            "/usr/share/fonts/TTF/JetBrainsMono-Regular.ttf",
            "/usr/share/fonts/TTF/DejaVuSansMono.ttf",
            "/usr/share/fonts/truetype/dejavu/DejaVuSansMono.ttf",
            "/usr/share/fonts/liberation/LiberationMono-Regular.ttf",
            "/usr/share/fonts/truetype/liberation/LiberationMono-Regular.ttf",
        ] {
            if let font = UIFont(path: path, pixelSize: 11) { return font }
        }
        return nil
    }()

    var body: some View {
        let stats = session.perfStats
        let frameHistory = session.frameTimeHistory
        let waterHistory = session.waterTickHistory
        let fg = Theme.current.textPrimary
        let muted = Theme.current.textSecondary
        let dim = Theme.current.textDim
        let font = Self.monoSmall

        return VStack(width: .pt(276), padding: 8, alignment: .stretch, spacing: 4) {
            if let st = stats {
                // ── Frame timing & budget ──
                let frameBudget: Float = 16.67
                let frameBadge: (String, Color) = st.frameMs <= frameBudget
                    ? ("OK", Self.okColor)
                    : (st.frameMs <= 33.34 ? ("SLOW", Self.warnColor) : ("OVER", Self.badColor))
                HStack(alignment: .center, spacing: 6) {
                    Text("FRAME", color: dim, font: font, lineLimit: 1)
                    Text(String(format: "%.1f ms · %.0f fps", st.frameMs, st.fps), color: fg, font: font, lineLimit: 1)
                    Spacer()
                    badge(frameBadge.0, color: frameBadge.1)
                }
                HStack(alignment: .center, spacing: 6) {
                    Text(String(format: "draw %.2f ms", st.drawCpuMs), color: muted, font: font, lineLimit: 1)
                    Spacer()
                    Text("\(st.viewportW)×\(st.viewportH) · \(st.rayTracing ? "RT" : "Cube")", color: muted, font: font, lineLimit: 1)
                }

                // ── Frame time sparkline ──
                Canvas(label: "perf-frame-graph", height: .pt(40)) { list, frame in
                    Self.drawGraph(
                        list: list,
                        frame: frame,
                        samples: frameHistory,
                        budget: frameBudget,
                        warnLimit: 33.34,
                        minScale: 40.0,
                        baseColor: Self.okColor
                    )
                }

                separator()

                // ── Renderer / CPU / Memory ──
                HStack(alignment: .center, spacing: 6) {
                    Text("RENDER", color: dim, font: font, lineLimit: 1)
                    Spacer()
                    Text("\(Self.formatCount(st.triangles)) tris · \(st.drawCalls) draws", color: fg, font: font, lineLimit: 1)
                }
                HStack(alignment: .center, spacing: 6) {
                    Text("CPU/MEM", color: dim, font: font, lineLimit: 1)
                    Spacer()
                    Text(String(format: "%.0f%% · %@", st.cpuPercent, Self.formatMB(st.ramMb)), color: fg, font: font, lineLimit: 1)
                }
                if st.vramUsedMb > 0 || st.vramBudgetMb > 0 {
                    HStack(alignment: .center, spacing: 6) {
                        Text("VRAM", color: dim, font: font, lineLimit: 1)
                        Spacer()
                        let vramText = st.vramBudgetMb > 0
                            ? "\(Self.formatMB(st.vramUsedMb)) / \(Self.formatMB(st.vramBudgetMb))"
                            : Self.formatMB(st.vramUsedMb)
                        Text(vramText, color: fg, font: font, lineLimit: 1)
                    }
                }

                // ── CMS / DC mesher ──
                if st.hasVoxel {
                    separator()
                    let modeTag = "\(st.cmsDualContour ? "DC" : "CMS") \(st.cmsUsingGpu ? "GPU" : "CPU")"
                    let auxText = st.cmsUsingGpu
                        ? String(format: "gpu %.1f ms", st.cmsGpuMs)
                        : String(format: "asm %.2f ms", st.cmsAssembleMs)
                    HStack(alignment: .center, spacing: 6) {
                        Text(modeTag, color: dim, font: font, lineLimit: 1)
                        Spacer()
                        Text(String(format: "%.1f ms · %@", st.cmsRemeshMs, auxText), color: fg, font: font, lineLimit: 1)
                    }
                    HStack(alignment: .center, spacing: 6) {
                        Text("\(st.cmsCachedBricks)/\(st.cmsLiveBricks) bricks", color: muted, font: font, lineLimit: 1)
                        Spacer()
                        Text("\(Self.formatCount(st.cmsTriangles)) voxel tris", color: muted, font: font, lineLimit: 1)
                    }
                }

                // ── Volumetric water solver ──
                if st.waterActive {
                    separator()
                    let budget = max(st.waterBudgetMs, 1.0)
                    let waterBadge: (String, Color) = st.waterSleeping
                        ? ("SLEEP", Self.sleepColor)
                        : (st.waterTickMs <= budget ? ("OK", Self.okColor) : ("OVER", Self.badColor))
                    HStack(alignment: .center, spacing: 6) {
                        Text("WATER", color: dim, font: font, lineLimit: 1)
                        // Asleep nothing steps: the last step's time would read as live.
                        Text(st.waterSleeping ? String(format: "— / %.0f ms", budget)
                                              : String(format: "%.1f / %.0f ms", st.waterTickMs, budget),
                             color: fg, font: font, lineLimit: 1)
                        Spacer()
                        badge(waterBadge.0, color: waterBadge.1)
                    }
                    HStack(alignment: .center, spacing: 6) {
                        Text("\(st.waterBricks) br · \(Self.formatCount(st.waterWetCells)) cells", color: muted, font: font, lineLimit: 1)
                        Spacer()
                        Text(String(format: "%.0f m³ · %.1f m/s", st.waterStoredM3, st.waterMaxSpeed), color: muted, font: font, lineLimit: 1)
                    }
                    // Adaptive grid: how many bricks are coarse, and the
                    // memory each wet cell costs (host bricks + GPU buffers).
                    HStack(alignment: .center, spacing: 6) {
                        Text(st.waterCoarseBricks > 0 ? "\(st.waterCoarseBricks) coarse" : "uniform",
                             color: muted, font: font, lineLimit: 1)
                        Spacer()
                        Text(String(format: "%.1f KiB/cell", st.waterKibPerCell), color: muted, font: font, lineLimit: 1)
                    }
                    Canvas(label: "perf-water-graph", height: .pt(30)) { list, frame in
                        Self.drawGraph(
                            list: list,
                            frame: frame,
                            samples: waterHistory,
                            budget: budget,
                            warnLimit: budget,
                            minScale: budget * 1.5,
                            baseColor: Self.waterColor
                        )
                    }
                }
                if st.skyHour >= 0 {
                    separator()
                    HStack(alignment: .center, spacing: 6) {
                        Text("SKY", color: dim, font: font, lineLimit: 1)
                        let minutes = Int(st.skyHour * 60) % 1440
                        Text(String(format: "%02d:%02d", minutes / 60, minutes % 60), color: fg, font: font, lineLimit: 1)
                    }
                }
                if st.looseCount > 0 {
                    HStack(alignment: .center, spacing: 6) {
                        Text("LOOSE", color: dim, font: font, lineLimit: 1)
                        Text("\(st.looseCount)", color: fg, font: font, lineLimit: 1)
                        Spacer()
                        Text(st.looseAwake > 0 ? "\(st.looseAwake) moving" : "at rest", color: muted, font: font, lineLimit: 1)
                    }
                }
                if st.powerActive {
                    separator()
                    HStack(alignment: .center, spacing: 6) {
                        Text("POWER", color: dim, font: font, lineLimit: 1)
                        Text(String(format: "%.2f kW used, %.2f lost", st.powerUsedKw, max(0, st.powerMadeKw - st.powerUsedKw)), color: fg, font: font, lineLimit: 1)
                        Spacer()
                        Text(String(format: "%.2f m³/s", st.turbineFlow), color: muted, font: font, lineLimit: 1)
                    }
                }
            } else {
                Text("Waiting for telemetry…", color: muted, font: font, lineLimit: 1)
            }
        }
        .background(Self.cardBg)
        .cornerRadius(8)
        .agentId("perf-overlay")
    }

    private func badge(_ title: String, color: Color) -> some View {
        Text(title, color: color, font: Self.monoSmall, lineLimit: 1)
            .padding(EdgeInsets(top: 1, leading: 5, bottom: 1, trailing: 5))
            .background(color.opacity(0.18))
            .cornerRadius(4)
    }

    private func separator() -> some View {
        Canvas(label: "perf-sep", height: .pt(1)) { list, frame in
            list.rect(x: frame.x, y: frame.y, w: frame.w, h: 1, color: Self.dividerColor)
        }
    }

    private static func drawGraph(
        list: DrawList,
        frame: CanvasFrame,
        samples: [Float],
        budget: Float,
        warnLimit: Float,
        minScale: Float,
        baseColor: Color
    ) {
        list.roundedRect(x: frame.x, y: frame.y, w: frame.w, h: frame.h, color: plotBg, radius: 4)
        let pad: Float = 2
        let gx = frame.x + pad
        let gy = frame.y + pad
        let gw = max(1, frame.w - pad * 2)
        let gh = max(1, frame.h - pad * 2)

        let peak = samples.max() ?? 0
        let maxVal = max(minScale, peak * 1.15)

        // Budget reference line(s)
        let budgetY = gy + gh * (1.0 - min(1.0, budget / maxVal))
        list.line(x1: gx, y1: budgetY, x2: gx + gw, y2: budgetY, color: okColor.opacity(0.35), width: 1)
        if warnLimit > budget + 0.5, warnLimit < maxVal {
            let warnY = gy + gh * (1.0 - min(1.0, warnLimit / maxVal))
            list.line(x1: gx, y1: warnY, x2: gx + gw, y2: warnY, color: warnColor.opacity(0.30), width: 1)
        }

        guard !samples.isEmpty else { return }
        let slots = ForgeSession.perfHistoryLimit
        let step = gw / Float(slots)
        let barW = max(1.0, step - 0.5)
        let startIdx = slots - samples.count

        var points: [(x: Float, y: Float)] = []
        points.reserveCapacity(samples.count)

        for (i, val) in samples.enumerated() {
            let clamped = min(maxVal, max(0, val))
            let frac = clamped / maxVal
            let barH = max(1.0, gh * frac)
            let x = gx + Float(startIdx + i) * step
            let y = gy + gh - barH
            let barColor: Color
            if val > warnLimit {
                barColor = badColor
            } else if val > budget {
                barColor = warnColor
            } else {
                barColor = baseColor
            }
            list.rect(x: x, y: y, w: barW, h: barH, color: barColor.opacity(0.42))
            points.append((x: x + barW * 0.5, y: y))
        }
        if points.count >= 2 {
            let lastVal = samples.last ?? 0
            let lineColor: Color = lastVal > warnLimit ? badColor : (lastVal > budget ? warnColor : baseColor)
            list.polyline(points, color: lineColor.opacity(0.92), width: 1.25)
        }
    }

    private static func formatCount(_ n: UInt32) -> String {
        if n >= 1_000_000 { return String(format: "%.2fM", Float(n) / 1_000_000.0) }
        if n >= 1_000 { return String(format: "%.1fk", Float(n) / 1_000.0) }
        return "\(n)"
    }

    private static func formatMB(_ mb: Float) -> String {
        if mb >= 1024 { return String(format: "%.2f GB", mb / 1024.0) }
        return String(format: "%.0f MB", mb)
    }
}
